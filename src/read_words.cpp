// read_pdf_words
#include "page_scan.hpp"
#include "pdf_layout.hpp"
#include "pdf_page_ocr.hpp"
#include "registry.hpp"

namespace duckdb {
namespace pdf {

//===--------------------------------------------------------------------===//
// read_pdf_words  -> one row per word with bbox + font (layout/table substrate)
//
// Extra columns (app-LOC killers for mark / detect packs):
//   line        — 1-based geometric line id within the page (vertical-overlap
//                 clustering, same rule as read_pdf(grain := 'element')). Enables equi-join
//                 of words→lines and string_agg line rebuild without a second
//                 Poppler walk or DIY y_key clustering.
//   page_width  — crop-box width in points for the word's page (matches
//   page_height    read_pdf width/height; no max-bbox geometry hacks).
//===--------------------------------------------------------------------===//
static unique_ptr<FunctionData> ReadPdfWordsBind(ClientContext &context, TableFunctionBindInput &input,
                                                 vector<LogicalType> &return_types, vector<Identifier> &names) {
	auto result = make_uniq<PdfReadBindData>();
	result->Parse(context, input);
	return_types = {LogicalType::VARCHAR, LogicalType::INTEGER, LogicalType::VARCHAR, LogicalType::DOUBLE,
	                LogicalType::DOUBLE,  LogicalType::DOUBLE,  LogicalType::DOUBLE,  LogicalType::VARCHAR,
	                LogicalType::DOUBLE,  LogicalType::VARCHAR, LogicalType::DOUBLE,  LogicalType::INTEGER,
	                LogicalType::INTEGER, LogicalType::DOUBLE,  LogicalType::DOUBLE,  LogicalType::VARCHAR};
	names = {"filename",  "page",   "word",       "x0",   "y0",           "x1",         "y1",          "font_name",
	         "font_size", "source", "confidence", "line", "column_index", "page_width", "page_height", "label"};
	return std::move(result);
}

struct ReadPdfWordsScan : public PdfPageScan {
	using PdfPageScan::PdfPageScan;

	vector<column_t> column_ids;
	bool needs_grouping = false; // line and column_index
	bool needs_label = false;
};

struct ReadPdfWordsLane : public PdfPageLane {
	std::vector<pdf_page::Word> boxes;
	pdf_ocr::WordsResult ocr;
	bool page_is_ocr = false;
	// Parallel to boxes or ocr.words, whichever holds the page's words.
	std::vector<int32_t> line_ids;
	std::vector<int32_t> column_ids;
	double page_width = 0.0;
	double page_height = 0.0;
	string page_label;
	idx_t word_idx = 0;

