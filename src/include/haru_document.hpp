// A libharu document shared by the writers: page size, metadata, header and footer.
#pragma once

#include "pdf_common.hpp"
#include "text_wrap.hpp"
#include "write_pdf.hpp"
#include <hpdf.h>

namespace duckdb {
namespace pdf {

using pdf_text::ExpandTabs;
using pdf_text::FontWidths;
using pdf_text::WrapLine;

// libharu error context for the C callback.
struct HpdfError {
	HPDF_STATUS error_no = 0;
	HPDF_STATUS detail_no = 0;
};

class HaruDocument {
public:
	explicit HaruDocument(const PdfWriteOptions &opts);
	~HaruDocument();
	HaruDocument(const HaruDocument &) = delete;
	HaruDocument &operator=(const HaruDocument &) = delete;

	HPDF_Font Font(const char *name);
	static FontWidths Widths(HPDF_Font font);
	// Finishes the current page and starts the next one, header drawn.
	HPDF_Page NewPage();
	// Finishes the last page and writes the file.
	void Save(const string &output_path);
	// Compressed page contents; for long tables, which are mostly repeated operators.
	void Compress();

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
	void SetInfo(HPDF_InfoType type, const string &value, const char *field);
	void DrawCentered(const string &text, double y, const char *field);
	void FinishPage();

	PdfWriteOptions opts;
	HpdfError error;
	HPDF_Doc pdf = nullptr;
	HPDF_Page page = nullptr;
	HPDF_Font font = nullptr;
	HPDF_PageSizes page_size = HPDF_PAGE_SIZE_LETTER;
	double page_width = 612.0;
	double page_height = 792.0;
	int page_number = 0;
	string header;
	string footer;
};

// Throws an IOException naming the libharu call when it failed.
void CheckHaru(HPDF_STATUS status, const char *call);

string Utf8ToWinAnsi(const string &s, const char *field);

} // namespace pdf
} // namespace duckdb
