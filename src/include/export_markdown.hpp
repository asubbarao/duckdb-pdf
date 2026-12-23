// pdf_text(format: 'markdown')
#pragma once

#include "pdf_options.hpp"

namespace duckdb {
namespace pdf {

// GitHub-flavoured Markdown from the element grain: headings by text size, paragraphs,
// lists, tables, code, bold and italic. Reads `password`, the page range and the OCR
// settings of `opt`. `name` stands for the document in errors.
string DocToMarkdown(ClientContext &context, const string &bytes, const string &name, const PdfOptions &opt);

} // namespace pdf
} // namespace duckdb
