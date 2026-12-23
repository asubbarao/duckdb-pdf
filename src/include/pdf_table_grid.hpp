// Table engine: words and ruling lines into grids of cells.
#pragma once

#include "page_reader.hpp"
#include "pdf_common.hpp"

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

// Reconstruct one table from its words alone. Returns an empty grid when they do not form
// one (prose, a single column or row, irregular rows).
std::vector<std::vector<string>> ReconstructPageGrid(std::vector<PdfWord> page_words, bool force = false);

// The tables of a page, from top to bottom: those its rules draw, and those the
// whitespace between the remaining words shows.
std::vector<std::vector<std::vector<string>>>
ReconstructTableGrids(std::vector<PdfWord> page_words, const std::vector<pdf_page::Rule> &rules, bool force = false);

} // namespace pdf
} // namespace duckdb
