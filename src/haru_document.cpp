// A libharu document shared by the writers: page size, metadata, header and footer.
#include "haru_document.hpp"
#include "winansi.hpp"

namespace duckdb {
namespace pdf {

static void HpdfErrorHandler(HPDF_STATUS error_no, HPDF_STATUS detail_no, void *user_data) {
	if (user_data) {
		auto *e = static_cast<HpdfError *>(user_data);
		e->error_no = error_no;
		e->detail_no = detail_no;
	}
}

void CheckHaru(HPDF_STATUS status, const char *call) {
	if (status != HPDF_OK) {
		throw IOException("write_pdf: %s failed (status %u).", call, status);
	}
}

string Utf8ToWinAnsi(const string &s, const char *field) {
	string out;
	auto error = pdf_winansi::Utf8ToWinAnsi(s, field, out);
	if (!error.empty()) {
		throw InvalidInputException("write_pdf: " + error);
	}
	return out;
}

HaruDocument::HaruDocument(const PdfWriteOptions &opts_p) : opts(opts_p) {
	pdf = HPDF_New(HpdfErrorHandler, &error);
	if (!pdf) {
		throw IOException("write_pdf: HPDF_New failed to create document (libharu error %u:%u).", error.error_no,
		                  error.detail_no);
	}
	try {
		// Title and author are PDF text strings, which hold any Unicode as UTF-16BE. libharu writes them that way
		// through its UTF-8 encoder, but only within the BMP: it turns anything above U+FFFF into a space, so that
		// raises instead.
		if (!opts.title.empty() || !opts.author.empty()) {
			if (HPDF_UseUTFEncodings(pdf) != HPDF_OK || HPDF_SetCurrentEncoder(pdf, "UTF-8") != HPDF_OK) {
				throw IOException("write_pdf: libharu could not select its UTF-8 encoder (error %u:%u).",
				                  error.error_no, error.detail_no);
			}
		}
		SetInfo(HPDF_INFO_TITLE, opts.title, "title");
		SetInfo(HPDF_INFO_AUTHOR, opts.author, "author");

		// COPY validates the name; write_pdf always uses the default, letter.
		if (opts.page_size == "a4") {
			page_width = 595.276;
			page_height = 841.89;
			page_size = HPDF_PAGE_SIZE_A4;
		} else if (opts.page_size == "legal") {
			page_height = 1008.0;
			page_size = HPDF_PAGE_SIZE_LEGAL;
		}
		if (opts.landscape) {
			std::swap(page_width, page_height);
		}
		font = Font("Helvetica");
		header = Utf8ToWinAnsi(opts.header, "header");
		footer = Utf8ToWinAnsi(opts.footer, "footer");
	} catch (...) {
		HPDF_Free(pdf);
		throw;
	}
}

HaruDocument::~HaruDocument() {
	HPDF_Free(pdf);
}

void HaruDocument::SetInfo(HPDF_InfoType type, const string &value, const char *field) {
	if (value.empty()) {
		return;
	}
	for (idx_t pos = 0, char_index = 1; pos < value.size(); char_index++) {
		utf8proc_int32_t cp;
		const auto *bytes = reinterpret_cast<const utf8proc_uint8_t *>(value.data() + pos);
		const auto len = utf8proc_iterate(bytes, static_cast<utf8proc_ssize_t>(value.size() - pos), &cp);
		if (len <= 0) {
			throw InvalidInputException("write_pdf: %s is not valid UTF-8 at byte %llu.", field, pos);
		}
		if (cp > 0xFFFF) {
			throw InvalidInputException("write_pdf: %s character %llu, '%s' (U+%04X), is outside the Basic "
			                            "Multilingual Plane, which the PDF writer cannot store.",
			                            field, char_index, value.substr(pos, len), static_cast<uint32_t>(cp));
		}
		if (cp == 0) {
			// HPDF_SetInfoAttr takes a C string, so a NUL silently truncates the
			// title/author at that point on write.
			throw InvalidInputException("write_pdf: %s character %llu is NUL (U+0000), which cannot be "
			                            "stored in a PDF text string.",
			                            field, char_index);
		}
		pos += len;
	}
	if (HPDF_SetInfoAttr(pdf, type, value.c_str()) != HPDF_OK) {
		throw IOException("write_pdf: could not set the %s (libharu error %u:%u).", field, error.error_no,
		                  error.detail_no);
	}
}

FontWidths HaruDocument::Widths(HPDF_Font font) {
	FontWidths result;
	for (int c = 0; c < 256; c++) {
		const auto byte = static_cast<HPDF_BYTE>(c);
		result.advance[c] = HPDF_Font_TextWidth(font, &byte, 1).width / 1000.0;
	}
	return result;
}

HPDF_Font HaruDocument::Font(const char *name) {
	auto result = HPDF_GetFont(pdf, name, "WinAnsiEncoding");
	if (!result) {
		throw IOException("write_pdf: HPDF_GetFont('%s', 'WinAnsiEncoding') failed.", name);
	}
	return result;
}

void HaruDocument::Compress() {
	CheckHaru(HPDF_SetCompressionMode(pdf, HPDF_COMP_TEXT), "HPDF_SetCompressionMode");
}

// One centered line inside the margin band, slightly smaller than the body text.
void HaruDocument::DrawCentered(const string &text, double y, const char *field) {
	HPDF_Page_SetFontAndSize(page, font, std::max(6.0, opts.font_size - 2.0));
	double tw = HPDF_Page_TextWidth(page, text.c_str());
	if (tw > page_width) {
		// The band holds one centered line: over-wide text starts off the left edge and poppler clips the
		// overflow on read-back, silently losing it. The band has no room to wrap into, so reject it like any
		// other unprintable input.
		throw InvalidInputException(
		    "write_pdf: %s text is wider than the page (%.0f points wide, page is %.0f); shorten it.", field, tw,
		    page_width);
	}
	CheckHaru(HPDF_Page_BeginText(page), "HPDF_Page_BeginText");
	CheckHaru(HPDF_Page_TextOut(page, (page_width - tw) / 2.0, y, text.c_str()), "HPDF_Page_TextOut");
	CheckHaru(HPDF_Page_EndText(page), "HPDF_Page_EndText");
}

void HaruDocument::FinishPage() {
	if (!page || footer.empty()) {
		return;
	}
	string text = footer;
	const auto number = std::to_string(page_number);
	size_t pos = 0;
	while ((pos = text.find("{page}", pos)) != string::npos) {
		text.replace(pos, 6, number);
		pos += 1;
	}
	DrawCentered(text, opts.margin / 2.0, "footer");
}

HPDF_Page HaruDocument::NewPage() {
	FinishPage();
	page = HPDF_AddPage(pdf);
	page_number++;
	CheckHaru(HPDF_Page_SetSize(page, page_size, opts.landscape ? HPDF_PAGE_LANDSCAPE : HPDF_PAGE_PORTRAIT),
	          "HPDF_Page_SetSize on new page");
	if (!header.empty()) {
		DrawCentered(header, page_height - (opts.margin / 2.0), "header");
	}
	HPDF_Page_SetFontAndSize(page, font, opts.font_size);
	return page;
}

void HaruDocument::Save(const string &output_path) {
	FinishPage();
	auto status = HPDF_SaveToFile(pdf, output_path.c_str());
	if (status != HPDF_OK) {
		throw IOException("write_pdf: HPDF_SaveToFile('%s') failed (status %u) — check that the path is writable and "
		                  "the parent directory exists.",
		                  output_path.c_str(), status);
	}
}

} // namespace pdf
} // namespace duckdb
