// What a page draws and where, glyph by glyph in the order of its content streams.
//
// Redaction needs this to take single glyphs out of a content stream. Standard types
// only: Poppler's private headers need C++20 and stay in page_drawing.cpp.
#pragma once

#include <string>
#include <vector>

class PDFDoc;

namespace duckdb {
namespace pdf_page {

// An upright box in the page's own coordinates: points from the bottom left, before the
// page is rotated or cropped.
struct Area {
	double x0 = 0.0;
	double y0 = 0.0;
	double x1 = 0.0;
	double y1 = 0.0;
};

struct DrawnGlyph {
	Area area;
	int bytes = 0; // how much of the string stands for this glyph
	// The number that moves the pen as far as the glyph does when it stands in a TJ array.
	double advance = 0.0;
	bool has_character = false; // whether the font says which character it is
};

// The operand of one text-showing operator, or one string of a TJ array.
struct DrawnString {
	std::string bytes;
	std::vector<DrawnGlyph> glyphs;
	// Whether every byte belongs to a glyph that was drawn, along a horizontal line.
	bool is_complete = false;
};

// Anything painted that is not text.
struct DrawnShape {
	Area area;
	bool is_simple = false;     // one line or box, which can hold no writing
	double dots_per_inch = 0.0; // of a picture
};

struct PageDrawing {
	std::vector<DrawnString> strings;
	std::vector<DrawnShape> shapes;
	bool has_visible_text = false;
};

// Reads the given pages (from 0), without their annotations. It borrows `pdf_bytes` for
// the call, and needs a poppler::document to be open: that sets up Poppler's globals.
std::vector<PageDrawing> ReadPageDrawings(const std::string &pdf_bytes, const std::string &password,
                                          const std::vector<int> &pages);

// Whether the page shows anything besides text that can be read from it: a picture, a
// drawing, or letters whose font does not name them. Annotations count.
bool ShowsMoreThanText(PDFDoc &doc, int page);

// The dots per inch of the pictures of a scan: a page of pictures and nothing else that can
// be seen, apart from lines and boxes. 0 for other pages.
double ScanDotsPerInch(PDFDoc &doc, int page);

} // namespace pdf_page
} // namespace duckdb
