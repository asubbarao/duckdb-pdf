// read_pdf(grain := 'table')
#include "native_reader.hpp"
#include "pdf_input.hpp"
#include "pdf_layout.hpp"
#include "pdf_options.hpp"
#include "pdf_page_ocr.hpp"
#include "pdf_table_grid.hpp"
#include "registry.hpp"

namespace duckdb {
namespace pdf {

//===--------------------------------------------------------------------===//
// read_pdf_tables  -> one row per table row, cells as VARCHAR[]
// Backed by ReconstructPageGrid over poppler-cpp page::text_list() positions.
//===--------------------------------------------------------------------===//
struct ReadPdfTablesBindData : public TableFunctionData {
	vector<string> files;
	PdfOptions opt;
};

struct TableRowOut {
	string file;
	int page;
	int table_index;
	int row_index;
	std::vector<std::string> cells;
};

struct ReadPdfTablesState : public GlobalTableFunctionState {
	vector<TableRowOut> rows;
	idx_t idx = 0;
	idx_t MaxThreads() const override {
		return 1;
	}
};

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
	std::lock_guard<std::recursive_mutex> poppler_guard(PopplerMutex());
	auto &bind = input.bind_data->Cast<ReadPdfTablesBindData>();
	auto st = make_uniq<ReadPdfTablesState>();
	for (auto &f : bind.files) {
		string bytes;
		unique_ptr<poppler::document> doc;
		try {
			ReadAllBytes(context, f, bytes);
			doc = LoadDoc(bytes, bind.opt.password, f);
		} catch (const std::exception &e) {
			// unwrap duckdb exceptions (their .what() is JSON) to expose the clean inner message
			// e.g. "read_pdf_tables: read_pdf: could not open '...'"
			ErrorData ed(e);
			string msg = ed.HasError() ? ed.RawMessage() : string(e.what());
			throw InvalidInputException("read_pdf_tables: %s", msg.c_str());
		}
		int page_count = doc->pages();
		int first0 = bind.opt.first_page > 0 ? bind.opt.first_page - 1 : 0;
		int last0 = bind.opt.last_page < 0 ? page_count : MinValue<int>(bind.opt.last_page, page_count);
		// Lattice ruling lines: collect axis-aligned rules from every page content
		// stream once via qpdf (poppler-cpp exposes no path API). Best-effort — any
		// failure leaves the whitespace/stream column model as the sole path.
		std::vector<pdf_qpdf::RuledSegment> ruling_segments;
		try {
			ruling_segments = pdf_qpdf::ExtractRulingLines(bytes, bind.opt.password);
		} catch (...) {
			ruling_segments.clear();
		}
		// table_index is a running counter over reconstructed tables in this document.
		int table_index = 0;
		for (int p = first0; p < last0; p++) {
			unique_ptr<poppler::page> page(doc->create_page(p));
			if (!page) {
				continue;
			}
			std::vector<PdfWord> words;
			if (bind.opt.force_ocr) {
				// Prefer OCR; fall back to native when the raster is blank.
				auto ocr_words = OcrPageWords(page.get(), bind.opt, /*best_effort=*/true);
				for (auto &ow : ocr_words) {
					PdfWord w;
					w.xMin = ow.x0;
					w.yMin = ow.y0;
					w.xMax = ow.x1;
					w.yMax = ow.y1;
					w.text = ow.text;
					words.push_back(std::move(w));
				}
				if (words.empty()) {
					for (auto &b : MergeSpacelessBoxes(page->text_list(poppler::page::text_list_include_font))) {
						PdfWord w;
						w.xMin = b.x0;
						w.yMin = b.y0;
						w.xMax = b.x1;
						w.yMax = b.y1;
						w.font_size = b.has_font ? b.font_size : 0.0;
						w.text = b.text;
						words.push_back(std::move(w));
					}
				}
			} else {
				auto native_boxes = MergeSpacelessBoxes(page->text_list(poppler::page::text_list_include_font));
				for (auto &b : native_boxes) {
					PdfWord w;
					w.xMin = b.x0;
					w.yMin = b.y0;
					w.xMax = b.x1;
					w.yMax = b.y1;
					w.font_size = b.has_font ? b.font_size : 0.0;
					w.text = b.text;
					words.push_back(std::move(w));
				}
				if (bind.opt.auto_ocr && AutoOcrWantsPage(page.get(), native_boxes)) {
					auto ocr_words = OcrPageWords(page.get(), bind.opt, /*best_effort=*/true);
					// Over a stamp, OCR wins only when it read more than the stamp itself.
					if (ocr_words.size() > ReadableWordCount(native_boxes)) {
						words.clear();
					} else {
						ocr_words.clear();
					}
					for (auto &ow : ocr_words) {
						PdfWord w;
						w.xMin = ow.x0;
						w.yMin = ow.y0;
						w.xMax = ow.x1;
						w.yMax = ow.y1;
						w.text = ow.text;
						words.push_back(std::move(w));
					}
				}
			}
			// Lattice first when the page content stream has ruling lines (qpdf);
			// ReconstructPageGrid falls back to the whitespace/stream model.
			RulingLines rules = RulesForPage(ruling_segments, p);
			auto grids = ReconstructTableGrids(std::move(words), &rules, bind.opt.force_tables);
			for (auto &grid : grids) {
				if (grid.size() < 2 || grid.front().size() < 2) {
					continue;
				}
				for (idx_t r = 0; r < grid.size(); r++) {
					st->rows.push_back(TableRowOut {f, p + 1, table_index, (int)r, grid[r]});
				}
				table_index++;
			}
		}
	}
	return std::move(st);
}

static void ReadPdfTablesScan(ClientContext &context, TableFunctionInput &data_p, DataChunk &output) {
	auto &st = data_p.global_state->Cast<ReadPdfTablesState>();
	idx_t count = 0;
	while (count < STANDARD_VECTOR_SIZE && st.idx < st.rows.size()) {
		auto &row = st.rows[st.idx];
		OutString(output.data[0], count, row.file);
		OutInt32(output.data[1], count, row.page);
		OutInt32(output.data[2], count, row.table_index);
		OutInt32(output.data[3], count, row.row_index);
		// LIST(VARCHAR) cells: no FlatVector Out* helper — keep SetValue.
		vector<Value> cells;
		for (auto &c : row.cells) {
			cells.push_back(Value(c));
		}
		output.SetValue(4, count, Value::LIST(LogicalType::VARCHAR, std::move(cells)));
		st.idx++;
		count++;
	}
	output.SetChildCardinality(count);
}

void RegisterReadTables(PdfRegistry &registry) {
	TableFunction read_pdf_tables("read_pdf_tables", {LogicalType::VARCHAR}, ReadPdfTablesScan, ReadPdfTablesBind,
	                              ReadPdfTablesInit);
	AddCommonNamedParams(read_pdf_tables);
	AddNamedParameter(read_pdf_tables, "force", LogicalType::BOOLEAN);
	registry.readers.Add("table", NativePdfReader<ReadPdfTablesBindData>(read_pdf_tables));
}

} // namespace pdf
} // namespace duckdb
