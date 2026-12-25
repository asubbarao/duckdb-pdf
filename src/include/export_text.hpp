// pdf_text as plain text, XML and HTML.
#pragma once

#include "pdf_common.hpp"
#include "pdf_input.hpp"
#include "pdf_options.hpp"

namespace duckdb {
namespace pdf {

//===--------------------------------------------------------------------===//
// pdf_text — the text of a document as a single VARCHAR. These read the layout and the page
// range from the options.
// Library-backed (poppler-cpp); no external process. layout is one of
// 'auto' (pdf_text default) | 'reading' | 'physical' | 'raw'.
//===--------------------------------------------------------------------===//
string DocToText(const PdfDocument &doc, const PdfOptions &opt);

// Format a coordinate compactly (avoids locale issues / trailing noise).
string FmtCoord(double v);

//===--------------------------------------------------------------------===//
// pdf_text(format: 'xml') — pdftoxml-style: <pdf2xml><page ..><word ..>..</word>..
//===--------------------------------------------------------------------===//
string DocToXml(const PdfDocument &doc, const PdfOptions &opt);

//===--------------------------------------------------------------------===//
// pdf_text(format: 'html') — one absolutely-positioned <div class="page"> per page,
// each word an absolutely-positioned <span> at its bbox (PDF points -> px).
//===--------------------------------------------------------------------===//
string DocToHtml(const PdfDocument &doc, const PdfOptions &opt);

} // namespace pdf
} // namespace duckdb