	idx_t WordCount() const {
		return page_is_ocr ? ocr.words.size() : boxes.size();
	}
};

// Both the line id and the column id come from the shared layout engine, so `line` means the
// same thing here, in the line grain and in the element grain: words that share a line of a
// column. Grouping words by vertical overlap alone would fuse the two halves of a multi-column
// page into one line.
static void GroupWords(ReadPdfWordsLane &lane) {
	std::vector<LayoutWord> words = LayoutWordsFromBoxes(lane.boxes);
	double width = lane.page_width, height = lane.page_height;
	if (lane.page_is_ocr) {
		for (const auto &word : lane.ocr.words) {
			words.push_back(LayoutWordFromOcr(word));
		}
		if (lane.ocr.rotation % 180 != 0) {
			std::swap(width, height); // the lines of a sideways scan run along its height
		}
	}
	std::vector<std::pair<double, double>> gutters;
	lane.column_ids = LayoutColumnBands(words, width, height, &gutters);
	lane.line_ids = LayoutLineIds(std::move(words), lane.column_ids, gutters);
}

static void WordsLoadPage(const ReadPdfWordsScan &g, const PdfOptions &opt, ReadPdfWordsLane &lane) {
	PopplerDocGuard poppler_guard;
	lane.word_idx = 0;
	lane.boxes.clear();
	lane.ocr.words.clear();
	lane.page_is_ocr = false;
	if (!lane.page) {
		return;
	}
	// Dimensions and word boxes both follow the rotated display page.
	std::tie(lane.page_width, lane.page_height) = PageDisplayDimensions(*lane.page);
	lane.page_label = g.needs_label ? PdfPageLabel(g, lane.page) : string();
	lane.page_is_ocr = LoadWordsForPage(lane.page, opt, lane.boxes, lane.ocr);
	// A page lists its words from left to right, which is backwards for Hebrew and Arabic and
	// across the columns of vertical Chinese and Japanese.
	if (std::any_of(lane.boxes.begin(), lane.boxes.end(), [](const pdf_page::Word &word) {
		    return word.right_to_left || (word.rotation == 1 && !LayoutLinesNeedSpace(word.text, word.text));
	    })) {
		const auto lines = LayoutLines(LayoutWordsFromBoxes(lane.boxes), lane.page_width, lane.page_height);
		std::vector<pdf_page::Word> as_read;
		as_read.reserve(lane.boxes.size());
		for (const auto &line : lines) {
			for (const size_t word : line.words) {
				as_read.push_back(std::move(lane.boxes[word]));
			}
		}
		lane.boxes = std::move(as_read);
	}
	if (g.needs_grouping) {
		GroupWords(lane);
	}
	for (auto &word : lane.boxes) {
		pdf_page::LimitHeight(word);
	}
}

static unique_ptr<GlobalTableFunctionState> ReadPdfWordsInit(ClientContext &context, TableFunctionInitInput &input) {
	auto &bind = input.bind_data->Cast<PdfReadBindData>();
	auto g = make_uniq<ReadPdfWordsScan>(context, bind.files[0], bind.opt);
	g->column_ids = input.column_ids;
	for (auto column_id : g->column_ids) {
		g->needs_grouping = g->needs_grouping || column_id == 11 || column_id == 12;
		g->needs_label = g->needs_label || column_id == 15;
	}
	return std::move(g);
}

static void WordsWriteColumn(const ReadPdfWordsScan &g, const ReadPdfWordsLane &lane, column_t column, Vector &out,
                             idx_t row, idx_t word) {
	const auto *native = lane.page_is_ocr ? nullptr : &lane.boxes[word];
	const auto *ocr = lane.page_is_ocr ? &lane.ocr.words[word] : nullptr;
	switch (column) {
	case 0:
		return OutString(out, row, g.Path());
	case 1:
		return OutInt32(out, row, lane.page_idx + 1);
	case 2:
		return OutString(out, row, native ? native->text : ocr->text);
	case 3:
		return OutDouble(out, row, native ? native->x0 : ocr->x0);
	case 4:
		return OutDouble(out, row, native ? native->y0 : ocr->y0);
	case 5:
		return OutDouble(out, row, native ? native->x1 : ocr->x1);
	case 6:
		return OutDouble(out, row, native ? native->y1 : ocr->y1);
	case 7:
		return native && native->has_font ? OutString(out, row, native->font_name) : OutStringNull(out, row);
	case 8:
		return native && native->has_font ? OutDouble(out, row, native->font_size) : OutDoubleNull(out, row);
	case 9:
		return OutString(out, row, native ? "text" : "ocr");
	case 10:
		return ocr ? OutDouble(out, row, ocr->confidence) : OutDoubleNull(out, row);
	case 11:
		return OutInt32(out, row, lane.line_ids[word]);
	case 12:
		return OutInt32(out, row, lane.column_ids[word]);
	case 13:
		return OutDouble(out, row, lane.page_width);
	case 14:
		return OutDouble(out, row, lane.page_height);
	case 15:
		return OutStringOrNull(out, row, lane.page_label);
	default:
		throw InternalException("read_pdf words: unknown column %llu", column);
	}
}

static void ReadPdfWordsDecode(ClientContext &context, TableFunctionInput &data_p, DataChunk &output) {
	auto &bind = data_p.bind_data->Cast<PdfReadBindData>();
	auto &g = data_p.global_state->Cast<ReadPdfWordsScan>();
	auto &lane = data_p.local_state->Cast<ReadPdfWordsLane>();
	idx_t count = 0;
	while (count < STANDARD_VECTOR_SIZE) {
		if (lane.word_idx >= lane.WordCount()) {
			context.BlockingInterruptCheck();
			if (!lane.NextPage(g)) {
				lane.boxes.clear();
				lane.ocr.words.clear();
				break;
			}
			WordsLoadPage(g, bind.opt, lane);
			continue;
		}
		const idx_t rows = MinValue<idx_t>(STANDARD_VECTOR_SIZE - count, lane.WordCount() - lane.word_idx);
		for (idx_t col = 0; col < g.column_ids.size(); col++) {
			for (idx_t row = 0; row < rows; row++) {
				WordsWriteColumn(g, lane, g.column_ids[col], output.data[col], count + row, lane.word_idx + row);
			}
		}
		lane.word_idx += rows;
		count += rows;
	}
	output.SetChildCardinality(count);
}

void RegisterReadWords(PdfRegistry &registry) {
	TableFunction read_pdf_words("read_pdf_words", {LogicalType::VARCHAR}, ReadPdfWordsDecode, ReadPdfWordsBind,
	                             ReadPdfWordsInit);
	read_pdf_words.projection_pushdown = true;
	AddOcrNamedParams(read_pdf_words);
	AddNamedParameter(read_pdf_words, "ignore_errors", LogicalType::BOOLEAN);
	registry.RegisterReader(NativePdfReader<PdfReadBindData, ReadPdfWordsLane>(read_pdf_words));
}

} // namespace pdf
} // namespace duckdb
