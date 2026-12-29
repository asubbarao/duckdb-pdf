// pdf_objects(kind := 'signatures') and pdf_sign
#include "inspect_objects.hpp"
#include "inspect_document.hpp"
#include "pdf_output.hpp"
#include "registry.hpp"

#include "duckdb/common/http_util.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/main/extension_helper.hpp"

#include <algorithm>

namespace duckdb {
namespace pdf {

//===--------------------------------------------------------------------===//
// pdf_objects(kind := 'signatures') -> one row per filled AcroForm /Sig field.
//
// The qpdf signature-dictionary walk, ByteRange coverage, and OpenSSL CMS
// verification all live in qpdf_signatures.cpp. This file
// only resolves the file glob, parses the raw /M date into a TIMESTAMP, and
// shapes the plain SignatureInfo structs into rows.
//===--------------------------------------------------------------------===//

// Parse a PDF date string (D:YYYYMMDDHHmmSS[offset...]) into a TIMESTAMP.
// Returns NULL on missing/unparseable input. Offset is ignored — values are
// surfaced as naive local timestamps matching the wall-clock fields in /M.
static Value PdfParseDateOrNull(const string &raw) {
	if (raw.empty()) {
		return Value(LogicalType::TIMESTAMP);
	}
	// Strip optional leading "D:"
	const char *p = raw.c_str();
	if (raw.size() >= 2 && (p[0] == 'D' || p[0] == 'd') && p[1] == ':') {
		p += 2;
	}
	// Need at least YYYYMMDD
	size_t len = strlen(p);
	if (len < 8) {
		return Value(LogicalType::TIMESTAMP);
	}
	auto take = [&](int n, int &out) -> bool {
		if (len < (size_t)n) {
			return false;
		}
		int v = 0;
		for (int i = 0; i < n; i++) {
			if (!std::isdigit(static_cast<unsigned char>(p[i]))) {
				return false;
			}
			v = v * 10 + (p[i] - '0');
		}
		out = v;
		p += n;
		len -= n;
		return true;
	};
	int year = 0, month = 0, day = 0, hour = 0, minute = 0, second = 0;
	if (!take(4, year) || !take(2, month) || !take(2, day)) {
		return Value(LogicalType::TIMESTAMP);
	}
	if (len >= 2) {
		take(2, hour);
	}
	if (len >= 2) {
		take(2, minute);
	}
	if (len >= 2) {
		take(2, second);
	}
	if (month < 1 || month > 12 || day < 1 || day > 31) {
		return Value(LogicalType::TIMESTAMP);
	}
	date_t date;
	if (!Date::TryFromDate((int32_t)year, (int32_t)month, (int32_t)day, date)) {
		return Value(LogicalType::TIMESTAMP);
	}
	dtime_t time = Time::FromTime((int32_t)hour, (int32_t)minute, (int32_t)second, 0);
	timestamp_t ts;
	if (!Timestamp::TryFromDatetime(date, time, ts)) {
		return Value(LogicalType::TIMESTAMP);
	}
	return Value::TIMESTAMP(ts);
}

static unique_ptr<FunctionData> PdfSignaturesBind(ClientContext &context, TableFunctionBindInput &input,
                                                  vector<LogicalType> &return_types, vector<Identifier> &names) {
	// `file` is included for glob parity with the other kinds of pdf_objects.
	const vector<std::pair<const char *, LogicalType>> columns = {{"file", LogicalType::VARCHAR},
	                                                              {"field_name", LogicalType::VARCHAR},
	                                                              {"subfilter", LogicalType::VARCHAR},
	                                                              {"signing_time", LogicalType::TIMESTAMP},
	                                                              {"signer_name", LogicalType::VARCHAR},
	                                                              {"reason", LogicalType::VARCHAR},
	                                                              {"location", LogicalType::VARCHAR},
	                                                              {"covers_whole_file", LogicalType::BOOLEAN},
	                                                              {"verified", LogicalType::BOOLEAN},
	                                                              {"revision_index", LogicalType::INTEGER},
	                                                              {"certification", LogicalType::VARCHAR},
	                                                              {"certificate_name", LogicalType::VARCHAR},
	                                                              {"issuer", LogicalType::VARCHAR},
	                                                              {"serial_number", LogicalType::VARCHAR},
	                                                              {"certificate_sha256", LogicalType::VARCHAR},
	                                                              {"valid_from", LogicalType::TIMESTAMP},
	                                                              {"valid_until", LogicalType::TIMESTAMP},
	                                                              {"digest_algorithm", LogicalType::VARCHAR},
	                                                              {"timestamp_time", LogicalType::TIMESTAMP},
	                                                              {"timestamp_authority", LogicalType::VARCHAR},
	                                                              {"timestamp_verified", LogicalType::BOOLEAN},
	                                                              {"trusted", LogicalType::BOOLEAN},
	                                                              {"trust_problem", LogicalType::VARCHAR}};
	for (auto &column : columns) {
		names.push_back(column.first);
		return_types.push_back(column.second);
	}
	auto bind = PdfInspectBindCommon(context, input);
	auto &trust = bind->Cast<PdfInspectBindData>().opt.trust;
	if (!trust.empty()) {
		PdfCheckAccess(context, trust);
	}
	return bind;
}

// A signature and the revision that it was made in, or -1 when no revision ends where it does.
struct SignatureRow {
	pdf_qpdf::SignatureInfo signature;
	int32_t revision_index = -1;
};

static std::vector<SignatureRow> ReadSignatureRows(ClientContext &context, const string &path, const PdfOptions &opt) {
	FileBytes storage, trust_storage;
	const auto &bytes = BorrowAllBytes(context, path, storage);
	const string trust = opt.trust.empty() ? string() : BorrowAllBytes(context, opt.trust, trust_storage);
	std::vector<SignatureRow> rows;
	try {
		if (!opt.trust.empty()) {
			pdf_qpdf::CheckTrustedCertificates(trust);
		}
		const auto ends = RevisionEnds(bytes);
		for (auto &signature : pdf_qpdf::ReadSignatures(bytes, opt.password, trust)) {
			SignatureRow row;
			const auto end = std::find(ends.begin(), ends.end(), signature.signed_until);
			row.revision_index = end == ends.end() ? -1 : static_cast<int32_t>(end - ends.begin());
			row.signature = std::move(signature);
			rows.push_back(std::move(row));
		}
	} catch (const std::exception &e) {
		ThrowPdfError(opt.function, path, e);
	}
	return rows;
}

static Value TimeOrNull(bool known, int64_t seconds) {
	return known ? Value::TIMESTAMP(Timestamp::FromEpochSeconds(seconds)) : Value(LogicalType::TIMESTAMP);
}

static void WriteSignature(DataChunk &output, idx_t i, const string &path, const SignatureRow &found) {
	auto &row = found.signature;
	OutString(output.data[0], i, path);
	OutString(output.data[1], i, row.field_name);
	OutStringOrNull(output.data[2], i, row.subfilter);
	output.SetValue(3, i, PdfParseDateOrNull(row.signing_time_raw));
	OutStringOrNull(output.data[4], i, row.signer_name);
	OutStringOrNull(output.data[5], i, row.reason);
	OutStringOrNull(output.data[6], i, row.location);
	OutBool(output.data[7], i, row.covers_whole_file);
	// verified is NULL when the signature dict carried no usable /Contents.
	output.SetValue(8, i, row.has_verified ? Value::BOOLEAN(row.verified) : Value(LogicalType::BOOLEAN));
	if (found.revision_index >= 0) {
		OutInt32(output.data[9], i, found.revision_index);
	} else {
		OutInt32Null(output.data[9], i);
	}
	auto &details = row.details;
	OutStringOrNull(output.data[10], i, row.certification);
	OutStringOrNull(output.data[11], i, details.signer_name);
	OutStringOrNull(output.data[12], i, details.issuer);
	OutStringOrNull(output.data[13], i, details.serial_number);
	OutStringOrNull(output.data[14], i, details.certificate_sha256);
	output.SetValue(15, i, TimeOrNull(details.has_validity, details.valid_from));
	output.SetValue(16, i, TimeOrNull(details.has_validity, details.valid_until));
	OutStringOrNull(output.data[17], i, details.digest_algorithm);
	output.SetValue(18, i, TimeOrNull(details.has_timestamp, details.timestamp_time));
	OutStringOrNull(output.data[19], i, details.timestamp_authority);
	output.SetValue(20, i,
	                details.has_timestamp ? Value::BOOLEAN(details.timestamp_verified) : Value(LogicalType::BOOLEAN));
	output.SetValue(21, i, details.checked_trust ? Value::BOOLEAN(details.trusted) : Value(LogicalType::BOOLEAN));
	OutStringOrNull(output.data[22], i, details.trust_problem);
}

// pdf_sign(input, output, cert_path, key_path) -> one row {output, field_name}.
//
// Creates an adbe.pkcs7.detached CMS signature over the whole file. The qpdf
// field construction, deterministic write, ByteRange patch, and OpenSSL CMS_sign
// all live in qpdf_signatures.cpp. This file only validates
// paths, resolves the named parameters, and shapes the single result row. The
// signed output verifies through pdf_objects(kind := 'signatures') with covers_whole_file = true and
// verified = true.
//===--------------------------------------------------------------------===//

struct PdfSignBindData : public TableFunctionData {
	string input;
	string output;
	string cert_path;
	string key_path;
	string key_password;
	string reason;
	string location;
	string signer_name;
	string field_name; // empty for the first free one
	string password;
	string certify;
	string timestamp_url;
};

// Posts a request to a time stamp authority through DuckDB's HTTP client, which httpfs provides. Most authorities use
// plain http, since the reply is signed.
static string AskTimestampAuthority(ClientContext &context, const string &address, const string &request) {
	// Authorities are often given as a host alone, which DuckDB's client refuses.
	const string url = address.find('/', address.find("://") + 3) == string::npos ? address + "/" : address;
	ExtensionHelper::TryAutoLoadExtension(context, "httpfs");
	auto &db = DatabaseInstance::GetDatabase(context);
	auto &http = HTTPUtil::Get(db);
	auto params = http.InitializeParameters(context, url);
	HTTPHeaders headers(db);
	headers.Insert("Content-Type", "application/timestamp-query");
	PostRequestInfo post(url, headers, *params, const_data_ptr_cast(request.data()), request.size());
	post.try_request = true;
	unique_ptr<HTTPResponse> response;
	try {
		response = http.Request(post);
	} catch (const NotImplementedException &) {
		throw InvalidInputException("timestamp_url needs the httpfs extension: INSTALL httpfs; LOAD httpfs;");
	}
	if (!response || !response->Success()) {
		throw IOException("could not get a time stamp from '%s': %s", url,
		                  response ? response->GetError() : string("no response"));
	}
	return post.buffer_out.empty() ? response->body : post.buffer_out;
}

static unique_ptr<FunctionData> PdfSignBind(ClientContext &context, TableFunctionBindInput &input,
                                            vector<LogicalType> &return_types, vector<Identifier> &names) {
	CheckNoNullArguments(input);
	auto result = make_uniq<PdfSignBindData>();
	result->input = StringValue::Get(input.inputs[0]);
	result->output = StringValue::Get(input.inputs[1]);
	result->cert_path = StringValue::Get(input.inputs[2]);
	result->key_path = StringValue::Get(input.inputs[3]);
	for (auto &kv : input.named_parameters) {
		auto key = StringUtil::Lower(kv.first.GetIdentifierName());
		if (kv.second.IsNull()) {
			continue;
		}
		if (key == "key_password") {
			result->key_password = StringValue::Get(kv.second);
		} else if (key == "reason") {
			result->reason = StringValue::Get(kv.second);
		} else if (key == "location") {
			result->location = StringValue::Get(kv.second);
		} else if (key == "signer_name") {
			result->signer_name = StringValue::Get(kv.second);
		} else if (key == "field_name") {
			result->field_name = StringValue::Get(kv.second);
		} else if (key == "password") {
			result->password = StringValue::Get(kv.second);
		} else if (key == "certify") {
			result->certify = StringUtil::Lower(StringValue::Get(kv.second));
		} else if (key == "timestamp_url") {
			result->timestamp_url = StringValue::Get(kv.second);
		}
	}
	if (!result->certify.empty() && result->certify != "no_changes" && result->certify != "form_filling" &&
	    result->certify != "comments") {
		throw BinderException("pdf_sign: certify must be 'no_changes', 'form_filling' or 'comments', not '%s'",
		                      result->certify);
	}
	if (!result->timestamp_url.empty()) {
		if (!StringUtil::StartsWith(result->timestamp_url, "http://") &&
		    !StringUtil::StartsWith(result->timestamp_url, "https://")) {
			throw BinderException("pdf_sign: timestamp_url must start with http:// or https://");
		}
		PdfCheckAccess(context, result->timestamp_url);
	}
	return_types = {LogicalType::VARCHAR, LogicalType::VARCHAR};
	names = {"output", "field_name"};
	return std::move(result);
}

static void PdfSignScan(ClientContext &context, TableFunctionInput &data_p, DataChunk &output) {
	auto &bind = data_p.bind_data->Cast<PdfSignBindData>();
	auto &st = data_p.global_state->Cast<PdfQpdfRowsState>();
	if (!st.executed) {
		InterruptScope interrupt(context);
		PdfCheckAccess(context, bind.input);
		PdfCheckAccess(context, bind.output);
		PdfCheckAccess(context, bind.cert_path);
		PdfCheckAccess(context, bind.key_path);
		PdfOpsCheckInOut("pdf_sign", bind.input, bind.output);
		if (bind.cert_path.empty() || bind.key_path.empty()) {
			throw InvalidInputException("pdf_sign: the path of the certificate or of the key is empty");
		}
		PdfOpsCheckInputExists("pdf_sign", bind.cert_path);
		PdfOpsCheckInputExists("pdf_sign", bind.key_path);
		string field_name;
		try {
			AtomicPdfOutput staged(bind.output);
			pdf_qpdf::TimestampRequest timestamp;
			if (!bind.timestamp_url.empty()) {
				timestamp = [&](const std::string &request) {
					return AskTimestampAuthority(context, bind.timestamp_url, request);
				};
			}
			field_name = pdf_qpdf::SignDetached(bind.input, staged.TempPath(), bind.cert_path, bind.key_path,
			                                    bind.key_password, bind.reason, bind.location, bind.signer_name,
			                                    bind.field_name, bind.password, bind.certify, timestamp);
			staged.Commit();
		} catch (const std::exception &e) {
			ThrowPdfError("pdf_sign", bind.input, e);
		}
		st.rows.push_back({Value(bind.output), Value(field_name)});
		st.executed = true;
	}
	PdfQpdfRowsEmit(st, output);
}

void RegisterSignatures(PdfRegistry &registry) {
	// pdf_objects(kind := 'signatures'): detect + verify existing digital signatures (no signing).
	registry.objects.AddReader("signatures", PdfRowsReader<SignatureRow, ReadSignatureRows, WriteSignature>(
	                                             "pdf_signatures", PdfSignaturesBind, {}, {"trust"}));

	// pdf_sign: create an adbe.pkcs7.detached CMS signature (inverse of
	// pdf_objects(kind := 'signatures')). Single-row table function so it can carry named options.
	TableFunction pdf_sign("pdf_sign",
	                       {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR},
	                       PdfSignScan, PdfSignBind, PdfQpdfRowsInit);
	AddNamedParameter(pdf_sign, "key_password", LogicalType::VARCHAR);
	AddNamedParameter(pdf_sign, "reason", LogicalType::VARCHAR);
	AddNamedParameter(pdf_sign, "location", LogicalType::VARCHAR);
	AddNamedParameter(pdf_sign, "signer_name", LogicalType::VARCHAR);
	AddNamedParameter(pdf_sign, "field_name", LogicalType::VARCHAR);
	AddNamedParameter(pdf_sign, "password", LogicalType::VARCHAR);
	AddNamedParameter(pdf_sign, "certify", LogicalType::VARCHAR);
	AddNamedParameter(pdf_sign, "timestamp_url", LogicalType::VARCHAR);
	registry.RegisterFunction(pdf_sign);
}

} // namespace pdf
} // namespace duckdb
