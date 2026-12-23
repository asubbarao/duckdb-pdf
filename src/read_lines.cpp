// read_pdf(grain := 'line')
#include "native_reader.hpp"
#include "pdf_input.hpp"
#include "pdf_layout.hpp"
#include "pdf_options.hpp"
#include "pdf_page_ocr.hpp"
#include "registry.hpp"

namespace duckdb {
namespace pdf {

//===--------------------------------------------------------------------===//
// read_pdf_lines  -> one row per layout-preserving line of text
// (analog to the community `read_lines` extension, but PDF-aware). Splits each
// page's extracted text on newlines; honors the same `layout` knob as read_pdf.
//===--------------------------------------------------------------------===//
struct ReadPdfLinesBindData : public TableFunctionData {
	vector<string> files;
	PdfOptions opt;
};

static unique_ptr<FunctionData> ReadPdfLinesBind(ClientContext &context, TableFunctionBindInput &input,
                                                 vector<LogicalType> &return_types, vector<Identifier> &names) {
	auto result = make_uniq<ReadPdfLinesBindData>();
	result->files = ResolveFiles(context, StringValue::Get(input.inputs[0]));
	ParseNamed(input.named_parameters, result->opt);
	PdfCheckOcrPaths(context, result->opt);
	return_types = {LogicalType::VARCHAR, LogicalType::INTEGER, LogicalType::INTEGER, LogicalType::VARCHAR,
	                LogicalType::VARCHAR};
	names = {"filename", "page", "line", "text", "label"};
	return std::move(result);
}

struct ReadPdfLinesState : public GlobalTableFunctionState {
	idx_t file_idx = 0;
	int page_idx = 0; // 0-based
	int page_count = 0;
	int last_page_0 = 0;
	idx_t line_idx = 0;
	string file_bytes;
	unique_ptr<poppler::document> doc;
	vector<string> lines;
	string current_file;
	string page_label;
	bool has_page_labels = false;
	idx_t MaxThreads() const override {
		return 1;
	}
};

static void LinesOpenFile(ClientContext &context, const ReadPdfLinesBindData &bind, ReadPdfLinesState &g) {
	std::lock_guard<std::recursive_mutex> poppler_guard(PopplerMutex());
	g.current_file = bind.files[g.file_idx];
	ReadAllBytes(context, g.current_file, g.file_bytes);
	g.doc = LoadDoc(g.file_bytes, bind.opt.password, g.current_file);
	g.has_page_labels = pdf_qpdf::HasPageLabels(g.file_bytes, bind.opt.password);
	g.page_count = g.doc->pages();
	g.page_idx = bind.opt.first_page > 0 ? bind.opt.first_page - 1 : 0;
	g.last_page_0 = bind.opt.last_page < 0 ? g.page_count : MinValue<int>(bind.opt.last_page, g.page_count);
	g.lines.clear();
	g.line_idx = 0;
	g.page_label.clear();
}

static bool LinesLoadPage(ReadPdfLinesState &g, const PdfOptions &opt) {
	std::lock_guard<std::recursive_mutex> poppler_guard(PopplerMutex());
	g.lines.clear();
	g.line_idx = 0;
	g.page_label.clear();
	if (g.page_idx >= g.last_page_0) {
		return false;
	}
	const bool auto_layout = LayoutIsAuto(opt.layout);
	auto layout = LayoutFromString(opt.layout, false);
	unique_ptr<poppler::page> page(g.doc->create_page(g.page_idx));
	if (page) {
		auto poppler_label = UStringToUtf8(page->label());
		if (g.has_page_labels) {
			g.page_label = std::move(poppler_label);
		}
		// 'auto' takes the geometry engine, so a line here is the same object a
		// read_pdf_words `line` id names, except that a line ending in a hyphen is
		// joined to the next line of its column. The poppler modes still split rendered
		// page text on newlines, which is why their line numbers can disagree on
		// a multi-column page.
		string text = auto_layout ? LayoutPageText(LayoutWordsFromBoxes(MergeSpacelessBoxes(
		                                               page->text_list(poppler::page::text_list_include_font))),
		                                           page->page_rect().width(), page->page_rect().height())
		                          : PopplerPageText(*page, layout);
		bool has_native = pdf_ocr::HasGlyphs(text);
		if (opt.force_ocr || (opt.auto_ocr && AutoOcrWantsPageText(page.get(), text))) {
			auto recognized = OcrPageResult(page.get(), opt, !opt.force_ocr || has_native);
			const bool ocr_adds =
			    opt.force_ocr || !has_native || GlyphCount(recognized.text) > ReadableGlyphCount(text);
			if (ocr_adds && pdf_ocr::HasGlyphs(recognized.text))
				text = std::move(recognized.text);
		}
		size_t start = 0;
		while (start <= text.size()) {
			size_t nl = text.find('\n', start);
			if (nl == string::npos) {
				g.lines.push_back(text.substr(start));
				break;
			}
			g.lines.push_back(text.substr(start, nl - start));
			start = nl + 1;
		}
		// Drop trailing empty/whitespace-only lines so a page does not emit a
		// run of blank rows; interior blank lines are preserved as-is.
		while (!g.lines.empty() && g.lines.back().find_first_not_of(" \t\r\f\v") == string::npos) {
			g.lines.pop_back();
		}
	}
	return true;
}

static unique_ptr<GlobalTableFunctionState> ReadPdfLinesInit(ClientContext &context, TableFunctionInitInput &input) {
	auto &bind = input.bind_data->Cast<ReadPdfLinesBindData>();
	auto g = make_uniq<ReadPdfLinesState>();
	if (!bind.files.empty()) {
		LinesOpenFile(context, bind, *g);
		LinesLoadPage(*g, bind.opt);
	}
	return std::move(g);
}

static void ReadPdfLinesScan(ClientContext &context, TableFunctionInput &data_p, DataChunk &output) {
	auto &bind = data_p.bind_data->Cast<ReadPdfLinesBindData>();
	auto &g = data_p.global_state->Cast<ReadPdfLinesState>();
	idx_t count = 0;
	while (count < STANDARD_VECTOR_SIZE) {
		if (!g.doc) {
			break;
		}
		if (g.line_idx >= g.lines.size()) {
			g.page_idx++;
			if (g.page_idx >= g.last_page_0) {
				g.file_idx++;
				if (g.file_idx >= bind.files.size()) {
					g.doc.reset();
					break;
				}
				LinesOpenFile(context, bind, g);
			}
			LinesLoadPage(g, bind.opt);
			continue;
		}
		OutString(output.data[0], count, g.current_file);
		OutInt32(output.data[1], count, g.page_idx + 1);
		OutInt32(output.data[2], count, (int32_t)g.line_idx + 1);
		OutString(output.data[3], count, g.lines[g.line_idx]);
		OutStringOrNull(output.data[4], count, g.page_label);
		g.line_idx++;
		count++;
	}
	output.SetChildCardinality(count);
}

void RegisterReadLines(PdfRegistry &registry) {
	TableFunction read_pdf_lines("read_pdf_lines", {LogicalType::VARCHAR}, ReadPdfLinesScan, ReadPdfLinesBind,
	                             ReadPdfLinesInit);
	AddCommonNamedParams(read_pdf_lines);
	AddNamedParameter(read_pdf_lines, "layout", LogicalType::VARCHAR);
	registry.readers.Add("line", NativePdfReader<ReadPdfLinesBindData>(read_pdf_lines));
}

} // namespace pdf
} // namespace duckdb
