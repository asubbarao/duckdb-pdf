// ocr_image and poppler_version
#pragma once

#include "pdf_common.hpp"

namespace duckdb {
namespace pdf {

// Prefix IO errors for ocr_image; avoid double-prefix if message already has it.
void RethrowOcrImageError(const std::exception &e);

} // namespace pdf
} // namespace duckdb
