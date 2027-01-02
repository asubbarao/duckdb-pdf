// Text in Helvetica in a qpdf document, and drawing on top of its pages. Only for files compiled as C++17 without
// duckdb headers; see qpdf_ops.hpp.
#pragma once

#include "text_font.hpp"

#include <qpdf/QPDF.hh>
#include <qpdf/QPDFObjectHandle.hh>
#include <qpdf/QPDFPageObjectHelper.hh>

#include <map>
#include <string>
#include <vector>

namespace pdf_qpdf {

// PrintableText() of text_font.hpp, throwing std::runtime_error.
std::string Printable(const std::string &text, const char *field);

// The fonts of one document, shared by all its pages.
class DocumentFonts {
public:
	explicit DocumentFonts(QPDF &doc);

	// Operators for a BT ... ET block that show `text` at x, y. The fonts they name are added to `fonts`, a /Font
	// resource dictionary.
	std::string Show(double x, double y, const std::string &text, double size, bool bold, QPDFObjectHandle fonts);
	// The same without a position: the text goes on where the last one ended.
	std::string Show(const std::string &text, double size, bool bold, QPDFObjectHandle fonts);

	// Writes the embedded fonts with the letters used so far. Call it once, after the last text.
	void Finish();

private:
	struct Embedded {
		bool bold;
		QPDFObjectHandle dict;
		std::vector<uint32_t> letters = std::vector<uint32_t>(256, 0); // by code
		int next_code = FIRST_FREE_CODE;
	};
	struct Run {
		QPDFObjectHandle font;
		const char *name;
		std::string codes;
	};
	// ASCII letters have their own codes in every font, and the others get those above.
	static constexpr int FIRST_FREE_CODE = 128;

	std::vector<Run> Encode(const std::string &text, bool bold);
	Embedded &NewFont(bool bold);
	void Write(Embedded &font);

	QPDF &doc;
	bool embed_all = false; // a PDF/A file has no fonts that are not embedded
	QPDFObjectHandle standard[2];
	std::vector<Embedded> embedded;
	std::map<std::pair<bool, uint32_t>, std::pair<size_t, char>> places; // of other letters: font and code
};

// The page's own copy of one kind of its resources, such as "/Font", to which entries can be added without changing
// other pages.
QPDFObjectHandle OwnResources(QPDFPageObjectHelper &page, const std::string &kind);

// Adds `object` under a name like `name` that is free, or finds the name it already has.
std::string AddResource(QPDFObjectHandle resources, const std::string &name, QPDFObjectHandle object);

// A new form XObject of this size that draws `content`, with an empty list of resources.
QPDFObjectHandle NewForm(QPDF &doc, const std::string &content, double width, double height);

// Makes the page leave the graphics state as it found it: closes what its content leaves open, and drops operators
// that close more than was opened. Viewers ignore those, but they would undo whatever is put around the content.
void BalanceContent(QPDF &doc, QPDFPageObjectHelper &page);

// Draws on top of the page, in its default coordinates.
void DrawOnTop(QPDF &doc, QPDFPageObjectHelper &page, const std::string &drawing);

} // namespace pdf_qpdf
