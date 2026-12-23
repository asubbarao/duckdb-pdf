// read_pdf_words
#include "native_reader.hpp"
#include "pdf_input.hpp"
#include "pdf_layout.hpp"
#include "pdf_options.hpp"
#include "pdf_page_ocr.hpp"
#include "registry.hpp"

namespace duckdb {
namespace pdf {

//===--------------------------------------------------------------------===//
// read_pdf_words  -> one row per word with bbox + font (layout/table substrate)
//
// Extra columns (app-LOC killers for mark / detect packs):
//   line        — 1-based geometric line id within the page (vertical-overlap
//                 clustering, same rule as read_pdf_elements). Enables equi-join
//                 of words→lines and string_agg line rebuild without a second
//                 Poppler walk or DIY y_key clustering.
//   page_width  — crop-box width in points for the word's page (matches
//   page_height    read_pdf width/height; no max-bbox geometry hacks).
//===--------------------------------------------------------------------===//
struct ReadPdfWordsBindData : public TableFunctionData {
	vector<string> files;
	PdfOptions opt;
};

static unique_ptr<FunctionData> ReadPdfWordsBind(ClientContext &context, TableFunctionBindInput &input,
                                                 vector<LogicalType> &return_types, vector<Identifier> &names) {
	auto result = make_uniq<ReadPdfWordsBindData>();
	result->files = ResolveFiles(context, StringValue::Get(input.inputs[0]));
	ParseNamed(input.named_parameters, result->opt);
	PdfCheckOcrPaths(context, result->opt);
	return_types = {LogicalType::VARCHAR, LogicalType::INTEGER, LogicalType::VARCHAR, LogicalType::DOUBLE,
	                LogicalType::DOUBLE,  LogicalType::DOUBLE,  LogicalType::DOUBLE,  LogicalType::VARCHAR,
	                LogicalType::DOUBLE,  LogicalType::VARCHAR, LogicalType::DOUBLE,  LogicalType::INTEGER,
	                LogicalType::INTEGER, LogicalType::DOUBLE,  LogicalType::DOUBLE,  LogicalType::VARCHAR};
	names = {"filename",  "page",   "word",       "x0",   "y0",           "x1",         "y1",          "font_name",
	         "font_size", "source", "confidence", "line", "column_index", "page_width", "page_height", "label"};
	return std::move(result);
}

struct ReadPdfWordsState : public GlobalTableFunctionState {
	idx_t file_idx = 0;
	int page_idx = 0;
	int page_count = 0;
	int last_page_0 = 0;
	idx_t word_idx = 0;
	string file_bytes;
	unique_ptr<poppler::document> doc;
	std::vector<MergedTextBox> boxes;
	std::vector<OcrWord> ocr_boxes;
	// Parallel to boxes / ocr_boxes (whichever is active for the page).
	std::vector<int32_t> line_ids;
	std::vector<int32_t> column_ids;
	double page_width = 0.0;
	double page_height = 0.0;
	string page_label;
	bool has_page_labels = false;
	bool page_is_ocr = false;
	string current_file;
	idx_t MaxThreads() const override {
		return 1;
	}
};

// Geometric line ids for a page of word bboxes. Same vertical-overlap rule as
// Word grouping for read_pdf_words. Both the line id and the
// column id come from the shared layout engine, so `line` means the same thing
// here, in read_pdf_lines and in read_pdf_elements: words that share a line of
// a column. Grouping words by vertical overlap alone — which is what this used
// to do — fuses the two halves of a multi-column page into one line.
struct WordGrouping {
	std::vector<int32_t> line;   // 1-based, reading order; 0 for blank boxes
	std::vector<int32_t> column; // 0-based, left to right
};

// `words` and `origin` are parallel and hold only the boxes that carry glyphs;
// the result is scattered back out to `total` entries so callers can index it
// by their own box index.
static WordGrouping GroupLayoutWords(const std::vector<LayoutWord> &words, const std::vector<size_t> &origin,
                                     size_t total, double page_width, double page_height) {
	WordGrouping out;
	out.line.assign(total, 0);
	out.column.assign(total, 0);
	std::vector<std::pair<double, double>> gutters;
	auto bands = LayoutColumnBands(words, page_width, page_height, &gutters);
	auto lines = LayoutLineIds(words, bands, gutters);
	for (size_t i = 0; i < origin.size(); i++) {
		out.line[origin[i]] = lines[i];
		out.column[origin[i]] = bands[i];
	}
	return out;
}

static WordGrouping GroupWordsNative(const std::vector<MergedTextBox> &boxes, double page_width, double page_height) {
	auto words = LayoutWordsFromBoxes(boxes);
	std::vector<size_t> origin;
	origin.reserve(boxes.size());
	for (size_t i = 0; i < boxes.size(); i++) {
		origin.push_back(i);
	}
	return GroupLayoutWords(words, origin, boxes.size(), page_width, page_height);
}

static WordGrouping GroupWordsOcr(const std::vector<OcrWord> &ocr, double page_width, double page_height) {
	std::vector<LayoutWord> words;
	std::vector<size_t> origin;
	words.reserve(ocr.size());
	origin.reserve(ocr.size());
	for (size_t i = 0; i < ocr.size(); i++) {
		if (!pdf_ocr::HasGlyphs(ocr[i].text)) {
			continue;
		}
		LayoutWord w;
		w.x0 = ocr[i].x0;
		w.y0 = ocr[i].y0;
		w.x1 = ocr[i].x1;
		w.y1 = ocr[i].y1;
		w.font_size = 0.0; // OCR reports no font; every word votes on the gutters
		w.text = ocr[i].text;
		words.push_back(std::move(w));
		origin.push_back(i);
	}
	return GroupLayoutWords(words, origin, ocr.size(), page_width, page_height);
}

static void WordsOpenFile(ClientContext &context, const ReadPdfWordsBindData &bind, ReadPdfWordsState &g) {
	std::lock_guard<std::recursive_mutex> poppler_guard(PopplerMutex());
	g.current_file = bind.files[g.file_idx];
	ReadAllBytes(context, g.current_file, g.file_bytes);
	g.doc = LoadDoc(g.file_bytes, bind.opt.password, g.current_file);
	g.has_page_labels = pdf_qpdf::HasPageLabels(g.file_bytes, bind.opt.password);
	g.page_count = g.doc->pages();
	g.page_idx = bind.opt.first_page > 0 ? bind.opt.first_page - 1 : 0;
	g.last_page_0 = bind.opt.last_page < 0 ? g.page_count : MinValue<int>(bind.opt.last_page, g.page_count);
	g.boxes.clear();
	g.ocr_boxes.clear();
	g.line_ids.clear();
	g.column_ids.clear();
	g.page_width = 0.0;
	g.page_height = 0.0;
	g.page_label.clear();
	g.page_is_ocr = false;
	g.word_idx = 0;
}

static bool WordsLoadPage(ReadPdfWordsState &g, const PdfOptions &opt) {
	std::lock_guard<std::recursive_mutex> poppler_guard(PopplerMutex());
	g.boxes.clear();
	g.ocr_boxes.clear();
	g.line_ids.clear();
	g.column_ids.clear();
	g.page_width = 0.0;
	g.page_height = 0.0;
	g.page_label.clear();
	g.page_is_ocr = false;
	g.word_idx = 0;
	if (g.page_idx >= g.last_page_0) {
		return false;
	}
	unique_ptr<poppler::page> page(g.doc->create_page(g.page_idx));
	if (page) {
		auto poppler_label = UStringToUtf8(page->label());
		// Dimensions and word boxes both follow the rotated display page.
		auto dimensions = PageDisplayDimensions(*page);
		g.page_width = dimensions.first;
		g.page_height = dimensions.second;
		if (g.has_page_labels) {
			g.page_label = std::move(poppler_label);
		}
		g.page_is_ocr = LoadWordsForPage(page.get(), opt, g.boxes, g.ocr_boxes);
		auto grouping = g.page_is_ocr ? GroupWordsOcr(g.ocr_boxes, g.page_width, g.page_height)
		                              : GroupWordsNative(g.boxes, g.page_width, g.page_height);
		g.line_ids = std::move(grouping.line);
		g.column_ids = std::move(grouping.column);
	}
	return true;
}

static unique_ptr<GlobalTableFunctionState> ReadPdfWordsInit(ClientContext &context, TableFunctionInitInput &input) {
	auto &bind = input.bind_data->Cast<ReadPdfWordsBindData>();
	auto g = make_uniq<ReadPdfWordsState>();
	if (!bind.files.empty()) {
		WordsOpenFile(context, bind, *g);
		WordsLoadPage(*g, bind.opt);
	}
	return std::move(g);
}

static void ReadPdfWordsScan(ClientContext &context, TableFunctionInput &data_p, DataChunk &output) {
	auto &bind = data_p.bind_data->Cast<ReadPdfWordsBindData>();
	auto &g = data_p.global_state->Cast<ReadPdfWordsState>();
	idx_t count = 0;
	while (count < STANDARD_VECTOR_SIZE) {
		if (!g.doc) {
			break;
		}
		bool page_done = g.page_is_ocr ? (g.word_idx >= g.ocr_boxes.size()) : (g.word_idx >= g.boxes.size());
		if (page_done) {
			// advance page, then file
			g.page_idx++;
			if (g.page_idx >= g.last_page_0) {
				g.file_idx++;
				if (g.file_idx >= bind.files.size()) {
					g.doc.reset();
					break;
				}
				WordsOpenFile(context, bind, g);
			}
			WordsLoadPage(g, bind.opt);
			continue;
		}
		OutString(output.data[0], count, g.current_file);
		OutInt32(output.data[1], count, g.page_idx + 1);
		if (g.page_is_ocr) {
			auto &w = g.ocr_boxes[g.word_idx];
			OutString(output.data[2], count, w.text);
			OutDouble(output.data[3], count, w.x0);
			OutDouble(output.data[4], count, w.y0);
			OutDouble(output.data[5], count, w.x1);
			OutDouble(output.data[6], count, w.y1);
			OutStringNull(output.data[7], count); // font_name NULL for OCR
			OutDoubleNull(output.data[8], count); // font_size NULL for OCR
			OutString(output.data[9], count, "ocr");
			OutDouble(output.data[10], count, w.confidence);
		} else {
			auto &b = g.boxes[g.word_idx];
			OutString(output.data[2], count, b.text);
			OutDouble(output.data[3], count, b.x0);
			OutDouble(output.data[4], count, b.y0);
			OutDouble(output.data[5], count, b.x1);
			OutDouble(output.data[6], count, b.y1);
			if (b.has_font) {
				OutString(output.data[7], count, b.font_name);
				OutDouble(output.data[8], count, b.font_size);
			} else {
				OutStringNull(output.data[7], count);
				OutDoubleNull(output.data[8], count);
			}
			OutString(output.data[9], count, "text");
			OutDoubleNull(output.data[10], count); // NULL confidence for native
		}
		// line / column / page geometry (always set when the page loaded)
		int32_t line_no = (g.word_idx < g.line_ids.size()) ? g.line_ids[g.word_idx] : 0;
		int32_t column_no = (g.word_idx < g.column_ids.size()) ? g.column_ids[g.word_idx] : 0;
		OutInt32(output.data[11], count, line_no);
		OutInt32(output.data[12], count, column_no);
		OutDouble(output.data[13], count, g.page_width);
		OutDouble(output.data[14], count, g.page_height);
		OutStringOrNull(output.data[15], count, g.page_label);
		g.word_idx++;
		count++;
	}
	output.SetChildCardinality(count);
}

void RegisterReadWords(PdfRegistry &registry) {
	TableFunction read_pdf_words("read_pdf_words", {LogicalType::VARCHAR}, ReadPdfWordsScan, ReadPdfWordsBind,
	                             ReadPdfWordsInit);
	AddCommonNamedParams(read_pdf_words);
	registry.RegisterFunction(NativePdfReader<ReadPdfWordsBindData>(read_pdf_words));
}

} // namespace pdf
} // namespace duckdb
