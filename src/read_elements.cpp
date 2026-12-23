// read_pdf(grain := 'element')
#include "read_elements.hpp"
#include "native_reader.hpp"
#include "pdf_input.hpp"
#include "pdf_layout.hpp"
#include "pdf_options.hpp"
#include "pdf_page_ocr.hpp"
#include "registry.hpp"

namespace duckdb {
namespace pdf {

//===--------------------------------------------------------------------===//
// read_pdf_elements -> one row per layout element
//   (file, page_number, element_idx, element_type, text, font_size,
//    bbox_x0, bbox_y0, bbox_x1, bbox_y1, font_name)
//
// Deterministic geometry over the shared native/OCR word source
// (page::text_list with font info, or tesseract boxes). Pipeline: words -> lines -> blocks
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
//          ELEM_BLOCK_GAP_RATIO x the median line height on the page;
//       b. FONT BREAK: the line's dominant font size differs from the
//          previous line's by more than ELEM_FONT_CHANGE_RATIO
//          (relative to the previous line's size);
//       c. LIST BREAK: the line begins with a list marker (see rule 4)
//          — every list item becomes its own block regardless of gaps.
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

// Rule 2b: relative font-size change > this fraction starts a new block.
static constexpr double ELEM_FONT_CHANGE_RATIO = 0.15;

// Rule 4: heading must be at least this multiple of the body font size...
static constexpr double ELEM_HEADING_SIZE_RATIO = 1.15;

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

struct ElemWord {
	double x0 = 0.0, y0 = 0.0, x1 = 0.0, y1 = 0.0;
	int rotation = 0;
	string text;
	string font_name;
	double font_size = 0.0;
	bool has_font = false;
	double size_signal = 0.0;
	bool has_size_signal = false;
};

struct ElemLine {
	double x0 = 0.0, y0 = 0.0, x1 = 0.0, y1 = 0.0;
	double reading_y0 = 0.0, reading_y1 = 0.0; // extent down the page as the text is read
	std::vector<ElemWord> words;
	string text;
	double font_size = 0.0;   // dominant (modal by char count); 0 => unknown
	double size_signal = 0.0; // classification size; font size or OCR box height
	bool has_font = false;
};

// Character-count-weighted font-size histogram; keys are sizes rounded to
// 0.01pt so float jitter from poppler does not split one logical size.
using ElemFontHistogram = std::map<long long, size_t>;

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

// Shared by read_pdf_elements and pdf_to_markdown. UTF-8 bullets Word /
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
// pdf_chunks.heading is a section title, not "TIM MADDEN" / running title.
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

static void ElemDemoteRunningHeaders(std::vector<PdfElementRow> &rows, const std::map<int, double> &page_h) {
	std::map<string, std::set<int>> header_pages;
	std::map<string, std::set<int>> footer_pages;
	for (auto &row : rows) {
		if (row.element_type != "heading") {
			continue;
		}
		auto it = page_h.find(row.page_number);
		double ph = it == page_h.end() ? 0.0 : it->second;
		bool in_header = false, in_footer = false;
		ElemInRunningBand(row.y0, ph, in_header, in_footer);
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
		auto it = page_h.find(row.page_number);
		double ph = it == page_h.end() ? 0.0 : it->second;
		bool in_header = false, in_footer = false;
		if (!ElemInRunningBand(row.y0, ph, in_header, in_footer)) {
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

// Rule 1: cluster one page's words into lines.
// Lines for read_pdf_elements. Grouping and reading order come from the shared
// layout engine, so a two-column page no longer merges words from both columns
// into one line — the limitation the segmentation contract above documented.
// This function only adds the element-specific payload: the joined text and the
// line's dominant font size.
static std::vector<ElemLine> ElemBuildLines(std::vector<ElemWord> words, double page_width, double page_height) {
	std::vector<LayoutWord> geom;
	geom.reserve(words.size());
	for (const auto &w : words) {
		LayoutWord g;
		g.x0 = w.x0;
		g.y0 = w.y0;
		g.x1 = w.x1;
		g.y1 = w.y1;
		g.font_size = w.has_size_signal ? w.size_signal : (w.has_font ? w.font_size : 0.0);
		g.rotation = w.rotation;
		g.text = w.text;
		geom.push_back(std::move(g));
	}
	std::vector<std::pair<double, double>> gutters;
	auto bands = LayoutColumnBands(geom, page_width, page_height, &gutters);
	auto line_ids = LayoutLineIds(geom, bands, gutters);
	int32_t line_count = 0;
	for (int32_t l : line_ids) {
		line_count = MaxValue<int32_t>(line_count, l);
	}
	std::vector<std::vector<size_t>> members(static_cast<size_t>(line_count));
	for (size_t i = 0; i < words.size(); i++) {
		if (line_ids[i] > 0) {
			members[static_cast<size_t>(line_ids[i] - 1)].push_back(i);
		}
	}
	const int rotation = LayoutPageRotation(geom);
	const auto reading = rotation == 0 ? geom : LayoutToReadingCoords(geom, rotation);
	std::vector<ElemLine> lines(static_cast<size_t>(line_count));
	for (size_t li = 0; li < members.size(); li++) {
		auto &idxs = members[li];
		std::sort(idxs.begin(), idxs.end(),
		          [&](size_t a, size_t b) { return LayoutReadingKey(geom[a]) < LayoutReadingKey(geom[b]); });
		auto &line = lines[li];
		ElemFontHistogram line_hist;
		ElemFontHistogram line_size_hist;
		for (size_t k = 0; k < idxs.size(); k++) {
			const auto &w = words[idxs[k]];
			const auto &r = reading[idxs[k]];
			line.reading_y0 = k == 0 ? r.y0 : MinValue<double>(line.reading_y0, r.y0);
			line.reading_y1 = k == 0 ? r.y1 : MaxValue<double>(line.reading_y1, r.y1);
			if (k == 0) {
				line.x0 = w.x0;
				line.y0 = w.y0;
				line.x1 = w.x1;
				line.y1 = w.y1;
			} else {
				line.x0 = MinValue<double>(line.x0, w.x0);
				line.y0 = MinValue<double>(line.y0, w.y0);
				line.x1 = MaxValue<double>(line.x1, w.x1);
				line.y1 = MaxValue<double>(line.y1, w.y1);
			}
			if (!line.text.empty()) {
				line.text += " ";
			}
			line.text += w.text;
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
	return lines;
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
		heights.push_back(line.reading_y1 - line.reading_y0);
	}
	double median_height = Median(heights);

	// Group line indices into blocks.
	std::vector<std::vector<size_t>> blocks;
	for (size_t li = 0; li < lines.size(); li++) {
		bool start_new = blocks.empty();
		if (!start_new) {
			const auto &prev = lines[blocks.back().back()];
			const auto &cur = lines[li];
			double gap = cur.reading_y0 - prev.reading_y1;
			bool gap_break = median_height > 0 && gap > ELEM_BLOCK_GAP_RATIO * median_height; // rule 2a
			bool font_break =
			    prev.size_signal > 0 && cur.size_signal > 0 &&
			    std::fabs(cur.size_signal - prev.size_signal) > ELEM_FONT_CHANGE_RATIO * prev.size_signal; // rule 2b
			bool list_break = ElemIsListMarkerLine(cur.text);                                              // rule 2c
			start_new = gap_break || font_break || list_break;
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
		ElemFontHistogram block_hist;
		ElemFontHistogram block_size_hist;
		ElemFontNameHistogram block_font_hist;
		size_t word_count = 0;
		size_t word_order = 0;
		bool first = true;
		for (auto li : block) {
			const auto &line = lines[li];
			if (first) {
				row.x0 = line.x0;
				row.y0 = line.y0;
				row.x1 = line.x1;
				row.y1 = line.y1;
				first = false;
			} else {
				row.x0 = MinValue<double>(row.x0, line.x0);
				row.y0 = MinValue<double>(row.y0, line.y0);
				row.x1 = MaxValue<double>(row.x1, line.x1);
				row.y1 = MaxValue<double>(row.y1, line.y1);
				row.text += " ";
			}
			row.text += line.text;
			word_count += line.words.size();
			for (auto &w : line.words) {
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
		row.font_size = ElemModalFontSize(block_hist);
		row.has_font = row.font_size > 0;
		double block_size = ElemModalFontSize(block_size_hist);
		row.font_name = ElemModalFontName(block_font_hist);
		row.has_font_name = !block_font_hist.empty();

		const string &first_line_text = lines[block.front()].text;
		if ((block_size > 0 && body_size > 0 && block_size >= ELEM_HEADING_SIZE_RATIO * body_size &&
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

void ElementsProcessFile(ClientContext &context, const string &path, const PdfOptions &opt,
                         std::vector<PdfElementRow> &rows) {
	std::lock_guard<std::recursive_mutex> poppler_guard(PopplerMutex());
	rows.clear();
	string bytes;
	ReadAllBytes(context, path, bytes);
	auto doc = LoadDoc(bytes, opt.password, path);
	int page_count = doc->pages();
	int first_0 = opt.first_page > 0 ? opt.first_page - 1 : 0;
	int last_0 = opt.last_page < 0 ? page_count : MinValue<int>(opt.last_page, page_count);

	struct ElemPageLines {
		int page_number;
		std::vector<ElemLine> lines;
		bool is_ocr;
	};
	std::vector<ElemPageLines> page_lines;
	std::map<int, double> page_h; // 1-based page -> crop height
	ElemFontHistogram doc_hist;
	for (int p = first_0; p < last_0; p++) {
		unique_ptr<poppler::page> page(doc->create_page(p));
		if (!page) {
			continue;
		}
		auto dimensions = PageDisplayDimensions(*page);
		page_h[p + 1] = dimensions.second;
		std::vector<MergedTextBox> boxes;
		std::vector<OcrWord> ocr_boxes;
		bool page_is_ocr = LoadWordsForPage(page.get(), opt, boxes, ocr_boxes);
		std::vector<ElemWord> words;
		if (page_is_ocr) {
			// OCR has no font metrics; box height is the scale signal, with the
			// median line height providing the page's body-size baseline.
			words.reserve(ocr_boxes.size());
			for (auto &b : ocr_boxes) {
				ElemWord w;
				w.text = b.text;
				w.x0 = b.x0;
				w.y0 = b.y0;
				w.x1 = b.x1;
				w.y1 = b.y1;
				w.size_signal = b.y1 - b.y0;
				w.has_size_signal = w.size_signal > 0.0;
				words.push_back(std::move(w));
			}
		} else {
			words.reserve(boxes.size());
			for (auto &b : boxes) {
				ElemWord w;
				w.text = b.text;
				w.x0 = b.x0;
				w.y0 = b.y0;
				w.x1 = b.x1;
				w.y1 = b.y1;
				w.rotation = b.rotation;
				w.has_font = b.has_font;
				w.font_name = b.has_font ? b.font_name : string();
				w.font_size = b.has_font ? b.font_size : 0.0;
				if (w.has_font) {
					ElemFontTally(doc_hist, w.font_size, Utf8CodepointCount(w.text));
				}
				words.push_back(std::move(w));
			}
		}
		if (!words.empty()) {
			page_lines.push_back(
			    {p + 1, ElemBuildLines(std::move(words), dimensions.first, dimensions.second), page_is_ocr});
		}
	}
	double body_size = ElemModalFontSize(doc_hist);
	for (auto &pl : page_lines) {
		double page_body_size = body_size;
		if (pl.is_ocr) {
			std::vector<double> line_heights;
			line_heights.reserve(pl.lines.size());
			for (auto &line : pl.lines) {
				line_heights.push_back(line.y1 - line.y0);
			}
			page_body_size = Median(std::move(line_heights));
		}
		ElemEmitPageBlocks(pl.lines, pl.page_number, page_body_size, rows);
	}
	ElemDemoteRunningHeaders(rows, page_h);
}

struct ReadPdfElementsBindData : public TableFunctionData {
	vector<string> files;
	PdfOptions opt;
};

struct ReadPdfElementsState : public GlobalTableFunctionState {
	idx_t file_idx = 0;
	idx_t row_idx = 0;
	std::vector<PdfElementRow> rows;
	string current_file;
	idx_t MaxThreads() const override {
		return 1;
	}
};

static unique_ptr<FunctionData> ReadPdfElementsBind(ClientContext &context, TableFunctionBindInput &input,
                                                    vector<LogicalType> &return_types, vector<Identifier> &names) {
	auto result = make_uniq<ReadPdfElementsBindData>();
	result->files = ResolveFiles(context, StringValue::Get(input.inputs[0]));
	// Preserve the legacy native-only default; OCR is opt-in for this reader.
	result->opt.auto_ocr = false;
	ParseNamed(input.named_parameters, result->opt);
	PdfCheckOcrPaths(context, result->opt);
	return_types = {LogicalType::VARCHAR, LogicalType::INTEGER, LogicalType::INTEGER, LogicalType::VARCHAR,
	                LogicalType::VARCHAR, LogicalType::DOUBLE,  LogicalType::DOUBLE,  LogicalType::DOUBLE,
	                LogicalType::DOUBLE,  LogicalType::DOUBLE,  LogicalType::VARCHAR};
	names = {"file",    "page_number", "element_idx", "element_type", "text",     "font_size",
	         "bbox_x0", "bbox_y0",     "bbox_x1",     "bbox_y1",      "font_name"};
	return std::move(result);
}

static void ElementsOpenFile(ClientContext &context, const ReadPdfElementsBindData &bind, ReadPdfElementsState &g) {
	g.current_file = bind.files[g.file_idx];
	g.row_idx = 0;
	ElementsProcessFile(context, g.current_file, bind.opt, g.rows);
}

static unique_ptr<GlobalTableFunctionState> ReadPdfElementsInit(ClientContext &context, TableFunctionInitInput &input) {
	auto &bind = input.bind_data->Cast<ReadPdfElementsBindData>();
	auto g = make_uniq<ReadPdfElementsState>();
	if (!bind.files.empty()) {
		ElementsOpenFile(context, bind, *g);
	}
	return std::move(g);
}

static void ReadPdfElementsScan(ClientContext &context, TableFunctionInput &data_p, DataChunk &output) {
	auto &bind = data_p.bind_data->Cast<ReadPdfElementsBindData>();
	auto &g = data_p.global_state->Cast<ReadPdfElementsState>();
	idx_t count = 0;
	while (count < STANDARD_VECTOR_SIZE) {
		if (g.file_idx >= bind.files.size()) {
			break;
		}
		if (g.row_idx >= g.rows.size()) {
			g.file_idx++;
			if (g.file_idx >= bind.files.size()) {
				break;
			}
			ElementsOpenFile(context, bind, g);
			continue;
		}
		auto &row = g.rows[g.row_idx];
		OutString(output.data[0], count, g.current_file);
		OutInt32(output.data[1], count, row.page_number);
		OutInt32(output.data[2], count, row.element_idx);
		OutString(output.data[3], count, row.element_type);
		OutString(output.data[4], count, row.text);
		if (row.has_font) {
			OutDouble(output.data[5], count, row.font_size);
		} else {
			OutDoubleNull(output.data[5], count);
		}
		OutDouble(output.data[6], count, row.x0);
		OutDouble(output.data[7], count, row.y0);
		OutDouble(output.data[8], count, row.x1);
		OutDouble(output.data[9], count, row.y1);
		if (row.has_font_name) {
			OutString(output.data[10], count, row.font_name);
		} else {
			OutStringNull(output.data[10], count);
		}
		g.row_idx++;
		count++;
	}
	output.SetChildCardinality(count);
}

void RegisterReadElements(PdfRegistry &registry) {
	// read_pdf_elements uses the same OCR/native word source and options as
	// read_pdf_words; layout-specific knobs are intentionally not advertised.
	TableFunction read_pdf_elements("read_pdf_elements", {LogicalType::VARCHAR}, ReadPdfElementsScan,
	                                ReadPdfElementsBind, ReadPdfElementsInit);
	AddOcrNamedParams(read_pdf_elements);
	registry.readers.Add("element", NativePdfReader<ReadPdfElementsBindData>(read_pdf_elements));
	// Deprecated spelling retained for downstream readers during migration.
	// Both registrations use the same native binder, scan and scheduling callbacks.
	registry.RegisterFunction(NativePdfReader<ReadPdfElementsBindData>(read_pdf_elements));
}

} // namespace pdf
} // namespace duckdb
