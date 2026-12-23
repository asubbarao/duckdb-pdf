// pdf_check(files [, standard := 'pdfa-2b']): what in a file breaks PDF/A, one row per broken requirement.
#include "inspect_objects.hpp"
#include "native_reader.hpp"
#include "pdf_input.hpp"
#include "pdf_options.hpp"
#include "pdfa_check.hpp"
#include "registry.hpp"

namespace duckdb {
namespace pdf {

struct PdfCheckBindData : public TableFunctionData {
	vector<string> files;
	string password;
	string level; // "2b"; empty for the level that the file says it has
};

static string LevelFromStandard(const string &standard) {
	const auto lower = StringUtil::Lower(standard);
	if (lower == "pdfa") {
		return "";
	}
	for (const char *level : {"1b", "2b", "2u", "3b", "3u"}) {
		if (lower == string("pdfa-") + level) {
			return level;
		}
	}
	throw InvalidInputException("pdf_check: standard must be 'pdfa', 'pdfa-1b', 'pdfa-2b', 'pdfa-2u', 'pdfa-3b' or "
	                            "'pdfa-3u' (got '%s')",
	                            standard);
}

static unique_ptr<FunctionData> PdfCheckBind(ClientContext &context, TableFunctionBindInput &input,
                                             vector<LogicalType> &return_types, vector<Identifier> &names) {
	auto result = make_uniq<PdfCheckBindData>();
	result->files = ResolveFiles(context, StringValue::Get(input.inputs[0]));
	for (auto &kv : input.named_parameters) {
		const auto key = StringUtil::Lower(kv.first.GetIdentifierName());
		if (kv.second.IsNull()) {
			throw InvalidInputException("pdf_check: %s must not be NULL", key);
		}
		if (key == "password") {
			result->password = StringValue::Get(kv.second);
		} else if (key == "standard") {
			result->level = LevelFromStandard(StringValue::Get(kv.second));
		}
	}
	return_types = {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR,
	                LogicalType::INTEGER, LogicalType::INTEGER, LogicalType::VARCHAR};
	names = {"file", "standard", "clause", "requirement", "page", "object_id", "detail"};
	return std::move(result);
}

// A name or string taken from the file can hold any bytes.
static string ValidUtf8(string text) {
	if (!Value::StringIsValid(text)) {
		for (auto &c : text) {
			c = static_cast<unsigned char>(c) < 128 ? c : '?';
		}
	}
	return text;
}

static Value NumberOrNull(int number) {
	return number == 0 ? Value(LogicalType::INTEGER) : Value::INTEGER(number);
}

static void PdfCheckScan(ClientContext &context, TableFunctionInput &data_p, DataChunk &output) {
	auto &bind = data_p.bind_data->Cast<PdfCheckBindData>();
	auto &state = data_p.global_state->Cast<PdfQpdfRowsState>();
	if (!state.executed) {
		for (auto &path : bind.files) {
			string bytes;
			ReadPdfInput(context, "pdf_check", path, bytes);
			pdf_pdfa::Report report;
			try {
				report = pdf_pdfa::Check(bytes, bind.password, bind.level);
			} catch (const std::exception &e) {
				throw InvalidInputException("pdf_check: %s", string(e.what()));
			}
			for (auto &finding : report.findings) {
				state.rows.push_back({Value(path), Value("PDF/A-" + report.level), Value(finding.clause),
				                      Value(finding.requirement), NumberOrNull(finding.page),
				                      NumberOrNull(finding.object_id), Value(ValidUtf8(finding.detail))});
			}
		}
		state.executed = true;
	}
	PdfQpdfRowsEmit(state, output);
}

void RegisterCheckPdf(PdfRegistry &registry) {
	TableFunction pdf_check("pdf_check", {LogicalType::VARCHAR}, PdfCheckScan, PdfCheckBind, PdfQpdfRowsInit);
	AddNamedParameter(pdf_check, "standard", LogicalType::VARCHAR);
	AddNamedParameter(pdf_check, "password", LogicalType::VARCHAR);
	registry.RegisterFunction(NativePdfReader<PdfCheckBindData>(pdf_check));
}

} // namespace pdf
} // namespace duckdb
