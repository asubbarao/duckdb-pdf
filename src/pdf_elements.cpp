// Page words -> lines -> blocks -> classified elements, for the element and chunk grains.
#include "pdf_elements.hpp"
#include "pdf_layout.hpp"
#include "pdf_page_ocr.hpp"

namespace duckdb {
namespace pdf {

//===--------------------------------------------------------------------===//
// read_pdf(grain := 'element') -> one row per layout element
//   (file, page_number, element_idx, element_type, text, font_size,
//    bbox_x0, bbox_y0, bbox_x1, bbox_y1, font_name)
//
// Deterministic geometry over the shared native/OCR word source
// (the page reader with font info, or tesseract boxes). Pipeline: words -> lines -> blocks
// -> classified elements. All thresholds live in the named constants
// below; the rules are the spec.
//
// SEGMENTATION CONTRACT
//  1. LINE CLUSTERING: delegated to the shared layout engine. Words are
//     grouped into reading columns, then into lines within a column by
//     vertical overlap of at least ELEM_LINE_OVERLAP_MIN_RATIO of the shorter
//     of the two heights; words within a line are ordered by x0 and joined
//     with spaces, and columns are emitted left to right. Multi-column pages
//     no longer merge words from different columns into one line.
//  2. BLOCK SEGMENTATION: lines in top-down order start a new block when
//     any of these fire:
//       a. GAP BREAK: vertical gap (line.y0 - prev.y1) exceeds
//          ELEM_BLOCK_GAP_RATIO x the median line height on the page, and
//          is clearly wider than the gap between lines of running text
//          (ELEM_UNSPACED_BLOCK_GAP_RATIO between lines of Chinese,
//          Japanese or Thai);
//       b. FONT BREAK: the line's dominant font size differs from the
//          previous line's by more than ELEM_FONT_CHANGE_RATIO
//          (relative to the smaller of the two sizes, so a step down
//          counts the same as a step up);
//       c. LIST BREAK: the line begins with a list marker (see rule 4)
//          — every list item becomes its own block regardless of gaps.
//       d. SENTENCE BREAK: on a page whose lines are set wider apart
//          than the gap-break threshold (rule 2a), a gap alone cannot
//          tell a paragraph break from a line break, so a line that ends
//          a sentence ends its block — the next line starts a new one.
//          Gated on wide spacing, so single-spaced pages are untouched.
//  3. BODY SIZE: native pages use the document's modal font size weighted by
//     character count; OCR pages use their median line height as the baseline.
//
// CLASSIFICATION CONTRACT (first match wins, in this order)
//  4. heading    : EITHER (a) block's dominant font size >=
//                  ELEM_HEADING_SIZE_RATIO x body size AND total text
//                  shorter than ELEM_HEADING_MAX_CHARS characters,
//                  OR (b) ALL-CAPS rule: the block has fewer than
//                  ELEM_CAPS_HEADING_MAX_WORDS words, at least
//                  ELEM_CAPS_HEADING_MIN_ALPHA alphabetic (ASCII A-Za-z)
//                  characters, and at least ELEM_CAPS_HEADING_UPPER_RATIO
//                  of those alphabetic characters are uppercase — and, when
//                  font info is available, at least ELEM_CAPS_HEADING_MIN_SIZE_RATIO
//                  x the body size. This catches short shouty section headers
//                  ("PROFESSIONAL SUMMARY") set at body size while excluding
//                  smaller running furniture. Because heading is checked first,
//                  an all-caps block that also opens with a list marker
//                  classifies as heading, not list_item.
//  5. list_item  : block's first line starts with a bullet glyph
//                  (• – ▪ ● ○ ◦ ∙ ‣ ⁃ · ▸, or '-' / '*' followed by a
//                  space) or a numeric marker: 1-3 digits then '.' or ')'
//                  then a space / end of text. Invisible format chars
//                  (U+200B ZWSP and friends) around the marker are
//                  skipped — Google Docs / Word inject them after ● and
//                  after "1.".
//  6. paragraph  : any remaining block with at least
//                  ELEM_MIN_PARAGRAPH_WORDS words.
//  7. other      : everything else (page numbers, isolated fragments).
//
// font_size is the block's dominant size (modal by character count) and
// NULL when poppler reports no font info for any word in the block.
//===--------------------------------------------------------------------===//

// Rule 1: min vertical-overlap ratio for a word to join a line.
// Keep equal to LAYOUT_LINE_OVERLAP_MIN_RATIO (the shared layout engine).
static constexpr double ELEM_LINE_OVERLAP_MIN_RATIO = 0.5;

static_assert(LAYOUT_LINE_OVERLAP_MIN_RATIO == ELEM_LINE_OVERLAP_MIN_RATIO,
              "read_pdf_words.line and read_pdf_elements must share line clustering");

// Rule 2a: vertical gap > this fraction of median line height starts a new block.
static constexpr double ELEM_BLOCK_GAP_RATIO = 0.6;

// Chinese, Japanese and Thai have wider line spacing, up to twice the size of the type.
static constexpr double ELEM_UNSPACED_BLOCK_GAP_RATIO = 1.1;

// ...and is this fraction of it wider than the gap between the lines of the running text,
// which is wide by itself in a manuscript set with double line spacing.
static constexpr double ELEM_BLOCK_EXTRA_GAP_RATIO = 0.25;

// How many full lines tell what the gap of the running text is.
static constexpr size_t ELEM_RUNNING_TEXT_MIN_LINES = 5;

// Rule 2b: relative font-size change > this fraction starts a new block.
// Measured against the smaller of the two sizes: a 14 pt heading over 12 pt
// body is a 16.7% step either way, and must break in both directions.
static constexpr double ELEM_FONT_CHANGE_RATIO = 0.15;

// Rule 4: heading must be at least ELEM_HEADING_SIZE_RATIO times the body font size

// ...and shorter than this many characters (long large-print runs are not headings).
static constexpr size_t ELEM_HEADING_MAX_CHARS = 200;

// Rule 6: blocks with fewer words than this fall through to 'other'.
static constexpr size_t ELEM_MIN_PARAGRAPH_WORDS = 3;

// Rule 4b (ALL-CAPS heading): a block with fewer than this many words...
static constexpr size_t ELEM_CAPS_HEADING_MAX_WORDS = 6;

// ...at least this many ASCII alphabetic characters (filters "42", "IV")...
static constexpr size_t ELEM_CAPS_HEADING_MIN_ALPHA = 4;

// ...where at least this fraction of the alphabetic characters are uppercase.
static constexpr double ELEM_CAPS_HEADING_UPPER_RATIO = 0.8;

// A small tolerance keeps body-size caps headings while excluding smaller furniture.
static constexpr double ELEM_CAPS_HEADING_MIN_SIZE_RATIO = 0.95;

// Running-header demotion: a heading whose exact text repeats on this
// many distinct pages AND sits in the top/bottom band on every hit is
// a page chrome (even/odd running title), not a section heading.
// "Takeaway" repeating mid-page is not demoted — position is the gate.
static constexpr int ELEM_RUNNING_MIN_PAGES = 5;

static constexpr double ELEM_RUNNING_BAND_FRAC = 0.12;

static void ElemFontTally(ElemFontHistogram &hist, double font_size, size_t chars) {
	hist[(long long)std::llround(font_size * 100.0)] += chars;
}

struct ElemFontNameTally {
	size_t chars;
	size_t first_word;
};

using ElemFontNameHistogram = std::map<string, ElemFontNameTally>;

static void ElemFontTally(ElemFontNameHistogram &hist, const string &font_name, size_t chars, size_t word_index) {
	auto entry = hist.find(font_name);
	if (entry == hist.end()) {
		ElemFontNameTally tally;
		tally.chars = chars;
		tally.first_word = word_index;
		hist.emplace(font_name, tally);
	} else {
		entry->second.chars += chars;
	}
}

// Modal font size (rule 3): most characters wins; ties -> smaller size
// (std::map iterates keys ascending, so the first strict max is the smallest).
static double ElemModalFontSize(const ElemFontHistogram &hist) {
	double best_size = 0.0;
	size_t best_chars = 0;
	for (auto &entry : hist) {
		if (entry.second > best_chars) {
			best_chars = entry.second;
			best_size = entry.first / 100.0;
		}
	}
	return best_size;
}

// Modal font name: most characters wins; ties go to the first word in reading order.
static string ElemModalFontName(const ElemFontNameHistogram &hist) {
	string best_name;
	size_t best_chars = 0;
	size_t best_word = 0;
	bool found = false;
	for (auto &entry : hist) {
		if (!found || entry.second.chars > best_chars ||
		    (entry.second.chars == best_chars && entry.second.first_word < best_word)) {
			best_name = entry.first;
			best_chars = entry.second.chars;
			best_word = entry.second.first_word;
			found = true;
		}
	}
	return best_name;
}

// Rule 4b: short ALL-CAPS block at or near body size (see contract above).
// Only ASCII letters are counted — multi-byte UTF-8 letters neither help
// nor hurt the ratio (documented limitation: "RÉSUMÉ" counts 5 of its 6
// letters).
static bool ElemIsAllCapsHeading(const string &block_text, size_t word_count) {
	if (word_count >= ELEM_CAPS_HEADING_MAX_WORDS) {
		return false;
	}
	size_t alpha_chars = 0, upper_chars = 0;
	for (unsigned char c : block_text) {
		if (isalpha(c)) {
			alpha_chars++;
			if (isupper(c)) {
				upper_chars++;
			}
		}
	}
	return alpha_chars >= ELEM_CAPS_HEADING_MIN_ALPHA &&
	       (double)upper_chars >= ELEM_CAPS_HEADING_UPPER_RATIO * (double)alpha_chars;
}

// Google Docs / Word inject zero-width format chars after list markers
// (●<ZWSP>Item, 1.<ZWSP> Item). Skip them so the marker check sees the
// real next character. Not a space skip — space is significant after "-".
static size_t ElemSkipZw(const string &s, size_t i) {
	while (i < s.size()) {
		auto c0 = (unsigned char)s[i];
		if (i + 2 < s.size() && c0 == 0xE2) {
			auto c1 = (unsigned char)s[i + 1];
			auto c2 = (unsigned char)s[i + 2];
			// U+200B ZWSP / U+200C ZWNJ / U+200D ZWJ = E2 80 8B..8D
			if (c1 == 0x80 && c2 >= 0x8B && c2 <= 0x8D) {
				i += 3;
				continue;
			}
			// U+2060 WORD JOINER = E2 81 A0
			if (c1 == 0x81 && c2 == 0xA0) {
				i += 3;
				continue;
			}
		}
		// U+FEFF BOM / ZWNBSP = EF BB BF
		if (i + 2 < s.size() && c0 == 0xEF && (unsigned char)s[i + 1] == 0xBB && (unsigned char)s[i + 2] == 0xBF) {
			i += 3;
			continue;
		}
		break;
	}
	return i;
}

// Shared by read_pdf(grain := 'element') and pdf_text(format: 'markdown'). UTF-8 bullets Word /
// Google Docs actually emit (● U+25CF) plus the historical • – ▪ set.
static const char *kElemBulletGlyphs[] = {
    "\xE2\x80\xA2", // • U+2022
    "\xE2\x80\x93", // – U+2013
    "\xE2\x96\xAA", // ▪ U+25AA
    "\xE2\x97\x8F", // ● U+25CF  (Google Docs / Word default)
    "\xE2\x97\x8B", // ○ U+25CB
    "\xE2\x97\xA6", // ◦ U+25E6
    "\xE2\x88\x99", // ∙ U+2219
    "\xE2\x80\xA3", // ‣ U+2023
    "\xE2\x81\x83", // ⁃ U+2043
    "\xC2\xB7",     // · U+00B7
    "\xE2\x96\xB8", // ▸ U+25B8
    "\xE2\x96\xB6", // ▶ U+25B6
    "\xE2\x96\xBA", // ► U+25BA
    "\xE2\x96\xA0", // ■ U+25A0
    "\xE2\x96\xA1", // □ U+25A1
    "\xE2\x97\x86", // ◆ U+25C6
    "\xE2\x9D\x96", // ❖ U+2756
    "\xE2\x9C\x93", // ✓ U+2713
    "\xE2\x9C\x94", // ✔ U+2714
    "\xE2\x9E\xA2", // ➢ U+27A2
    "\xE2\x9E\xA4", // ➤ U+27A4
    "\xEF\x82\xB7", // U+F0B7, the bullet of Word's Symbol font
    "\xEF\x82\xA7", // U+F0A7, the square of its Wingdings font
    "\xEF\x83\x98", // U+F0D8, the arrowhead of the same
};

bool ElemIsListMarkerLine(const string &line_text) {
	size_t i = line_text.find_first_not_of(" \t");
	if (i == string::npos) {
		return false;
	}
	i = ElemSkipZw(line_text, i);
	if (i >= line_text.size()) {
		return false;
	}
	for (auto glyph : kElemBulletGlyphs) {
		if (line_text.compare(i, strlen(glyph), glyph) == 0) {
			return true;
		}
	}
	// ASCII '-' / '*' count only when followed by a space ("-5 degrees" and
	// "*emphasis*" are prose, "- item" is a bullet).
	if ((line_text[i] == '-' || line_text[i] == '*') && i + 1 < line_text.size() && line_text[i + 1] == ' ') {
		return true;
	}
	// Numeric marker: 1-3 digits, then '.' or ')', then ZWSP*, then
	// space or end of text. "1.\u200b Higher" is a Google Docs numbered list.
	size_t d = i;
	while (d < line_text.size() && isdigit((unsigned char)line_text[d]) && d - i < 3) {
		d++;
	}
	if (d > i && d < line_text.size() && (line_text[d] == '.' || line_text[d] == ')')) {
		size_t after = ElemSkipZw(line_text, d + 1);
		return after >= line_text.size() || line_text[after] == ' ';
	}
	return false;
}

string ElemMarkdownListLine(const string &plain) {
	size_t i = plain.find_first_not_of(" \t");
	if (i == string::npos) {
		return plain;
	}
	i = ElemSkipZw(plain, i);
	if (i >= plain.size()) {
		return plain;
	}
	for (auto glyph : kElemBulletGlyphs) {
		size_t glen = strlen(glyph);
		if (plain.compare(i, glen, glyph) == 0) {
			size_t j = ElemSkipZw(plain, i + glen);
			if (j < plain.size() && plain[j] == ' ') {
				j++;
			}
			return "- " + plain.substr(j);
		}
	}
	// Strip ZWSP between "1." / "1)" and the item text.
	size_t d = i;
	while (d < plain.size() && isdigit((unsigned char)plain[d]) && d - i < 3) {
		d++;
	}
	if (d > i && d < plain.size() && (plain[d] == '.' || plain[d] == ')')) {
		size_t after = ElemSkipZw(plain, d + 1);
		if (after != d + 1) {
			string out = plain.substr(0, d + 1);
			if (after < plain.size() && plain[after] == ' ') {
				out.push_back(' ');
				after++;
			} else if (after < plain.size()) {
				out.push_back(' ');
			}
			out += plain.substr(after);
			return out;
		}
	}
	return plain;
}

// After per-page classify: demote repeating header/footer chrome so
// the heading of a chunk is a section title, not "TIM MADDEN" / running title.
// Per-instance: a mid-page cover byline with the same text stays a heading.
// A hit is chrome when THIS instance sits in the band AND the same text
// sits in that band on >= ELEM_RUNNING_MIN_PAGES distinct pages.
static bool ElemInRunningBand(double y0, double page_h, bool &in_header, bool &in_footer) {
	in_header = false;
	in_footer = false;
	if (page_h <= 0.0) {
		return false;
	}
	in_header = y0 <= ELEM_RUNNING_BAND_FRAC * page_h;
	in_footer = y0 >= (1.0 - ELEM_RUNNING_BAND_FRAC) * page_h;
	return in_header || in_footer;
}

// The bands belong to the page as it is read, but a row's box is on the page as it is
// displayed: on a page turned a quarter, the top of the text is at the left or right edge.
static bool ElemRowInRunningBand(const PdfElementRow &row, const std::map<int, const PdfElementPage *> &pages,
                                 bool &in_header, bool &in_footer) {
	auto it = pages.find(row.page_number);
	if (it == pages.end()) {
		return ElemInRunningBand(row.y0, 0.0, in_header, in_footer);
	}
	auto &page = *it->second;
	switch (page.rotation) {
	case 1:
		return ElemInRunningBand(page.width - row.x1, page.width, in_header, in_footer);
	case 2:
		return ElemInRunningBand(page.height - row.y1, page.height, in_header, in_footer);
	case 3:
		return ElemInRunningBand(row.x0, page.width, in_header, in_footer);
	default:
		return ElemInRunningBand(row.y0, page.height, in_header, in_footer);
	}
}

static void ElemDemoteRunningHeaders(std::vector<PdfElementRow> &rows,
                                     const std::map<int, const PdfElementPage *> &pages) {
	std::map<string, std::set<int>> header_pages;
	std::map<string, std::set<int>> footer_pages;
	for (auto &row : rows) {
		if (row.element_type != "heading") {
			continue;
		}
		bool in_header = false, in_footer = false;
		ElemRowInRunningBand(row, pages, in_header, in_footer);
		if (in_header) {
			header_pages[row.text].insert(row.page_number);
		}
		if (in_footer) {
			footer_pages[row.text].insert(row.page_number);
		}
	}
	for (auto &row : rows) {
		if (row.element_type != "heading") {
			continue;
		}
		bool in_header = false, in_footer = false;
		if (!ElemRowInRunningBand(row, pages, in_header, in_footer)) {
			continue;
		}
		int n = 0;
		if (in_header) {
			auto hp = header_pages.find(row.text);
			n = hp == header_pages.end() ? 0 : (int)hp->second.size();
		} else {
			auto fp = footer_pages.find(row.text);
			n = fp == footer_pages.end() ? 0 : (int)fp->second.size();
		}
		if (n >= ELEM_RUNNING_MIN_PAGES) {
			row.element_type = "other";
		}
	}
}

static void ElemExtend(pdf_ocr::Box &box, const pdf_ocr::Box &other) {
	box.x0 = MinValue<double>(box.x0, other.x0);
	box.y0 = MinValue<double>(box.y0, other.y0);
	box.x1 = MaxValue<double>(box.x1, other.x1);
	box.y1 = MaxValue<double>(box.y1, other.y1);
}

// Rule 1: cluster one page's words into lines.
// Lines for read_pdf(grain := 'element'). Grouping and reading order come from the shared
// layout engine, so a two-column page no longer merges words from both columns
// into one line — the limitation the segmentation contract above documented.
// This function only adds the element-specific payload: the joined text and the
// line's dominant font size.
static std::vector<ElemLine> ElemBuildLines(std::vector<ElemWord> words, double page_width, double page_height) {
	std::vector<LayoutWord> geom;
	std::vector<LayoutWord> boxes; // the whole boxes, for the gaps between lines
	geom.reserve(words.size());
	boxes.reserve(words.size());
	for (const auto &w : words) {
		LayoutWord g = LayoutWordFromBox(w);
		if (w.has_size_signal) {
			g.font_size = w.size_signal;
		}
		g.is_table = w.table >= 0;
		LayoutWord box = g;
		box.x0 = w.x0;
		box.y0 = w.y0;
		box.x1 = w.x1;
		box.y1 = w.y1;
		geom.push_back(std::move(g));
		boxes.push_back(std::move(box));
	}
	const auto members = LayoutLines(geom, page_width, page_height);
	const int rotation = LayoutPageRotation(geom);
	const auto reading = rotation == 0 ? boxes : LayoutToReadingCoords(boxes, rotation);
	std::vector<ElemLine> lines(members.size());
	for (size_t li = 0; li < members.size(); li++) {
		const auto &idxs = members[li].words;
		auto &line = lines[li];
		ElemFontHistogram line_hist;
		ElemFontHistogram line_size_hist;
		for (size_t k = 0; k < idxs.size(); k++) {
			auto &w = words[idxs[k]];
			const auto &r = reading[idxs[k]];
			line.reading_y0 = k == 0 ? r.y0 : MinValue<double>(line.reading_y0, r.y0);
			line.reading_y1 = k == 0 ? r.y1 : MaxValue<double>(line.reading_y1, r.y1);
			line.reading_x0 = k == 0 ? r.x0 : MinValue<double>(line.reading_x0, r.x0);
			line.reading_x1 = k == 0 ? r.x1 : MaxValue<double>(line.reading_x1, r.x1);
			if (k == 0) {
				line.x0 = w.x0;
				line.y0 = w.y0;
				line.x1 = w.x1;
				line.y1 = w.y1;
				line.on_page = w.on_page;
			} else {
				ElemExtend(line.on_page, w.on_page);
				line.x0 = MinValue<double>(line.x0, w.x0);
				line.y0 = MinValue<double>(line.y0, w.y0);
				line.x1 = MaxValue<double>(line.x1, w.x1);
				line.y1 = MaxValue<double>(line.y1, w.y1);
			}
			if (k == 0 && w.bullet_x1 > w.bullet_x0) {
				ElemWord bullet(w);
				bullet.text = "\xE2\x80\xA2";
				bullet.x0 = bullet.on_page.x0 = w.bullet_x0;
				bullet.x1 = bullet.on_page.x1 = w.bullet_x1;
				bullet.style = pdf_page::FontStyle();
				ElemExtend(line.on_page, bullet.on_page);
				line.x0 = MinValue<double>(line.x0, bullet.x0);
				line.x1 = MaxValue<double>(line.x1, bullet.x1);
				line.text = bullet.text + " ";
				line.words.push_back(std::move(bullet));
				w.space_before = true;
			}
			if (k > 0 && LayoutSpaceBetween(geom[idxs[k - 1]], geom[idxs[k]])) {
				line.text += " ";
				w.space_before = true;
			}
			line.text += w.text;
			line.table = w.table;
			if (w.has_font) {
				ElemFontTally(line_hist, w.font_size, Utf8CodepointCount(w.text));
			}
			if (w.has_size_signal) {
				ElemFontTally(line_size_hist, w.size_signal, w.text.size());
			} else if (w.has_font) {
				ElemFontTally(line_size_hist, w.font_size, w.text.size());
			}
			line.words.push_back(w);
		}
		line.font_size = ElemModalFontSize(line_hist);
		line.size_signal = ElemModalFontSize(line_size_hist);
		line.has_font = !line_hist.empty();
	}
	// Lines across the columns make up a column of their own, numbered -1.
	std::map<int32_t, std::pair<double, double>> columns;
	for (size_t li = 0; li < lines.size(); li++) {
		if (lines[li].table < 0) {
			auto &line = lines[li];
			auto &column =
			    columns.emplace(members[li].band, std::make_pair(line.reading_x0, line.reading_x1)).first->second;
			column.first = MinValue<double>(column.first, line.reading_x0);
			column.second = MaxValue<double>(column.second, line.reading_x1);
		}
	}
	for (size_t li = 0; li < lines.size(); li++) {
		lines[li].column_x0 = columns[members[li].band].first;
		lines[li].column_x1 = columns[members[li].band].second;
	}
	return lines;
}

static bool ElemIsProse(const ElemLine &line) {
	size_t words = 0, alphabetic = 0;
	for (const auto &word : line.words) {
		const size_t count = LayoutWordsIn(word.text);
		words += count;
		alphabetic += LayoutIsAlphabeticWord(word.text) ? count : 0;
	}
	return alphabetic >= 5 && alphabetic * 2 > words;
}

// A line that ends a sentence: its last visible character is sentence-final
// punctuation, ignoring trailing closing quotes, parentheses or brackets.
// Only consulted on wide-spaced pages (rule 2d), where it is the one signal
// that separates one-line paragraphs from the lines of a paragraph.
static bool ElemEndsSentence(const string &text) {
	size_t last = text.size();
	while (last > 0) {
		const unsigned char c = static_cast<unsigned char>(text[last - 1]);
		if (c == ' ' || c == '\t') {
			last--;
		} else {
			break;
		}
	}
	if (last == 0) {
		return false;
	}
	// A closing quote or bracket after the stop belongs to the sentence.
	static const char *kClosers = "\"')]}";
	while (last > 0 && strchr(kClosers, text[last - 1]) != nullptr) {
		last--;
	}
	if (last == 0) {
		return false;
	}
	const char c = text[last - 1];
	if (c == '.' || c == '!' || c == '?') {
		return true;
	}
	// U+2026 HORIZONTAL ELLIPSIS, three UTF-8 bytes.
	return last >= 3 && text.compare(last - 3, 3, "\xE2\x80\xA6") == 0;
}

// The gap between the lines of the page's running text, taken where a line runs to the end
// of its column, or as far as the next one, and that goes on below. 0 when the page has too few such lines.
static double ElemRunningTextGap(const std::vector<ElemLine> &lines) {
	std::vector<double> gaps;
	for (size_t li = 1; li < lines.size(); li++) {
		const auto &prev = lines[li - 1], &cur = lines[li];
		const double height = prev.reading_y1 - prev.reading_y0;
		const double gap = cur.reading_y0 - prev.reading_y1;
		// A title or a page number may reach further right than the lines of the text.
		const bool is_full = prev.column_x1 - prev.reading_x1 < 0.1 * (prev.column_x1 - prev.reading_x0) ||
		                     std::fabs(cur.reading_x1 - prev.reading_x1) < 2.0 * height;
		if (prev.table < 0 && cur.table < 0 && ElemIsProse(prev) && is_full &&
		    prev.words.front().rotation == lines.front().words.front().rotation &&
		    std::fabs(cur.reading_x0 - prev.reading_x0) < height && gap > -0.5 * height && gap < 3.0 * height &&
		    !ElemIsListMarkerLine(cur.text) && !HasDottedLeader(prev.text)) {
			gaps.push_back(gap);
		}
	}
	return gaps.size() < ELEM_RUNNING_TEXT_MIN_LINES ? 0.0 : Median(std::move(gaps));
}

// Rules 2 + 4-7: segment one page's lines into blocks and classify them.
// body_size follows rule 3; rows are appended in reading order with 1-based
// element_idx.
static void ElemEmitPageBlocks(const std::vector<ElemLine> &lines, int page_number, double body_size,
                               std::vector<PdfElementRow> &rows) {
	if (lines.empty()) {
		return;
	}
	std::vector<double> heights;
	heights.reserve(lines.size());
	for (auto &line : lines) {
		if (line.table < 0) {
			heights.push_back(line.reading_y1 - line.reading_y0);
		}
	}
	double median_height = Median(heights);
	const double running_gap = ElemRunningTextGap(lines);
	const double max_gap =
	    MaxValue(ELEM_BLOCK_GAP_RATIO * median_height, running_gap + ELEM_BLOCK_EXTRA_GAP_RATIO * median_height);
	// Rule 2d: when the running-text gap alone is wider than the gap-break
	// threshold, a gap cannot separate paragraphs from lines — the paragraph
	// gap IS the line gap (a page of one-line paragraphs set double-spaced).
	// A sentence-final line is then the only paragraph signal left.
	const bool wide_spacing = median_height > 0 && running_gap > ELEM_BLOCK_GAP_RATIO * median_height;

	// Group line indices into blocks.
	std::vector<std::vector<size_t>> blocks;
	for (size_t li = 0; li < lines.size(); li++) {
		bool start_new = blocks.empty();
		if (!start_new) {
			const auto &prev = lines[blocks.back().back()];
			const auto &cur = lines[li];
			double gap = cur.reading_y0 - prev.reading_y1;
			const double cur_max_gap = LayoutLinesNeedSpace(prev.text, cur.text)
			                               ? max_gap
			                               : MaxValue(max_gap, ELEM_UNSPACED_BLOCK_GAP_RATIO * median_height);
			bool gap_break = median_height > 0 && gap > cur_max_gap; // rule 2a
			bool font_break = prev.size_signal > 0 && cur.size_signal > 0 &&
			                  std::fabs(cur.size_signal - prev.size_signal) >
			                      ELEM_FONT_CHANGE_RATIO * MinValue(prev.size_signal, cur.size_signal); // rule 2b
			bool list_break = ElemIsListMarkerLine(cur.text);                                           // rule 2c
			// A sentence that ends on a line of its own ends the paragraph
			// with it; gap >= 0 keeps overlapping lines (superscripts, rules)
			// from splitting on a stray stop.
			bool sentence_break = wide_spacing && gap >= 0 && ElemEndsSentence(prev.text); // rule 2d
			start_new = gap_break || font_break || list_break || sentence_break || prev.table >= 0 || cur.table >= 0;
		}
		if (start_new) {
			blocks.emplace_back();
		}
		blocks.back().push_back(li);
	}

	int element_idx = 0;
	for (auto &block : blocks) {
		PdfElementRow row;
		row.page_number = page_number;
		row.element_idx = ++element_idx;
		row.first_line = block.front();
		row.end_line = block.back() + 1;
		ElemFontHistogram block_hist;
		ElemFontHistogram block_size_hist;
		ElemFontNameHistogram block_font_hist;
		size_t word_count = 0;
		size_t word_order = 0;
		pdf_ocr::Box on_page = lines[block.front()].on_page;
		bool first = true;
		for (auto li : block) {
			const auto &line = lines[li];
			ElemExtend(on_page, line.on_page);
			if (!first && LayoutLinesNeedSpace(row.text, line.text)) {
				row.text += " ";
			}
			first = false;
			row.text += line.text;
			for (auto &w : line.words) {
				word_count += LayoutWordsIn(w.text);
				if (w.has_font) {
					ElemFontTally(block_hist, w.font_size, Utf8CodepointCount(w.text));
					ElemFontTally(block_font_hist, w.font_name, Utf8CodepointCount(w.text), word_order);
				}
				if (w.has_size_signal) {
					ElemFontTally(block_size_hist, w.size_signal, Utf8CodepointCount(w.text));
				} else if (w.has_font) {
					ElemFontTally(block_size_hist, w.font_size, Utf8CodepointCount(w.text));
				}
				word_order++;
			}
		}
		row.x0 = on_page.x0;
		row.y0 = on_page.y0;
		row.x1 = on_page.x1;
		row.y1 = on_page.y1;
		row.font_size = ElemModalFontSize(block_hist);
		row.has_font = row.font_size > 0;
		double block_size = ElemModalFontSize(block_size_hist);
		row.font_name = ElemModalFontName(block_font_hist);
		row.has_font_name = !block_font_hist.empty();

		row.relative_size = body_size > 0 ? block_size / body_size : 0.0;

		const string &first_line_text = lines[block.front()].text;
		if (lines[block.front()].table >= 0) {
			row.element_type = "table";
		} else if ((block_size > 0 && body_size > 0 && block_size >= ELEM_HEADING_SIZE_RATIO * body_size &&
		            Utf8CodepointCount(row.text) < ELEM_HEADING_MAX_CHARS) ||
		           ((body_size <= 0 || block_size >= ELEM_CAPS_HEADING_MIN_SIZE_RATIO * body_size) &&
		            ElemIsAllCapsHeading(row.text, word_count))) {
			row.element_type = "heading"; // rule 4 (font size) or 4b (ALL-CAPS)
		} else if (ElemIsListMarkerLine(first_line_text)) {
			row.element_type = "list_item"; // rule 5
		} else if (word_count >= ELEM_MIN_PARAGRAPH_WORDS) {
			row.element_type = "paragraph"; // rule 6
		} else {
			row.element_type = "other"; // rule 7
		}
		rows.push_back(std::move(row));
	}
}

// How a table that crosses the gutter between two reading columns reads on one side of it.
struct ElemTableSide {
	double words_per_line = 0.0;
	double alphabetic = 0.0; // share of its words
};

static ElemTableSide ElemReadTableSide(const std::vector<pdf_page::Word> &boxes, const PageTable &table, double from,
                                       double to) {
	std::vector<LayoutWord> words;
	size_t alphabetic = 0;
	for (auto &box : boxes) {
		const double x = 0.5 * (box.x0 + box.x1);
		if (x >= from && x < to && table.Contains(box.x0, box.y0, box.x1, box.y1)) {
			words.push_back(LayoutWordFromBox(box));
			alphabetic += LayoutIsAlphabeticWord(box.text);
		}
	}
	ElemTableSide side;
	if (!words.empty()) {
		std::vector<int32_t> one_column(words.size(), 0);
		const auto lines = LayoutLineIds(words, one_column);
		side.words_per_line =
		    static_cast<double>(words.size()) / static_cast<double>(*std::max_element(lines.begin(), lines.end()));
		side.alphabetic = static_cast<double>(alphabetic) / static_cast<double>(words.size());
	}
	return side;
}

// Lines of two reading columns stand beside each other like the cells of a table.
static bool ElemIsTextInColumns(const std::vector<pdf_page::Word> &boxes, const PageTable &table,
                                const std::vector<std::pair<double, double>> &gutters) {
	for (auto &gutter : gutters) {
		const double middle = 0.5 * (gutter.first + gutter.second);
		if (table.is_ruled || table.x0 >= middle || table.x1 <= middle) {
			continue;
		}
		const auto left = ElemReadTableSide(boxes, table, table.x0, middle);
		const auto right = ElemReadTableSide(boxes, table, middle, NumericLimits<double>::Maximum());
		auto is_text = [](const ElemTableSide &side, double min_alphabetic) {
			return side.words_per_line >= 5.0 && side.alphabetic >= min_alphabetic;
		};
		if (is_text(left, 0.8) || is_text(right, 0.8) || (is_text(left, 0.5) && is_text(right, 0.5))) {
			return true;
		}
	}
	return false;
}

// A caller of the table grain asked for tables, and gets doubtful ones too. In running
// text those would do harm: the labels of a drawing are a few short entries in a large
// grid, and prose beside notes in the margin has cells as long as paragraphs.
static bool ElemIsClearTable(const PageTable &table) {
	if (table.cells.size() < 2 || table.cells.front().empty()) {
		return false;
	}
	size_t filled = 0, characters = 0;
	for (auto &row : table.cells) {
		for (auto &cell : row) {
			filled += !cell.empty();
			characters += Utf8CodepointCount(cell);
		}
	}
	const bool is_sparse = filled * 5 < table.cells.size() * table.cells.front().size() * 2;
	return !(is_sparse && characters <= 5 * filled) && !(!table.is_ruled && characters > 200 * filled);
}

// Frames around the links of a paragraph look like a small ruled table, but the lines run
// on across its border.
static bool ElemCutsLines(const std::vector<pdf_page::Word> &boxes, const PageTable &table) {
	size_t cuts = 0;
	for (size_t i = 1; i < boxes.size(); i++) {
		const auto &a = boxes[i - 1], &b = boxes[i];
		const double height = MinValue(a.y1 - a.y0, b.y1 - b.y0);
		const double overlap = MinValue(a.y1, b.y1) - MaxValue(a.y0, b.y0);
		cuts += overlap > 0.5 * height && std::fabs(b.x0 - a.x1) < 0.5 * height &&
		        table.Contains(a.x0, a.y0, a.x1, a.y1) != table.Contains(b.x0, b.y0, b.x1, b.y1);
	}
	return cuts * 2 >= table.cells.size();
}

// The tables of a page of running text. Reading columns are searched one by one, unless a
// table goes across them.
static std::vector<PageTable> ElemFindTables(const std::vector<pdf_page::Word> &boxes,
                                             const std::vector<pdf_page::Rule> &rules, double page_width,
                                             double page_height) {
	std::vector<PageTable> tables;
	std::vector<std::pair<double, double>> gutters;
	const auto bands = LayoutColumnBands(LayoutWordsFromBoxes(boxes), page_width, page_height, &gutters);
	for (auto &table : ReconstructTableGrids(TableWordsFromBoxes(boxes), rules)) {
		if (ElemIsClearTable(table) && !ElemCutsLines(boxes, table) && !ElemIsTextInColumns(boxes, table, gutters)) {
			tables.push_back(std::move(table));
		}
	}
	for (int32_t band = 0; !gutters.empty() && band <= static_cast<int32_t>(gutters.size()); band++) {
		std::vector<pdf_page::Word> column;
		for (size_t i = 0; i < boxes.size(); i++) {
			auto &box = boxes[i];
			if (bands[i] == band && std::none_of(tables.begin(), tables.end(), [&](const PageTable &table) {
				    return table.Contains(box.x0, box.y0, box.x1, box.y1);
			    })) {
				column.push_back(box);
			}
		}
		for (auto &table : ReconstructTableGrids(TableWordsFromBoxes(column), {})) {
			if (ElemIsClearTable(table) && !ElemCutsLines(column, table)) {
				tables.push_back(std::move(table));
			}
		}
	}
	return tables;
}

// Moves the words of the page's tables out of `words` and puts one box in for each table.
static std::vector<PageTable> ElemTakeOutTables(std::vector<ElemWord> &words, const std::vector<pdf_page::Rule> &rules,
                                                double page_width, double page_height) {
	// The table engine reads rows across the page; on a turned page they run along it.
	if (std::all_of(words.begin(), words.end(), [](const ElemWord &w) { return w.rotation != 0; })) {
		return {};
	}
	const std::vector<pdf_page::Word> boxes(words.begin(), words.end());
	const bool straightened = std::any_of(words.begin(), words.end(), [](const ElemWord &w) {
		return w.on_page.x0 != w.x0 || w.on_page.y0 != w.y0 || w.on_page.x1 != w.x1 || w.on_page.y1 != w.y1;
	});
	auto tables = ElemFindTables(boxes, rules, page_width, page_height);
	for (size_t t = 0; t < tables.size(); t++) {
		auto &table = tables[t];
		// Its box where the page was read as it stands; elsewhere that of its words.
		pdf_ocr::Box on_page {table.x0, table.y0, table.x1, table.y1};
		bool moved = false;
		words.erase(std::remove_if(words.begin(), words.end(),
		                           [&](const ElemWord &w) {
			                           if (w.table >= 0 || !table.Contains(w.x0, w.y0, w.x1, w.y1)) {
				                           return false;
			                           }
			                           if (straightened && !moved) {
				                           on_page = w.on_page;
				                           moved = true;
			                           } else if (straightened) {
				                           ElemExtend(on_page, w.on_page);
			                           }
			                           return true;
		                           }),
		            words.end());
		pdf_page::Word box;
		box.x0 = table.x0;
		box.y0 = table.y0;
		box.x1 = table.x1;
		box.y1 = table.y1;
		words.emplace_back(std::move(box));
		words.back().table = static_cast<int>(t);
		words.back().on_page = on_page;
	}
	return tables;
}

// Finds the bullets that the page draws as shapes and not as letters: a dot no larger than
// one, beside the start of a line and with room on its other side. One alone may be
// anything, so there must be another right above or below.
static void ElemFindDrawnBullets(std::vector<ElemWord> &words, const std::vector<pdf_page::Dot> &dots) {
	std::vector<std::pair<ElemWord *, const pdf_page::Dot *>> bullets;
	for (auto &dot : dots) {
		const double middle = 0.5 * (dot.y0 + dot.y1);
		ElemWord *right = nullptr, *left = nullptr;
		for (auto &word : words) {
			if (word.table >= 0 || word.rotation != 0 || word.y0 > middle || word.y1 < middle) {
				continue;
			}
			if (word.x0 >= dot.x1 - 0.5 && (!right || word.x0 < right->x0)) {
				right = &word;
			} else if (word.x1 <= dot.x0 + 0.5 && (!left || word.x1 > left->x1)) {
				left = &word;
			}
		}
		ElemWord *beside = right, *behind = left;
		if (left && left->right_to_left) {
			std::swap(beside, behind);
		}
		if (!beside) {
			continue;
		}
		auto distance = [&](const ElemWord &word) {
			return word.x0 >= dot.x1 - 0.5 ? word.x0 - dot.x1 : dot.x0 - word.x1;
		};
		const double size = beside->font_size;
		if (dot.x1 - dot.x0 <= 0.6 * size && distance(*beside) <= 3.0 * size &&
		    !(behind && distance(*behind) < 1.5 * size) && !ElemIsListMarkerLine(beside->text + " ")) {
			bullets.emplace_back(beside, &dot);
		}
	}
	for (auto &bullet : bullets) {
		auto &dot = *bullet.second;
		if (std::any_of(bullets.begin(), bullets.end(), [&](const std::pair<ElemWord *, const pdf_page::Dot *> &other) {
			    return other.first != bullet.first && std::fabs(other.second->x0 - dot.x0) < 1.0 &&
			           std::fabs(other.second->y0 - dot.y0) < 12.0 * bullet.first->font_size;
		    })) {
			bullet.first->bullet_x0 = dot.x0;
			bullet.first->bullet_x1 = dot.x1;
		}
	}
}

PdfElementPage ReadElementPage(const PdfPage &page, int page_idx, const PdfOptions &opt, bool find_tables) {
	PdfElementPage out;
	auto dimensions = PageDisplayDimensions(*page);
	out.page_number = page_idx + 1;
	out.height = dimensions.second;
	out.width = dimensions.first;
	std::vector<pdf_page::Word> boxes;
	pdf_ocr::WordsResult ocr;
	out.is_ocr = LoadWordsForPage(page, opt, boxes, ocr);
	std::vector<ElemWord> words;
	if (out.is_ocr) {
		// OCR has no font metrics; box height is the scale signal, with the
		// median line height providing the page's body-size baseline.
		words.reserve(ocr.words.size());
		for (auto &b : ocr.words) {
			pdf_page::Word box;
			box.text = std::move(b.text);
			box.x0 = b.upright.x0;
			box.y0 = b.upright.y0;
			box.x1 = b.upright.x1;
			box.y1 = b.upright.y1;
			box.space_drawn_after = true; // Tesseract splits words at spaces only
			box.right_to_left = b.right_to_left;
			box.turned_run = b.turned_run;
			ElemWord w(std::move(box));
			w.on_page = {b.x0, b.y0, b.x1, b.y1};
			w.size_signal = b.upright.y1 - b.upright.y0;
			w.has_size_signal = w.size_signal > 0.0;
			words.push_back(std::move(w));
		}
	} else {
		words.reserve(boxes.size());
		for (auto &b : boxes) {
			if (b.has_font) {
				ElemFontTally(out.font_sizes, b.font_size, Utf8CodepointCount(b.text));
			}
			words.emplace_back(std::move(b));
		}
	}
	if (ocr.rotation % 180 != 0) {
		std::swap(dimensions.first, dimensions.second); // the lines of a sideways scan run along its height
	}
	if (find_tables) {
		out.tables = ElemTakeOutTables(words, page.Rules(), dimensions.first, dimensions.second);
	}
	if (!out.is_ocr) {
		ElemFindDrawnBullets(words, page.Dots());
	}
	if (!words.empty()) {
		const int rotation = words.front().rotation & 3;
		if (std::all_of(words.begin(), words.end(), [&](const ElemWord &w) { return (w.rotation & 3) == rotation; })) {
			out.rotation = rotation;
		}
		out.lines = ElemBuildLines(std::move(words), dimensions.first, dimensions.second);
	}
	return out;
}

double DocumentBodySize(const std::vector<PdfElementPage> &pages) {
	ElemFontHistogram doc_hist;
	for (auto &page : pages) {
		for (auto &size : page.font_sizes) {
			doc_hist[size.first] += size.second;
		}
	}
	return ElemModalFontSize(doc_hist);
}

std::vector<PdfElementRow> ClassifyElements(const std::vector<PdfElementPage> &pages) {
	std::vector<PdfElementRow> rows;
	std::map<int, const PdfElementPage *> pages_by_number;
	for (auto &page : pages) {
		pages_by_number[page.page_number] = &page;
	}
	const double body_size = DocumentBodySize(pages);
	for (auto &page : pages) {
		double page_body_size = body_size;
		if (page.is_ocr) {
			std::vector<double> line_heights;
			line_heights.reserve(page.lines.size());
			for (auto &line : page.lines) {
				line_heights.push_back(line.y1 - line.y0);
			}
			page_body_size = Median(std::move(line_heights));
		}
		ElemEmitPageBlocks(page.lines, page.page_number, page_body_size, rows);
	}
	ElemDemoteRunningHeaders(rows, pages_by_number);
	return rows;
}

} // namespace pdf
} // namespace duckdb
