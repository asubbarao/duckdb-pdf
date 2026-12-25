// A new document as write_pdf and COPY (FORMAT pdf) lay it out: page size, metadata, header and footer.
#pragma once

#include "pdf_common.hpp"
#include "pdf_page_writer.hpp"
#include "text_font.hpp"
#include "write_pdf.hpp"

namespace duckdb {
namespace pdf {

class WrittenDocument {
public:
	explicit WrittenDocument(const PdfWriteOptions &opts);

	// Finishes the current page and starts the next one, header drawn.
	void NewPage();
	// Finishes the last page and writes the file.
	void Save(const string &output_path);

	// Draws on the current page.
	pdf_qpdf::PageWriter &Page() {
		return writer;
	}
	double Left() const {
		return opts.margin;
	}
	double Top() const {
		return page_height - opts.margin;
	}
	double Bottom() const {
		return opts.margin;
	}
	double TextWidth() const {
		return page_width - 2.0 * opts.margin;
	}

private:
	void SetInfo(const char *key, const string &value, const char *field);
	void DrawCentered(const string &text, double y, const char *field);
	void FinishPage();

	PdfWriteOptions opts;
	double page_width;
	double page_height;
	pdf_qpdf::PageWriter writer;
	idx_t page_number = 0;
	string header;
	string footer;
};

// The text as the built-in font prints it; an InvalidInputException when it cannot.
string PrintableOrThrow(const string &text, const char *field);
// The same for a value of a query; the error names its column and row (from 1).
string PrintableCell(const string &text, const string &column, idx_t row);

} // namespace pdf
} // namespace duckdb
