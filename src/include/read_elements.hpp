// read_pdf(grain := 'element')
#pragma once

#include "pdf_common.hpp"
#include "pdf_options.hpp"

namespace duckdb {
namespace pdf {

struct PdfElementRow {
	int page_number = 0; // 1-based
	int element_idx = 0; // 1-based within page, reading order
	string element_type; // heading | paragraph | list_item | other
	string text;
	double font_size = 0.0;
	bool has_font = false;
	string font_name;
	bool has_font_name = false;
	double x0 = 0.0, y0 = 0.0, x1 = 0.0, y1 = 0.0;
};

// Rule 5: does this line text open with a bullet glyph or numeric marker?
bool ElemIsListMarkerLine(const string &line_text);

// pdf_to_markdown: turn a detected list line into a GitHub-flavoured item.
// Unicode bullets become "- "; numbered markers keep their digits, ZWSP gone.
string ElemMarkdownListLine(const string &plain);

// Load one file and materialize its full element list. Two passes over the
// collected words: pass 1 builds per-page lines and the document font
// histogram (rule 3 needs the whole document), pass 2 segments + classifies.
// The poppler critical section covers this call only — the scan loop below
// emits from the materialized vector without touching poppler.
void ElementsProcessFile(ClientContext &context, const string &path, const PdfOptions &opt,
                         std::vector<PdfElementRow> &rows);

} // namespace pdf
} // namespace duckdb
