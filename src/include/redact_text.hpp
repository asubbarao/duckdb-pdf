// Which glyphs a redaction takes off a page, and whether the result holds.
#pragma once

#include "page_drawing.hpp"
#include "qpdf_ops.hpp"

#include <string>
#include <vector>

namespace duckdb {
namespace pdf {

struct TextRedaction {
	std::vector<pdf_qpdf::RedactedString> strings;
	std::vector<pdf_page::Area> kept; // where the glyphs stand that stay
	// Why taking out glyphs is not enough on this page; empty when it is.
	std::string obstacle;
};

TextRedaction PlanTextRedaction(const pdf_page::PageDrawing &page, const std::vector<pdf_qpdf::RedactBar> &bars);

// Whether the written page has no glyph under the bars, and all the others where they were.
bool TextRedactionHolds(const TextRedaction &plan, const pdf_page::PageDrawing &written,
                        const std::vector<pdf_qpdf::RedactBar> &bars);

} // namespace pdf
} // namespace duckdb
