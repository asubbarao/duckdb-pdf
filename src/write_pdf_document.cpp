// A new document as write_pdf and COPY (FORMAT pdf) lay it out: page size, metadata, header and footer.
#include "write_pdf_document.hpp"

namespace duckdb {
namespace pdf {

string PrintableOrThrow(const string &text, const char *field) {
	string out;
	auto error = pdf_text::PrintableText(text, field, out);
	if (!error.empty()) {
		throw InvalidInputException("write_pdf: " + error);
	}
	return out;
}

string PrintableCell(const string &text, const string &column, idx_t row) {
	string out;
	auto error = pdf_text::PrintableText(text, "", out);
	if (!error.empty()) {
		throw InvalidInputException("write_pdf: column \"%s\" row %llu%s", column, row, error);
	}
	return out;
}

// COPY validates the name; write_pdf always uses the default, letter.
static double PaperWidth(const string &name) {
	return name == "a4" ? 595.276 : 612.0;
}

static double PaperHeight(const string &name) {
	return name == "a4" ? 841.89 : name == "legal" ? 1008.0 : 792.0;
}

// Headers and footers are one line.
static string OneLine(string text) {
	std::replace(text.begin(), text.end(), '\n', ' ');
	return text;
}

WrittenDocument::WrittenDocument(const PdfWriteOptions &opts_p)
    : opts(opts_p), page_width(opts.landscape ? PaperHeight(opts.page_size) : PaperWidth(opts.page_size)),
      page_height(opts.landscape ? PaperWidth(opts.page_size) : PaperHeight(opts.page_size)),
      writer(page_width, page_height), header(OneLine(PrintableOrThrow(opts.header, "header"))),
      footer(OneLine(PrintableOrThrow(opts.footer, "footer"))) {
	SetInfo("/Title", opts.title, "title");
	SetInfo("/Author", opts.author, "author");
}

void WrittenDocument::SetInfo(const char *key, const string &value, const char *field) {
	if (value.empty()) {
		return;
	}
	const auto nul = value.find('\0');
	if (nul != string::npos) {
		// Allowed in a PDF string, but most readers take it as the end.
		const auto before = std::count_if(value.begin(), value.begin() + static_cast<std::ptrdiff_t>(nul),
		                                  [](char c) { return (static_cast<uint8_t>(c) & 0xC0) != 0x80; });
		throw InvalidInputException("write_pdf: %s character %llu is NUL (U+0000), which cannot be stored in a PDF "
		                            "text string.",
		                            field, static_cast<idx_t>(before) + 1);
	}
	writer.SetInfo(key, value);
}

// One centered line inside the margin band, slightly smaller than the body text.
void WrittenDocument::DrawCentered(const string &text, double y, const char *field) {
	const double size = MaxValue(6.0, opts.font_size - 2.0);
	const double width = pdf_text::TextFont::Regular().Of(text) * size;
	if (width > page_width) {
		// The band has no room to wrap into, and text beyond the edge of the page is lost.
		throw InvalidInputException(
		    "write_pdf: %s text is wider than the page (%.0f points wide, page is %.0f); shorten it.", field, width,
		    page_width);
	}
	writer.Text((page_width - width) / 2.0, y, text, size);
}

void WrittenDocument::FinishPage() {
	if (page_number == 0 || footer.empty()) {
		return;
	}
	DrawCentered(StringUtil::Replace(footer, "{page}", std::to_string(page_number)), opts.margin / 2.0, "footer");
}

void WrittenDocument::NewPage() {
	FinishPage();
	writer.StartPage();
	page_number++;
	if (!header.empty()) {
		DrawCentered(header, page_height - (opts.margin / 2.0), "header");
	}
}

void WrittenDocument::Save(const string &output_path) {
	FinishPage();
	try {
		writer.Save(output_path);
	} catch (const std::exception &e) {
		throw IOException("write_pdf: could not write '%s': %s", output_path, string(e.what()));
	}
}

} // namespace pdf
} // namespace duckdb
