// pdf_text as plain text, XML and HTML.
#pragma once

#include "pdf_common.hpp"
#include "pdf_input.hpp"

namespace duckdb {
namespace pdf {

//===--------------------------------------------------------------------===//
// pdf_to_text(path[, layout]) — whole-document text as a single VARCHAR.
// Library-backed (poppler-cpp); no external process. layout is one of
// 'auto' (pdf_text default) | 'reading' | 'physical' | 'raw'.
//===--------------------------------------------------------------------===//
string DocToText(const PdfDocument &doc, const string &layout_str);

// Format a coordinate compactly (avoids locale issues / trailing noise).
string FmtCoord(double v);

//===--------------------------------------------------------------------===//
// pdf_to_xml(path) — pdftoxml-style: <pdf2xml><page ..><word ..>..</word>..
//===--------------------------------------------------------------------===//
string DocToXml(const PdfDocument &doc);

//===--------------------------------------------------------------------===//
// pdf_to_html(path) — one absolutely-positioned <div class="page"> per page,
// each word an absolutely-positioned <span> at its bbox (PDF points -> px).
//===--------------------------------------------------------------------===//
string DocToHtml(const PdfDocument &doc);

} // namespace pdf
} // namespace duckdb
