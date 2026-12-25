// read_pdf(grain := 'line')
#include "page_scan.hpp"
#include "pdf_layout.hpp"
#include "pdf_page_ocr.hpp"
#include "registry.hpp"

namespace duckdb {
namespace pdf {

//===--------------------------------------------------------------------===//
// read_pdf(grain := 'line')  -> one row per layout-preserving line of text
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
	ParseNamed(input, result->opt);
	result->files = ResolveFiles(context, input);
	PdfCheckOcrPaths(context, result->opt);
	return_types = {LogicalType::VARCHAR, LogicalType::INTEGER, LogicalType::INTEGER, LogicalType::VARCHAR,
	                LogicalType::VARCHAR};
	names = {"filename", "page", "line", "text", "label"};
	return std::move(result);
}

struct ReadPdfLinesLane : public PdfPageLane {
	vector<string> lines;
	string page_label;
	idx_t line_idx = 0;
};

static void LinesLoadPage(const PdfPageScan &g, const PdfOptions &opt, ReadPdfLinesLane &lane) {
	PopplerDocGuard poppler_guard;
	lane.lines.clear();
	lane.line_idx = 0;
	if (!lane.page) {
		return;
	}
	const bool auto_layout = LayoutIsAuto(opt.layout);
	auto layout = LayoutFromString(opt.layout, false, opt.function);
	auto dimensions = PageDisplayDimensions(*lane.page);
	lane.page_label = PdfPageLabel(g, lane.page);
	// 'auto' takes the geometry engine, so a line here is the same object a
	// read_pdf_words `line` id names, except that a line ending in a hyphen is
	// joined to the next line of its column. The poppler modes still split rendered
	// page text on newlines, which is why their line numbers can disagree on
	// a multi-column page.
	string text = LayoutAwarePageText(lane.page, auto_layout, layout, dimensions.first, dimensions.second);
	bool has_native = pdf_ocr::HasGlyphs(text);
	if (opt.force_ocr || (opt.auto_ocr && AutoOcrWantsPageText(lane.page, text))) {
		auto recognized = OcrPageResult(lane.page.get(), opt, !opt.force_ocr || has_native);
		const bool ocr_adds = opt.force_ocr || !has_native || GlyphCount(recognized.text) > ReadableGlyphCount(text);
		if (ocr_adds && pdf_ocr::HasGlyphs(recognized.text))
			text = std::move(recognized.text);
	}
	size_t start = 0;
	while (start <= text.size()) {
		size_t nl = text.find('\n', start);
		if (nl == string::npos) {
			lane.lines.push_back(text.substr(start));
			break;
		}
		lane.lines.push_back(text.substr(start, nl - start));
		start = nl + 1;
	}
	// Drop trailing empty/whitespace-only lines so a page does not emit a
	// run of blank rows; interior blank lines are preserved as-is.
	while (!lane.lines.empty() && lane.lines.back().find_first_not_of(" \t\r\f\v") == string::npos) {
		lane.lines.pop_back();
	}
}

static unique_ptr<GlobalTableFunctionState> ReadPdfLinesInit(ClientContext &context, TableFunctionInitInput &input) {
	auto &bind = input.bind_data->Cast<ReadPdfLinesBindData>();
	return make_uniq<PdfPageScan>(context, bind.files[0], bind.opt);
}

static void ReadPdfLinesScan(ClientContext &context, TableFunctionInput &data_p, DataChunk &output) {
	auto &bind = data_p.bind_data->Cast<ReadPdfLinesBindData>();
	auto &g = data_p.global_state->Cast<PdfPageScan>();
	auto &lane = data_p.local_state->Cast<ReadPdfLinesLane>();
	idx_t count = 0;
	while (count < STANDARD_VECTOR_SIZE) {
		if (lane.line_idx >= lane.lines.size()) {
			context.BlockingInterruptCheck();
			if (!lane.NextPage(g)) {
				break;
			}
			LinesLoadPage(g, bind.opt, lane);
			continue;
		}
		OutString(output.data[0], count, g.Path());
		OutInt32(output.data[1], count, lane.page_idx + 1);
		OutInt32(output.data[2], count, (int32_t)lane.line_idx + 1);
		OutString(output.data[3], count, lane.lines[lane.line_idx]);
		OutStringOrNull(output.data[4], count, lane.page_label);
		lane.line_idx++;
		count++;
	}
	output.SetChildCardinality(count);
}

void RegisterReadLines(PdfRegistry &registry) {
	TableFunction read_pdf_lines("read_pdf_lines", {LogicalType::VARCHAR}, ReadPdfLinesScan, ReadPdfLinesBind,
	                             ReadPdfLinesInit);
	AddOcrNamedParams(read_pdf_lines);
	AddNamedParameter(read_pdf_lines, "ignore_errors", LogicalType::BOOLEAN);
	AddNamedParameter(read_pdf_lines, "layout", LogicalType::VARCHAR);
	registry.readers.AddReader("line", NativePdfReader<ReadPdfLinesBindData, ReadPdfLinesLane>(read_pdf_lines));
}

} // namespace pdf
} // namespace duckdb
