// Page words -> lines -> blocks -> classified elements, for the element and chunk grains.
#pragma once

#include "page_scan.hpp"
#include "pdf_layout.hpp"

namespace duckdb {
namespace pdf {

struct PdfElementRow {
	int page_number = 0; // 1-based
	int element_idx = 0; // 1-based within page, reading order
	string element_type; // heading | paragraph | list_item | other
	string text;
	double font_size = 0.0;
	bool has_font = false;
	string font_name;
	bool has_font_name = false;
	double x0 = 0.0, y0 = 0.0, x1 = 0.0, y1 = 0.0;
};

// Rule 5: does this line text open with a bullet glyph or numeric marker?
bool ElemIsListMarkerLine(const string &line_text);

// pdf_to_markdown: turn a detected list line into a GitHub-flavoured item.
// Unicode bullets become "- "; numbered markers keep their digits, ZWSP gone.
string ElemMarkdownListLine(const string &plain);

struct ElemWord : MergedTextBox {
	explicit ElemWord(MergedTextBox box) : MergedTextBox(std::move(box)) {
	}
	double size_signal = 0.0; // OCR box height, standing in for the font size it lacks
	bool has_size_signal = false;
};

struct ElemLine {
	double x0 = 0.0, y0 = 0.0, x1 = 0.0, y1 = 0.0;
	double reading_y0 = 0.0, reading_y1 = 0.0; // extent down the page as the text is read
	std::vector<ElemWord> words;
	string text;
	double font_size = 0.0;   // dominant (modal by char count); 0 => unknown
	double size_signal = 0.0; // classification size; font size or OCR box height
	bool has_font = false;
};

// Character-count-weighted font-size histogram; keys are sizes rounded to
// 0.01pt so float jitter from poppler does not split one logical size.
using ElemFontHistogram = std::map<long long, size_t>;

// One page's lines, and how many characters it sets in each font size.
struct PdfElementPage {
	int page_number = 0; // 1-based
	double height = 0.0;
	bool is_ocr = false;
	std::vector<ElemLine> lines;
	ElemFontHistogram font_sizes;
};

using PdfElementScan = PdfWholeFileScan<PdfElementPage>;

PdfElementPage ReadElementPage(const PdfPage &page, int page_idx, const PdfOptions &opt);

// Helps to read the pages of a file; the results are in scan.WaitForPages().
inline void ReadElementPages(ClientContext &context, PdfElementScan &scan, const PdfOptions &opt) {
	scan.ReadPages(context, [&](const PdfPage &page, int page_idx) { return ReadElementPage(page, page_idx, opt); });
}

// Segments and classifies the lines of all requested pages. The body size (rule 3) and
// running headers need the whole document, which is why this is a second step.
std::vector<PdfElementRow> ClassifyElements(const std::vector<PdfElementPage> &pages);

} // namespace pdf
} // namespace duckdb
