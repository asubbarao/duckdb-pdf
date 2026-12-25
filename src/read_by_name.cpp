// SELECT * FROM 'file.pdf': a name that is no table, but the path of a PDF, is read with read_pdf.
#include "registry.hpp"

#include "duckdb/function/replacement_scan.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/tableref/table_function_ref.hpp"

namespace duckdb {
namespace pdf {

static unique_ptr<TableRef> ReadPdfByName(ClientContext &context, ReplacementScanInput &input,
                                          optional_ptr<ReplacementScanData>) {
	const auto path = ReplacementScan::GetFullPath(input);
	// Not CanReplace of DuckDB: it also takes 'file.pdf.gz', which read_pdf does not unpack.
	const auto lower = StringUtil::Lower(path);
	if (!StringUtil::EndsWith(lower, ".pdf") &&
	    !StringUtil::Contains(lower, ".pdf?")) { // '?' starts the query of a URL
		return nullptr;
	}
	vector<unique_ptr<ParsedExpression>> arguments;
	arguments.push_back(ConstantExpression::String(path));
	auto read_pdf = make_uniq<TableFunctionRef>();
	read_pdf->function = make_uniq<FunctionExpression>("read_pdf", std::move(arguments));
	if (!FileSystem::HasGlob(path)) {
		read_pdf->alias = Identifier(FileSystem::GetFileSystem(context).ExtractBaseName(path));
	}
	return std::move(read_pdf);
}

void RegisterReadByName(PdfRegistry &registry) {
	DBConfig::GetConfig(registry.loader.GetDatabaseInstance()).replacement_scans.emplace_back(ReadPdfByName);
}

} // namespace pdf
} // namespace duckdb
