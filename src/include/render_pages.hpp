// pdf_render: pages as PNG or SVG, in memory or on disk.
#pragma once

#include "pdf_input.hpp"

namespace duckdb {
namespace pdf {

// One page, counted from 1, as PNG bytes or as an SVG that embeds them. Throws for a page,
// resolution or format that does not exist.
string RenderPage(ClientContext &context, const PdfDocument &doc, int32_t page_no, int32_t dpi, const string &format);

} // namespace pdf
} // namespace duckdb
