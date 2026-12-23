// write_pdf: text to PDF with libharu.
#pragma once

#include "pdf_common.hpp"

namespace duckdb {
namespace pdf {

struct PdfWriteOptions {
	string title;
	string author;
	string header;
	string footer;
	double font_size = 10.0;
	string page_size = "letter";
	double margin = 54.0;
	bool landscape = false;
};

// Core text->PDF renderer using libharu.
// Extracted so both write_pdf scalar AND the COPY (FORMAT pdf) CopyFunction
// finalize can use exactly the same logic with no behavior divergence.
// Defaults (letter/10pt/54pt/no meta/hf) exactly reproduce prior behavior for BWC.
void RenderTextToPdf(const string &content, const string &output_path, const PdfWriteOptions &opts = PdfWriteOptions());

} // namespace pdf
} // namespace duckdb
