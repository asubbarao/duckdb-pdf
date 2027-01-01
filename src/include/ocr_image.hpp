// ocr_image and poppler_version
#pragma once

#include "pdf_common.hpp"

namespace duckdb {
namespace pdf {

// Prefix IO errors for ocr_image; avoid double-prefix if message already has it.
void RethrowOcrImageError(const std::exception &e);

// The options of the scalar and of the table function ocr_image are the same. Each can be
// spelled like the option of the readers: 'psm' or 'ocr_psm'.
string OcrImageOptionName(const string &name);
// Sets an option by its short name; NULL keeps the default.
void SetOcrImageOption(pdf_ocr::Options &options, string &endpoint, const string &name, const Value &value);
// Checks the options, and connects `endpoint`, the address of a server with a vision model.
void FinishOcrImageOptions(ClientContext &context, pdf_ocr::Options &options, const string &endpoint);

} // namespace pdf
} // namespace duckdb
