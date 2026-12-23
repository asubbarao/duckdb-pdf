// pdf_render: pages as PNG or SVG, in memory or on disk.
#pragma once

#include "pdf_common.hpp"

namespace duckdb {
namespace pdf {

string DocToSvg(poppler::document &doc, int32_t page_no, int32_t dpi);

string DocToPng(poppler::document &doc, int32_t page_no, int32_t dpi);

} // namespace pdf
} // namespace duckdb
