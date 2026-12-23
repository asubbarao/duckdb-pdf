// Table engine: words and ruling lines into grids of cells.
#pragma once

#include "pdf_common.hpp"

namespace duckdb {
namespace pdf {

//===--------------------------------------------------------------------===//
// Table reconstruction (geometry over positioned words + optional ruling lines)
//
// Words come from poppler-cpp page::text_list() (or OCR). poppler-cpp does not
// expose path/graphics operators, so lattice (ruled) tables are recovered by
// parsing the page content stream with qpdf (already a hard dependency) for
// axis-aligned stroke segments and rectangles. That qpdf parse lives in the
// isolated C++17 translation unit (qpdf_ops.cpp) and returns raw RuledSegment
// values; ALL of the geometry below — including turning those segments into
// clustered rule positions — is pure std/poppler math with no qpdf types.
//
// Strategy:
//  1. LATTICE (preferred when present): vertical/horizontal stroke rules become
//     the authoritative column/row separators.
//  2. STREAM / whitespace (fallback): provisional per-row cells + a *global*
//     column model that votes on both left (xMin) and right (xMax) alignment so
//     right- / decimal-aligned numeric columns are not shattered.
//  3. MULTI-LINE CELLS: continuation rows (sparse rows continuing a previous
//     cell) are merged; the regularity gate is looser than the old "identical
//     filled-count majority" check while still rejecting body prose.
//===--------------------------------------------------------------------===//
struct PdfWord {
	double xMin = 0.0;
	double yMin = 0.0;
	double xMax = 0.0;
	double yMax = 0.0;
	double font_size = 0.0;
	string text;
};

struct RulingLines {
	std::vector<double> v_rules; // vertical rule x positions (sorted)
	std::vector<double> h_rules; // horizontal rule y positions (sorted)
	bool Usable() const {
		return v_rules.size() >= 3 && h_rules.size() >= 3; // outer box + ≥1 internal
	}
};

// Geometry consumer for the qpdf-collected ruling segments — no qpdf here.
// Converts raw stroke segments on one page (0-based `page_index0`) into
// clustered vertical/horizontal rule positions in poppler text_list space
// (top-down y). qpdf reports segments in PDF user space (origin bottom-left);
// horizontal rules are flipped with y' = page_height - y so they share the word
// coordinate system. Segments below a minimum length (tick marks / fragments)
// are ignored, and rules within 1.5pt are merged. This is exactly the geometry
// the old inline ExtractRulingLines performed after the qpdf content parse.
RulingLines RulesForPage(const std::vector<pdf_qpdf::RuledSegment> &segments, int page_index0);

// Reconstruct one page's words into a grid of text cells. Returns an empty grid
// for non-tabular pages (prose, single column/row, irregular cell counts).
// When `rules` is non-null and usable, lattice separators are authoritative.
std::vector<std::vector<string>> ReconstructPageGrid(std::vector<PdfWord> page_words,
                                                     const RulingLines *rules = nullptr,
                                                     bool allow_dense_continuation = false, bool force = false);

// Find independent whitespace tables on a page. Ruled pages stay on the
// existing lattice path; only the borderless path is segmented here.
std::vector<std::vector<std::vector<string>>>
ReconstructTableGrids(std::vector<PdfWord> page_words, const RulingLines *rules = nullptr, bool force = false);

} // namespace pdf
} // namespace duckdb
