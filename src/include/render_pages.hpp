// pdf_render: pages as PNG or SVG, in memory or on disk.
#pragma once

#include "pdf_input.hpp"

namespace duckdb {
namespace pdf {

// One page, 1-based, as a `format` ('png' or 'svg') picture.
string RenderPage(ClientContext &context, const PdfDocument &doc, int32_t page_no, int32_t dpi, const string &format);

} // namespace pdf
} // namespace duckdb
