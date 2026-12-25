//===----------------------------------------------------------------------===//
// Bundled PDF base-14 substitute fonts + poppler private-API helpers
//
// Community-extension binaries ship as a single .duckdb_extension file with no
// companion font data. The OTFs live as embedded byte arrays (generated from
// third_party/fonts/ by scripts/embed_base14_fonts.py) and are extracted to a
// temp directory once, then registered with poppler GlobalParams::addFontFile
// so page rasterization (pdf_redact, OCR, pdf_render, …) works without
// fontconfig or system display fonts.
//
// Private poppler headers (GlobalParams.h, Error.h) require C++20 on current
// poppler (std::span, string::starts_with) and must NOT be included from
// the DuckDB-facing sources (DuckDB Linux CI drives -std=c++11 for those — same
// ODR story as qpdf_ops.cpp). Implementations live in base14_font_data.cpp
// (generated) and poppler_private_ops.cpp, both forced to C++20 in CMakeLists.

//===----------------------------------------------------------------------===//
#pragma once
#include <string>

namespace duckdb {

// Idempotent. Safe to call under PopplerMutex. No-ops until poppler has created
// globalParams (first document open). Retries until registration succeeds.
void EnsurePdfBase14Fonts();

// The bundled font (binary PFB) that stands in for a base-14 font, such as "Helvetica"; empty for other names.
std::string Base14FontProgram(const std::string &base14_name);

// Called after a successful open under PopplerMutex.
void PreparePopplerForRendering();

// Called once when the extension loads. Poppler's messages then set the
// missing-display-font flag, and reach stderr only with PDF_POPPLER_LOG=1.
void HandlePopplerMessages();

// Reset / read the missing-display-font flag that Poppler's messages set.
void ResetPopplerMissingDisplayFont();
bool PopplerMissingDisplayFont();
bool PopplerLegacyDocumentFeatures(const std::string &bytes, const std::string &password, bool &javascript,
                                   int &form_type);

} // namespace duckdb
