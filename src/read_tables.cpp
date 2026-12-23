// read_pdf(grain := 'table')
#include "page_scan.hpp"
#include "pdf_layout.hpp"
#include "pdf_page_ocr.hpp"
#include "pdf_table_grid.hpp"
#include "registry.hpp"

namespace duckdb {
namespace pdf {

//===--------------------------------------------------------------------===//
// read_pdf_tables  -> one row per table row, cells as VARCHAR[]
// Backed by ReconstructTableGrids over the positions of the words of a page.
//===--------------------------------------------------------------------===//
struct ReadPdfTablesBindData : public TableFunctionData {
	vector<string> files;
	PdfOptions opt;
};

using TableGrid = std::vector<std::vector<std::string>>;

struct ReadPdfTablesScan : public PdfWholeFileScan<std::vector<TableGrid>> {
	using PdfWholeFileScan::PdfWholeFileScan;

	std::vector<pdf_qpdf::RuledSegment> ruling_segments;
};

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
	result->files = ResolveFiles(context, StringValue::Get(input.inputs[0]));
	ParseNamed(input.named_parameters, result->opt);
	PdfCheckOcrPaths(context, result->opt);
	return_types = {LogicalType::VARCHAR, LogicalType::INTEGER, LogicalType::INTEGER, LogicalType::INTEGER,
	                LogicalType::LIST(LogicalType::VARCHAR)};
	names = {"filename", "page", "table_index", "row_index", "cells"};
	return std::move(result);
}

static unique_ptr<GlobalTableFunctionState> ReadPdfTablesInit(ClientContext &context, TableFunctionInitInput &input) {
	auto &bind = input.bind_data->Cast<ReadPdfTablesBindData>();
	unique_ptr<ReadPdfTablesScan> g;
	try {
		g = make_uniq<ReadPdfTablesScan>(context, bind.files[0], bind.opt);
	} catch (const std::exception &e) {
		// unwrap duckdb exceptions (their .what() is JSON) to expose the clean inner message
		// e.g. "read_pdf_tables: read_pdf: could not open '...'"
		ErrorData ed(e);
		throw InvalidInputException("read_pdf_tables: %s", ed.HasError() ? ed.RawMessage() : string(e.what()));
	}
	// Lattice ruling lines: collect axis-aligned rules from every page content
	// stream once via qpdf (poppler-cpp exposes no path API). Best-effort: any
	// failure leaves the whitespace/stream column model as the sole path.
	try {
		g->ruling_segments = pdf_qpdf::ExtractRulingLines(g->Bytes(), bind.opt.password);
	} catch (...) {
		g->ruling_segments.clear();
	}
	return std::move(g);
}

static std::vector<PdfWord> TableWordsFromBoxes(const std::vector<MergedTextBox> &boxes) {
	std::vector<PdfWord> words;
	words.reserve(boxes.size());
	for (auto &box : boxes) {
		PdfWord word;
		word.xMin = box.x0;
		word.yMin = box.y0;
		word.xMax = box.x1;
		word.yMax = box.y1;
		word.font_size = box.has_font ? box.font_size : 0.0;
		word.text = box.text;
		words.push_back(std::move(word));
	}
	return words;
}

static std::vector<PdfWord> TableWordsFromOcr(const std::vector<OcrWord> &boxes) {
	std::vector<PdfWord> words;
	words.reserve(boxes.size());
	for (auto &box : boxes) {
		PdfWord word;
		word.xMin = box.x0;
		word.yMin = box.y0;
		word.xMax = box.x1;
		word.yMax = box.y1;
		word.text = box.text;
		words.push_back(std::move(word));
	}
	return words;
}

static std::vector<PdfWord> TableWords(const PdfPage &page, const PdfOptions &opt) {
	if (opt.force_ocr) {
		// Prefer OCR; fall back to native when the raster is blank.
		auto words = TableWordsFromOcr(OcrPageWords(page.get(), opt, /*best_effort=*/true));
		return words.empty() ? TableWordsFromBoxes(MergeSpacelessBoxes(page.Words())) : words;
	}
	std::vector<MergedTextBox> boxes;
	std::vector<OcrWord> ocr_boxes;
	return LoadWordsForPage(page, opt, boxes, ocr_boxes) ? TableWordsFromOcr(ocr_boxes) : TableWordsFromBoxes(boxes);
}

static void ReadPdfTablesDecode(ClientContext &context, TableFunctionInput &data_p, DataChunk &output) {
	auto &bind = data_p.bind_data->Cast<ReadPdfTablesBindData>();
	auto &g = data_p.global_state->Cast<ReadPdfTablesScan>();
	auto &lane = data_p.local_state->Cast<ReadPdfTablesLane>();
	if (!lane.started) {
		lane.started = true;
		g.ReadPages(context, [&](const PdfPage &page, int page_idx) {
			// Lattice first when the page content stream has ruling lines;
			// ReconstructTableGrids falls back to the whitespace/stream model.
			RulingLines rules = RulesForPage(g.ruling_segments, page_idx);
			return ReconstructTableGrids(TableWords(page, bind.opt), &rules, bind.opt.force_tables);
		});
		if (lane.lane == 0) {
			int page_number = g.FirstPage();
			int table_index = 0;
			for (auto &grids : g.WaitForPages()) {
				page_number++;
				for (auto &grid : grids) {
					if (grid.size() < 2 || grid.front().size() < 2) {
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
	AddCommonNamedParams(read_pdf_tables);
	AddNamedParameter(read_pdf_tables, "force", LogicalType::BOOLEAN);
	registry.readers.Add("table", NativePdfReader<ReadPdfTablesBindData, ReadPdfTablesLane>(read_pdf_tables));
}

} // namespace pdf
} // namespace duckdb
