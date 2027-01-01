// Layout engine: words into columns, lines and reading order.
#pragma once

#include "pdf_common.hpp"
#include "pdf_input.hpp"

namespace duckdb {
namespace pdf {

//===--------------------------------------------------------------------===//
// Page layout over positioned words
//
// Reading order is a geometric fact, not a rendering hint. Words arrive from
// page::text_list() (or OCR) with bounding boxes, and everything a reader needs
// — which column a word sits in, which line, and what order the lines go in —
// follows from those boxes. This is the single implementation: every grain of
// read_pdf, read_pdf_words and Markdown group words through it, so they cannot
// disagree about what a line is.
//
// Poppler's own text modes stay reachable through `layout` because they answer
// different questions: 'physical' pads with spaces to imitate the printed page,
// 'raw' reports content-stream order. Neither of them knows what a column is.
//===--------------------------------------------------------------------===//
struct LayoutWord {
	double x0 = 0.0;
	double y0 = 0.0;
	double x1 = 0.0;
	double y1 = 0.0;
	double font_size = 0.0; // 0 when unknown (OCR); only used to spot display type
	// poppler text_box::rotation(): quarter turns, 0 for upright text. OCR words are 0.
	int rotation = 0;
	int drawn_at = -1; // where in the page's content the word starts; -1 when unknown (OCR)
	// Whether the page draws a space character right before or after the word.
	bool space_drawn_before = false;
	bool space_drawn_after = false;
	// As in pdf_page::Word.
	bool right_to_left = false;
	int turned_run = -1;
	// The box of a whole table instead of a word. It has no part in finding the columns,
	// and is a line of its own whatever stands beside it.
	bool is_table = false;
	string text;
};

// Where a word sits along the direction its line is read, so that sorting a line's
// words by this key reads them in order. Upright text runs left to right; a quarter
// turn runs top to bottom (1) or bottom to top (3), and upside-down text right to left.
// Sorting a turned line by x0 instead, which every caller used to do, gives an
// arbitrary order: all its words share one x.
double LayoutReadingKey(int rotation, double x0, double y0, double x1, double y1);

double LayoutReadingKey(const LayoutWord &w);

// Whether a space belongs between two neighbouring words of a line.
bool LayoutSpaceBetween(const LayoutWord &word, const LayoutWord &next);

// A word joins a line when it overlaps that line vertically by at least this
// fraction of the shorter of the two heights.
static constexpr double LAYOUT_LINE_OVERLAP_MIN_RATIO = 0.5;

// Poppler reports a ligature run, or a superscript such as "26" + "th", as separate
// boxes and the extension would join them with a space. Merge them back into one word.
std::vector<pdf_page::Word> MergeSpacelessBoxes(std::vector<pdf_page::Word> boxes);

// A word of letters, as prose is made of, rather than a number, code or symbol.
bool LayoutIsAlphabeticWord(const string &text);

// The rotation every word on the page shares, or 0 when the page is upright or
// mixes rotations (its turned words are margin stamps and axis labels, not the body).
int LayoutPageRotation(const std::vector<LayoutWord> &words);

// Map a fully turned page's words into reading coordinates: the frame the text
// reads in, where the band axis runs across the columns and the line axis down
// the lines. The copies are upright in that frame by construction, so their
// rotation is cleared; the order is unchanged, so band and line ids index the
// original words.
std::vector<LayoutWord> LayoutToReadingCoords(const std::vector<LayoutWord> &words, int rotation);

// Split a page into reading columns. Returns a 0-based band id per input word,
// parallel to `words`; an all-zero result means one column.
//
// A fully turned page — every word the same nonzero rotation — reads in a
// rotated frame: its columns separate along the display axis the upright code
// never looks at (a /Rotate 90 two-column page's columns are 157pt apart in y,
// not x), so the body-word filter below would find nothing and the page would
// read row-major, and upside-down even fuse the two columns into one line
// (rotation 2 groups by y-overlap). Map such a page into reading coordinates
// first — the band axis runs across the columns in reading order, the line
// axis down the lines in reading order — and run the same analysis there. The
// copies are upright in that frame by construction, so their rotation is
// cleared; the band ids index the original words, so they map straight back.
// Gutters are not passed through in reading coordinates: the callers' spanning
// test only looks at upright fragments, and a fully turned page has none.
//
// The band floor is 12% of the page width, so it must be measured in the
// frame the analysis runs in: the reading width for a fully turned page —
// the display height on a quarter turn, the display width upside down —
// not the display width the callers pass for upright pages. A ledger page
// (1224pt media width) split at /Rotate 90/270 but not at 0/180, and a
// small-type letter page did the opposite, because the floor was computed
// against 792pt in one case and 612/1224pt in the other.
std::vector<int32_t> LayoutColumnBands(const std::vector<LayoutWord> &words, double page_width, double page_height,
                                       std::vector<std::pair<double, double>> *accepted_gutters = nullptr);

// 1-based line ids in reading order: columns left to right, lines top to bottom
// within a column. Parallel to `words`. `spanning_lines`, when given, receives one
// flag per line id (index id - 1): whether that line crosses a column gutter.
std::vector<int32_t> LayoutLineIds(std::vector<LayoutWord> words, std::vector<int32_t> &bands,
                                   const std::vector<std::pair<double, double>> &gutters = {},
                                   std::vector<bool> *spanning_lines = nullptr);

// How many words a box of text counts for. Chinese, Japanese and Thai put no space between
// words, so a whole line can be one box; a word there is about two letters long.
size_t LayoutWordsIn(const string &text);

// Puts a line sorted from left to right into the order it is read, if it has text that runs to
// the left; false for all other lines.
bool LayoutTurnLine(const std::vector<LayoutWord> &words, std::vector<size_t> &line);

// Whether two lines of one paragraph are joined with a space, which these scripts are not.
bool LayoutLinesNeedSpace(const string &line_end, const string &next);

// Byte length of a hyphen at the end of a line that goes on in the next one, or 0.
size_t TrailingLineHyphenBytes(const string &line);

// The page as text, one line per geometric line, columns in reading order.
// A line ending in a hyphen is joined to the next line of the same column with
// the hyphen dropped, as poppler does within a text flow; the last line of a
// column or of the page keeps its hyphen, as there. read_pdf_words is untouched.
// A line of a page: its words in reading order, and its column, -1 for a line across all.
struct LayoutLine {
	std::vector<size_t> words;
	int32_t band = 0;
};

// The lines of a page in reading order. A formula whose parts stand above one another
// is one line, in the order the page draws it.
std::vector<LayoutLine> LayoutLines(const std::vector<LayoutWord> &words, double page_width, double page_height);

// Whether the lines that an engine read on a scan are the cells of rows, side by side and level,
// and not columns of text. `line_of` has the line of each word.
bool LayoutScanHasRows(const std::vector<LayoutWord> &words, const std::vector<int> &line_of);

string LayoutPageText(const std::vector<LayoutWord> &words, double page_width, double page_height);

// poppler text_list() -> the layout engine's word grain. Boxes that carry no
// glyphs are dropped so they cannot anchor a phantom line.
LayoutWord LayoutWordFromBox(const pdf_page::Word &box);
// The same for a word OCR read, which has no font. It stands where it does on the
// straightened page.
LayoutWord LayoutWordFromOcr(const pdf_ocr::Word &read);
std::vector<LayoutWord> LayoutWordsFromBoxes(const std::vector<pdf_page::Word> &boxes);

string LayoutAwarePageText(const PdfPage &page, bool auto_layout, poppler::page::text_layout_enum layout,
                           double page_width, double page_height);

} // namespace pdf
} // namespace duckdb
