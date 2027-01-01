// Page words -> lines -> blocks -> classified elements, for the element and chunk grains.
#pragma once

#include "page_scan.hpp"
#include "pdf_layout.hpp"
#include "pdf_table_grid.hpp"

namespace duckdb {
namespace pdf {

// A heading by size is at least this multiple of the body's font size.
static constexpr double ELEM_HEADING_SIZE_RATIO = 1.145;

struct PdfElementRow {
	int page_number = 0; // 1-based
	int element_idx = 0; // 1-based within page, reading order
	string element_type; // heading | paragraph | list_item | other, and table when asked for
	string text;
	double font_size = 0.0;
	bool has_font = false;
	string font_name;
	bool has_font_name = false;
	double x0 = 0.0, y0 = 0.0, x1 = 0.0, y1 = 0.0;
	double relative_size = 0.0; // text size over the body's, 0 when unknown
	// The lines of the page it is made of, the end exclusive.
	size_t first_line = 0;
	size_t end_line = 0;
};

// Rule 5: does this line text open with a bullet glyph or numeric marker?
bool ElemIsListMarkerLine(const string &line_text);

// pdf_text(format: 'markdown'): turn a detected list line into a GitHub-flavoured item.
// Unicode bullets become "- "; numbered markers keep their digits, ZWSP gone.
string ElemMarkdownListLine(const string &plain);

// A tilted or turned scan is put into lines and tables as it was read, straight and the
// right way up. The boxes called `on_page` are in the frame of the page as scanned; for
// every other page the two are the same.
struct ElemWord : pdf_page::Word {
	explicit ElemWord(pdf_page::Word box) : pdf_page::Word(std::move(box)), on_page {x0, y0, x1, y1} {
	}
	pdf_ocr::Box on_page;
	double size_signal = 0.0; // OCR box height, standing in for the font size it lacks
	bool has_size_signal = false;
	bool space_before = false; // whether a space parts it from the word before it on its line
	int table = -1;            // stands for a whole table: its index in the page's tables
	// Where the page draws the bullet in front of the word as a shape, if it does.
	double bullet_x0 = 0.0, bullet_x1 = 0.0;
};

struct ElemLine {
	double x0 = 0.0, y0 = 0.0, x1 = 0.0, y1 = 0.0;
	pdf_ocr::Box on_page;
	double reading_y0 = 0.0, reading_y1 = 0.0; // extent down the page as the text is read
	double reading_x0 = 0.0, reading_x1 = 0.0; // ...and across it
	double column_x0 = 0.0, column_x1 = 0.0;   // ...and how far the lines of its column reach
	std::vector<ElemWord> words;
	string text;
	double font_size = 0.0;   // dominant (modal by char count); 0 => unknown
	double size_signal = 0.0; // classification size; font size or OCR box height
	bool has_font = false;
	int table = -1;                 // the table this line stands for: its index in the page's tables
	bool is_contents_entry = false; // set by the markdown writer
};

// Character-count-weighted font-size histogram; keys are sizes rounded to
// 0.01pt so float jitter from poppler does not split one logical size.
using ElemFontHistogram = std::map<long long, size_t>;

// One page's lines, and how many characters it sets in each font size.
struct PdfElementPage {
	int page_number = 0; // 1-based
	double height = 0.0;
	double width = 0.0; // of the page as displayed
	int rotation = 0;   // quarter turns of the text when all of it is turned alike, else 0
	bool is_ocr = false;
	std::vector<ElemLine> lines;
	std::vector<PageTable> tables;
	ElemFontHistogram font_sizes;
};

using PdfElementScan = PdfWholeFileScan<PdfElementPage>;

// With `find_tables`, the words of each table leave the lines, and one line stands for it.
PdfElementPage ReadElementPage(const PdfPage &page, int page_idx, const PdfOptions &opt, bool find_tables = false);

// Helps to read the pages of a file; the results are in scan.WaitForPages().
inline void ReadElementPages(ClientContext &context, PdfElementScan &scan, const PdfOptions &opt) {
	scan.ReadPages(context, [&](const PdfPage &page, int page_idx) { return ReadElementPage(page, page_idx, opt); });
}

// The font size of most characters of the pages (rule 3); 0 when none has a font.
double DocumentBodySize(const std::vector<PdfElementPage> &pages);

// Segments and classifies the lines of all requested pages. The body size (rule 3) and
// running headers need the whole document, which is why this is a second step.
std::vector<PdfElementRow> ClassifyElements(const std::vector<PdfElementPage> &pages);

} // namespace pdf
} // namespace duckdb
