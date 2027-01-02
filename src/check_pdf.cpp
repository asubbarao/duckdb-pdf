// pdf_check(files [, standard := 'pdfa-2b']): what in a file breaks PDF/A, one row per broken requirement.
#include "inspect_document.hpp"
#include "pdfa_check.hpp"
#include "registry.hpp"

namespace duckdb {
namespace pdf {

struct PdfCheckRow {
	string level; // what the file was checked against
	pdf_pdfa::Finding finding;
};

// "2b"; empty for the level that the file says it has.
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
	return_types = {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR,
	                LogicalType::INTEGER, LogicalType::INTEGER, LogicalType::VARCHAR};
	names = {"file", "standard", "clause", "requirement", "page", "object_id", "detail"};
	auto bind = PdfInspectBindCommon(context, input);
	auto &standard = bind->Cast<PdfInspectBindData>().opt.standard;
	standard = LevelFromStandard(standard);
	return bind;
}

static pdf_pdfa::Report CheckFile(const PdfOptions &opt, const string &path, const string &bytes) {
	try {
		return pdf_pdfa::Check(bytes, opt.password, opt.standard);
	} catch (const std::exception &e) {
		ThrowPdfError(opt.function, path, e);
	}
}

static std::vector<PdfCheckRow> ReadFindings(ClientContext &context, const string &path, const PdfOptions &opt) {
	FileBytes storage;
	const auto report = CheckFile(opt, path, BorrowAllBytes(context, path, storage));
	std::vector<PdfCheckRow> rows;
	for (auto &finding : report.findings) {
		rows.push_back({report.level, finding});
	}
	return rows;
}

static void WriteFinding(DataChunk &output, idx_t i, const string &path, const PdfCheckRow &row) {
	auto &finding = row.finding;
	OutString(output.data[0], i, path);
	OutString(output.data[1], i, "PDF/A-" + row.level);
	OutString(output.data[2], i, finding.clause);
	OutString(output.data[3], i, finding.requirement);
	OutInt32OrNull(output.data[4], i, finding.page, finding.page != 0);
	OutInt32OrNull(output.data[5], i, finding.object_id, finding.object_id != 0);
	OutString(output.data[6], i, finding.detail);
}

void RegisterCheckPdf(PdfRegistry &registry) {
	TableFunction pdf_check("pdf_check", {LogicalType::VARCHAR}, PdfRowsScan<PdfCheckRow, WriteFinding>, PdfCheckBind,
	                        PdfRowsInit<PdfCheckRow, ReadFindings>);
	AddNamedParameter(pdf_check, "standard", LogicalType::VARCHAR);
	AddNamedParameter(pdf_check, "password", LogicalType::VARCHAR);
	registry.RegisterReader(NativePdfReader<PdfInspectBindData>(pdf_check));
}

} // namespace pdf
} // namespace duckdb
