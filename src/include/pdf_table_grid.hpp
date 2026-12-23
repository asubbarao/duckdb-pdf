// Table engine: words and ruling lines into grids of cells.
#pragma once

#include "page_reader.hpp"
#include "pdf_common.hpp"
#include "pdf_layout.hpp"

namespace duckdb {
namespace pdf {

// A page's rules come first: rules that touch form a grid, and the words inside go to its
// cells (pdf_ruled_tables.hpp). Rows and columns that the page leaves unruled are found
// inside those cells. The remaining words can form tables without rules: rows whose
// cells stand apart, cut into columns at the gutters that run down between them. Prose in
// columns, tables of contents, drawings and formulas look similar and are turned away.
struct PdfWord {
	double xMin = 0.0;
	double yMin = 0.0;
	double xMax = 0.0;
	double yMax = 0.0;
	double font_size = 0.0;
	string text;
};

std::vector<PdfWord> TableWordsFromBoxes(const std::vector<MergedTextBox> &boxes);

// Whether the text holds a row of dots, as between a title and its page number.
bool HasDottedLeader(const string &text);

struct PageTable {
	std::vector<std::vector<string>> cells; // row by row
	// Its place on the page.
	double x0 = 0.0;
	double y0 = 0.0;
	double x1 = 0.0;
	double y1 = 0.0;
	bool is_ruled = false; // drawn with lines, not found from the gaps between words

	// Whether the box of a word is one of those in the cells.
	bool Contains(double word_x0, double word_y0, double word_x1, double word_y1) const {
		const double x = 0.5 * (word_x0 + word_x1), y = 0.5 * (word_y0 + word_y1);
		return x >= x0 && x <= x1 && y >= y0 && y <= y1;
	}
};

// The tables of a page, from top to bottom: those its rules draw, and those the
// whitespace between the remaining words shows.
std::vector<PageTable> ReconstructTableGrids(std::vector<PdfWord> page_words, const std::vector<pdf_page::Rule> &rules,
                                             bool force = false);

} // namespace pdf
} // namespace duckdb
