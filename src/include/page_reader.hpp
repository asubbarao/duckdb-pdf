// The words of a page, read through Poppler's private API in one pass.
//
// poppler-cpp's page::text_list() gives the same words, but to name their fonts it
// scans the page a second time, and Poppler decompresses every embedded font again
// on every page. This reader takes the font from the word itself and keeps each
// decompressed font for the life of the document.
//
// Standard types only: Poppler's private headers need C++20 and stay in
// page_reader.cpp.
#pragma once

#include <memory>
#include <string>
#include <vector>

namespace duckdb {
namespace pdf_page {

// How a font looks, from its descriptor and its name, since many files fill in only one.
struct FontStyle {
	bool bold = false;
	bool italic = false; // not set for the letters of formulas, which are always slanted
	bool monospaced = false;
};

// Coordinates are points from the top left of the displayed page.
struct Word {
	double x0 = 0.0;
	double y0 = 0.0;
	double x1 = 0.0;
	double y1 = 0.0;
	std::string text;
	std::string font_name;
	bool has_font = false; // true for the words of the page itself, false for what OCR read
	double font_size = 0.0;
	double baseline = 0.0; // y of the baseline; its x for quarter-turned text
	int rotation = 0;      // quarter turns clockwise, 0 for upright text
	FontStyle style;
	bool has_space_after = true; // Poppler's guess from the distance to the next word
	int drawn_at = -1;           // where in the page's content the word starts
	// Whether the page draws a space character right before or after the word.
	bool space_drawn_before = false;
	bool space_drawn_after = false;
	// Set by ToLogicalOrder: whether the line around the word is read from right to left,
	// and the run of words read the other way, such as a Latin name, that it belongs to.
	bool right_to_left = false;
	int turned_run = -1;
};

// Some fonts, Cambria for the sake of its formulas, claim to be several times as high as their
// size. This gives a word of such a font the height of its type.
void LimitHeight(Word &word);

// A straight horizontal or vertical line the page paints: a stroke, a rectangle too thin
// to be anything else, or the edge of a filled rectangle. Same coordinates as Word.
struct Rule {
	double x0 = 0.0;
	double y0 = 0.0;
	double x1 = 0.0;
	double y1 = 0.0;
	bool is_fill_edge = false; // the edge of a filled rectangle, not a line of its own
	bool Horizontal() const {
		return x1 - x0 >= y1 - y0;
	}
};

// A small disc or square the page paints, about as wide as high. Browsers and drawing
// programs draw the bullets of a list this way, not as letters.
struct Dot {
	double x0 = 0.0;
	double y0 = 0.0;
	double x1 = 0.0;
	double y1 = 0.0;
};

// Opens the document at the first call. One thread at a time may use a
// reader. It borrows `bytes`, which must outlive it, and needs a poppler::document to
// be open: that is what sets up Poppler's globals.
class PageReader {
public:
	PageReader(const std::string &bytes, const std::string &password);
	~PageReader();
	PageReader(const PageReader &) = delete;
	PageReader &operator=(const PageReader &) = delete;

	std::vector<Word> Words(int page_index);
	// The page's rules come from the same pass as its words, so ask for the words first.
	const std::vector<Rule> &Rules(int page_index);
	const std::vector<Dot> &Dots(int page_index);
	// How many filled shapes of the size of a letter the page paints. Some programs draw headings so, not as text.
	size_t LetterShapes(int page_index);
	// Whether the page shows anything besides text that can be read from it, such as a scan.
	bool ShowsMoreThanText(int page_index);
	// The dots per inch of a page that is only pictures, or 0.
	double ScanDotsPerInch(int page_index);
	// Whether the document names its pages (a /PageLabels entry in its catalog).
	bool HasPageLabels();

private:
	struct State;
	State &Open();
	const std::string &bytes;
	std::string password;
	std::unique_ptr<State> state;
};

} // namespace pdf_page
} // namespace duckdb
