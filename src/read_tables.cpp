// read_pdf(grain := 'table')
#include "page_scan.hpp"
#include "pdf_layout.hpp"
#include "pdf_page_ocr.hpp"
#include "pdf_table_grid.hpp"
#include "registry.hpp"

namespace duckdb {
namespace pdf {

//===--------------------------------------------------------------------===//
// read_pdf(grain := 'table')  -> one row per table row, cells as VARCHAR[]
// Backed by ReconstructTableGrids over the positions of the words of a page.
//===--------------------------------------------------------------------===//
struct ReadPdfTablesBindData : public TableFunctionData {
	vector<string> files;
	PdfOptions opt;
};

using ReadPdfTablesScan = PdfWholeFileScan<std::vector<PageTable>>;

struct TableRow {
	int page = 0;        // 1-based
	int table_index = 0; // counts the tables of the document
	int row_index = 0;
	std::vector<std::string> cells;
};

using ReadPdfTablesLane = PdfWholeFileLane<TableRow>;

static unique_ptr<FunctionData> ReadPdfTablesBind(ClientContext &context, TableFunctionBindInput &input,
                                                  vector<LogicalType> &return_types, vector<Identifier> &names) {
	auto result = make_uniq<ReadPdfTablesBindData>();
	ParseNamed(input, result->opt);
	result->files = ResolveFiles(context, input);
	PdfCheckOcrPaths(context, result->opt);
	return_types = {LogicalType::VARCHAR, LogicalType::INTEGER, LogicalType::INTEGER, LogicalType::INTEGER,
	                LogicalType::LIST(LogicalType::VARCHAR)};
	names = {"filename", "page", "table_index", "row_index", "cells"};
	return std::move(result);
}

static unique_ptr<GlobalTableFunctionState> ReadPdfTablesInit(ClientContext &context, TableFunctionInitInput &input) {
	auto &bind = input.bind_data->Cast<ReadPdfTablesBindData>();
	return make_uniq<ReadPdfTablesScan>(context, bind.files[0], bind.opt);
}

static std::vector<LayoutWord> TableWordsFromOcr(const std::vector<pdf_ocr::Word> &boxes) {
	std::vector<LayoutWord> words;
	words.reserve(boxes.size());
	for (auto &box : boxes) {
		words.push_back(LayoutWordFromOcr(box));
	}
	return words;
}

static std::vector<LayoutWord> TableWords(const PdfPage &page, const PdfOptions &opt,
                                          std::vector<pdf_page::Rule> &rules) {
	rules = page.Rules();
	if (opt.force_ocr) {
		// Prefer OCR; fall back to native when the raster is blank.
		const auto read = OcrPageWords(page.get(), opt, /*best_effort=*/true);
		auto words = TableWordsFromOcr(read.words);
		const auto drawn = RulesOnScan(read);
		rules.insert(rules.end(), drawn.begin(), drawn.end());
		return words.empty() ? TableWordsFromBoxes(MergeSpacelessBoxes(page.Words())) : words;
	}
	std::vector<pdf_page::Word> boxes;
	pdf_ocr::WordsResult ocr;
	if (!LoadWordsForPage(page, opt, boxes, ocr)) {
		return TableWordsFromBoxes(boxes);
	}
	const auto drawn = RulesOnScan(ocr);
	rules.insert(rules.end(), drawn.begin(), drawn.end());
	return TableWordsFromOcr(ocr.words);
}

static void ReadPdfTablesDecode(ClientContext &context, TableFunctionInput &data_p, DataChunk &output) {
	auto &bind = data_p.bind_data->Cast<ReadPdfTablesBindData>();
	auto &g = data_p.global_state->Cast<ReadPdfTablesScan>();
	auto &lane = data_p.local_state->Cast<ReadPdfTablesLane>();
	if (!lane.started) {
		lane.started = true;
		g.ReadPages(context, [&](const PdfPage &page, int page_idx) {
			std::vector<pdf_page::Rule> rules;
			auto words = TableWords(page, bind.opt, rules);
			return ReconstructTableGrids(std::move(words), rules, bind.opt.force_tables);
		});
		if (lane.lane == 0) {
			int page_number = g.FirstPage();
			int table_index = 0;
			for (auto &tables : g.WaitForPages()) {
				page_number++;
				for (auto &table : tables) {
					auto &grid = table.cells;
					if (grid.size() < 2 || grid.front().empty()) {
						continue;
					}
					for (idx_t r = 0; r < grid.size(); r++) {
						lane.rows.push_back(TableRow {page_number, table_index, (int)r, std::move(grid[r])});
					}
					table_index++;
				}
			}
		}
	}
	lane.Emit(output, [&](const TableRow &row, idx_t i) {
		OutString(output.data[0], i, g.Path());
		OutInt32(output.data[1], i, row.page);
		OutInt32(output.data[2], i, row.table_index);
		OutInt32(output.data[3], i, row.row_index);
		// LIST(VARCHAR) cells: no FlatVector Out* helper — keep SetValue.
		vector<Value> cells;
		for (auto &c : row.cells) {
			cells.push_back(Value(c));
		}
		output.SetValue(4, i, Value::LIST(LogicalType::VARCHAR, std::move(cells)));
	});
}

void RegisterReadTables(PdfRegistry &registry) {
	TableFunction read_pdf_tables("read_pdf_tables", {LogicalType::VARCHAR}, ReadPdfTablesDecode, ReadPdfTablesBind,
	                              ReadPdfTablesInit);
	AddOcrNamedParams(read_pdf_tables);
	AddNamedParameter(read_pdf_tables, "ignore_errors", LogicalType::BOOLEAN);
	AddNamedParameter(read_pdf_tables, "force", LogicalType::BOOLEAN);
	registry.readers.AddReader("table", NativePdfReader<ReadPdfTablesBindData, ReadPdfTablesLane>(read_pdf_tables));
}

} // namespace pdf
} // namespace duckdb
