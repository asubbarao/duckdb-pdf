// pdf_objects(kind := 'signatures') and pdf_sign
#include "inspect_objects.hpp"
#include "inspect_document.hpp"
#include "pdf_output.hpp"
#include "registry.hpp"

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
	return_types = {LogicalType::VARCHAR,   LogicalType::VARCHAR, LogicalType::VARCHAR,
	                LogicalType::TIMESTAMP, LogicalType::VARCHAR, LogicalType::VARCHAR,
	                LogicalType::VARCHAR,   LogicalType::BOOLEAN, LogicalType::BOOLEAN};
	names = {"file",   "field_name", "subfilter",         "signing_time", "signer_name",
	         "reason", "location",   "covers_whole_file", "verified"};
	return PdfInspectBindCommon(context, input);
}

static void WriteSignature(DataChunk &output, idx_t i, const string &path, const pdf_qpdf::SignatureInfo &row) {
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
};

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
		}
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
			field_name =
			    pdf_qpdf::SignDetached(bind.input, staged.TempPath(), bind.cert_path, bind.key_path, bind.key_password,
			                           bind.reason, bind.location, bind.signer_name, bind.field_name, bind.password);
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
	registry.objects.AddReader(
	    "signatures",
	    PdfRowsReader<pdf_qpdf::SignatureInfo, ReadQpdfRows<pdf_qpdf::SignatureInfo, pdf_qpdf::ReadSignatures>,
	                  WriteSignature>("pdf_signatures", PdfSignaturesBind));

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
	registry.RegisterFunction(pdf_sign);
}

} // namespace pdf
} // namespace duckdb
