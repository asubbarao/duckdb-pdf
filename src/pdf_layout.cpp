// Layout engine: words into columns, lines and reading order.
#include "pdf_layout.hpp"
#include "glyph_names.hpp"
#include "utf8proc.hpp"

#include <map>

namespace duckdb {
namespace pdf {

double LayoutReadingKey(int rotation, double x0, double y0, double x1, double y1) {
	switch (rotation & 3) {
	case 1:
		return y0;
	case 2:
		return -x1;
	case 3:
		return -y1;
	default:
		return x0;
	}
}

static double LayoutReadingEnd(const LayoutWord &w) {
	switch (w.rotation & 3) {
	case 0:
		return w.x1;
	case 1:
		return w.y1;
	case 2:
		return -w.x0;
	default:
		return -w.y0;
	}
}

double LayoutReadingKey(const LayoutWord &w) {
	return LayoutReadingKey(w.rotation, w.x0, w.y0, w.x1, w.y1);
}

// Two boxes on one line that touch within this fraction of the shorter box height
// are one word when poppler says no space follows the first. A ligature run and the
// rest of its word overlap by a small fraction of the type size (0.2pt at 12.75pt),
// while a real word space is about a quarter of it; scaling by height keeps the
// test the same from footnote to display type, including boxes with no font info.
static constexpr double LAYOUT_JOIN_MAX_GAP_RATIO = 0.1;

std::vector<pdf_page::Word> MergeSpacelessBoxes(std::vector<pdf_page::Word> boxes) {
	std::vector<pdf_page::Word> merged;
	merged.reserve(boxes.size());
	for (auto &current : boxes) {
		if (!pdf_ocr::HasGlyphs(current.text)) {
			continue;
		}
		if (!merged.empty()) {
			auto &previous = merged.back();
			const bool leftwards = (current.right_to_left || current.turned_run >= 0) && current.x0 < previous.x0;
			double gap = leftwards ? previous.x0 - current.x1 : current.x0 - previous.x1;
			double overlap = MinValue<double>(current.y1, previous.y1) - MaxValue<double>(current.y0, previous.y0);
			double shorter = MinValue<double>(current.y1 - current.y0, previous.y1 - previous.y0);
			bool same_line = shorter > 0.0 && overlap >= LAYOUT_LINE_OVERLAP_MIN_RATIO * shorter;
			// The gap test is horizontal, so it only describes two upright boxes.
			if (current.rotation == 0 && previous.rotation == 0 && !previous.has_space_after && same_line &&
			    std::fabs(gap) < LAYOUT_JOIN_MAX_GAP_RATIO * shorter) {
				// Text that runs to the left starts at its right end, wherever Poppler lists it. A
				// turned run, such as a Latin word in an Arabic line, reads the other way.
				const bool turns = current.right_to_left || current.turned_run >= 0 || previous.turned_run >= 0;
				const bool one_run = current.turned_run >= 0 && current.turned_run == previous.turned_run;
				const bool to_left = current.right_to_left != one_run;
				const bool current_first = turns && (current.x0 > previous.x0) == to_left;
				previous.text = pdf_page::JoinNegations(current_first ? current.text + previous.text
				                                                      : previous.text + current.text);
				previous.x0 = MinValue<double>(previous.x0, current.x0);
				previous.y0 = MinValue<double>(previous.y0, current.y0);
				previous.x1 = MaxValue<double>(previous.x1, current.x1);
				previous.y1 = MaxValue<double>(previous.y1, current.y1);
				if (leftwards) {
					previous.space_drawn_before = current.space_drawn_before;
				} else {
					previous.space_drawn_after = current.space_drawn_after;
				}
				previous.has_space_after = current.has_space_after; // a word of three runs keeps merging
				continue;
			}
		}
		merged.push_back(std::move(current));
	}
	return merged;
}

// A candidate gutter must be this many median character widths wide, measured
// in the units the page itself chose rather than in absolute points.
static constexpr double LAYOUT_GUTTER_MIN_CHARS = 3.0;

// ...but LaTeX sets its two columns 10pt apart, which is 2.2 characters of 10pt type,
// and the IEEE style 12pt. Table cells stand that close too, so a gutter narrower than
// the limit above counts only when it is wider than the spaces between words and what
// it separates looks like reading columns.
static constexpr double LAYOUT_NARROW_GUTTER_MIN_CHARS = 2.0;
static constexpr double LAYOUT_NARROW_GUTTER_MIN_WORD_GAPS = 2.0;

// Reports in a wide sans serif go down to 1.9 characters. The space behind the letter of a
// list item is as wide, so such a gutter counts only on a page that has no wider one.
static constexpr double LAYOUT_NARROWEST_GUTTER_MIN_CHARS = 1.8;

// ...and every column a gutter produces must be at least this fraction of the
// page wide. This is what separates a column boundary from the regular gaps
// inside a table: on the DuckDB Friendly SQL calendar the prose/grid gutter is
// 53.8pt and leaves columns 42% and 40% of the page wide, while the gaps
// between weekday columns are 20.6pt and would leave columns 3% wide.
static constexpr double LAYOUT_BAND_MIN_WIDTH_RATIO = 0.12;

// ...and wide enough to hold a line of text, measured in the page's own
// characters. A page fraction alone is not enough, because a small page can
// carry a narrow table whose cell columns are a large fraction of it:
// test/data/table.pdf splits Item | Qty | Price into bands 34% and 47% of the
// page, but only 12 characters wide. Real reading columns are far wider — the
// calendar's are 65 characters, a two-column paper's around 45.
static constexpr double LAYOUT_BAND_MIN_CHARS = 20.0;

// Pages with less text than this are never split.
static constexpr size_t LAYOUT_MIN_WORDS_TO_SPLIT = 12;

static constexpr size_t LAYOUT_MAX_BANDS = 8;

// A fallback edge must recur on three words; the affected paper pages have
// hundreds of aligned body edges, while figure/table edges are shorter runs.
static constexpr size_t LAYOUT_MIN_GUTTER_EDGE_SUPPORT = 3;

// A fallback gutter needs 20 words on each side; the paper has hundreds per
// body column, while the markdown fixture's right-side table has only ten.
static constexpr size_t LAYOUT_MIN_GUTTER_SIDE_WORDS = 20;

// Poppler's repeated column edges vary by less than 1.5pt in the measured
// paper, so this tolerance ignores that jitter without merging adjacent cells.
static constexpr double LAYOUT_GUTTER_EDGE_TOLERANCE = 1.5;

// A fallback gutter may be crossed only by lines that carry little of the page's text:
// at most this fraction of all words may sit on a line the corridor crosses. Figure
// labels and titles crossing a real gutter are a handful of words per line, whereas
// full-width prose above or beside a figure or table is most of the page's words, and
// cutting there would slice each of those lines in two. Each side also needs this many
// lines of its own.
static constexpr double LAYOUT_GUTTER_MAX_CROSSING_WORD_RATIO = 0.2;

static constexpr size_t LAYOUT_MIN_GUTTER_SIDE_LINES = 8;

// A full-width figure and its caption over two columns put more than that on crossing
// lines: 21%, 22% and 35% of the words on pages 11, 6 and 10 of arXiv 2610.39302, which
// the limit above read as one column, fusing the columns line by line. So does a
// single-column page holding a two-column table — the DuckDB documentation's
// Function | Description tables cross 20-50% too — and cutting that one reads every
// name before every description. Up to this ceiling, a corridor is accepted only when
// what it separates looks like reading columns rather than table columns.
static constexpr double LAYOUT_GUTTER_MAX_CROSSING_WORD_RATIO_FOR_COLUMNS = 0.5;

// Reading columns are set to one width: the narrower side is at least this fraction of
// the wider (0.94-0.99 on the arXiv pages above). A table's cell boundary falls wherever
// its content puts it (median 0.42 over the 155 documentation and blog pages it split).
static constexpr double LAYOUT_COLUMN_MIN_WIDTH_RATIO = 0.8;

// ...and hold prose: the median line on the sparser side carries at least this many
// words (6-9 on the arXiv pages; table cells and code carry 1-4 on every page above
// that passes the width test).
static constexpr double LAYOUT_COLUMN_MIN_MEDIAN_WORDS = 5.0;

// ...and are both filled: the side with fewer lines has at least this fraction of the
// other's (0.87-0.98 on the arXiv pages, 0.43 on a two-column page with a figure's space
// left blank on one side). A wide table split down the middle beside code
// fills one side only: DuckDB blog page 603 has 10 table rows on the right against 41
// lines on the left, and passes the two tests above because its cells are word-dense.
static constexpr double LAYOUT_COLUMN_MIN_LINE_RATIO = 0.4;

// ...and are both words: on the side with fewer, at least this fraction of the words are
// alphabetic (LayoutIsAlphabeticWord). Prose columns score 0.80-0.96 (arXiv pages 6, 10
// and 11, a two-column job description in a school-district loss-run exhibit). A carrier
// loss-run table split between its policy and date cells and its dollar amounts passes
// the three tests above, with six cells a row on both halves of the full table, but
// scores 0.25 at most: cells like `08/15/2024`, `D350147` and `$217,183` are not words.
static constexpr double LAYOUT_COLUMN_MIN_ALPHABETIC_RATIO = 0.5;

// A word of letters, with hyphens or apostrophes inside it and punctuation at its
// edges, as prose is made of. Any byte of a multi-byte UTF-8 sequence counts as a
// letter, so accented and non-Latin words count; digits, `$`, `/` and `_` do not.
bool LayoutIsAlphabeticWord(const string &text) {
	static const char *edge_punctuation = ".,;:()[]{}\"!?*";
	size_t begin = 0;
	size_t end = text.size();
	while (begin < end && strchr(edge_punctuation, text[begin]) != nullptr) {
		begin++;
	}
	while (end > begin && strchr(edge_punctuation, text[end - 1]) != nullptr) {
		end--;
	}
	if (begin == end) {
		return false;
	}
	for (size_t i = begin; i < end; i++) {
		const auto c = static_cast<unsigned char>(text[i]);
		const bool letter = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c >= 0x80;
		if (!letter && c != '-' && c != '\'') {
			return false;
		}
	}
	return true;
}

// Whether the character at `at` is of a script that puts no space between words: Chinese,
// Japanese, Thai and Lao, with their punctuation. Korean has spaces.
static bool LayoutIsUnspaced(const string &text, size_t at) {
	const auto byte = [&](size_t i) {
		return at + i < text.size() ? static_cast<unsigned char>(text[at + i]) : 0;
	};
	const bool is_east_asian = byte(0) >= 0xE3 && byte(0) <= 0xE9;
	const bool is_thai_or_lao = byte(0) == 0xE0 && byte(1) >= 0xB8 && byte(1) <= 0xBB;
	const bool is_wide = byte(0) == 0xEF && (byte(1) == 0xBC || byte(1) == 0xBD);
	const bool is_rare = byte(0) == 0xF0 && byte(1) >= 0xA0 && byte(1) <= 0xB3;
	return is_east_asian || is_thai_or_lao || is_wide || is_rare;
}

size_t LayoutWordsIn(const string &text) {
	size_t unspaced = 0;
	for (size_t i = 0; i < text.size(); i++) {
		unspaced += LayoutIsUnspaced(text, i);
	}
	return MaxValue<size_t>(1, unspaced / 2);
}

bool LayoutLinesNeedSpace(const string &line_end, const string &next) {
	size_t last = line_end.size();
	while (last > 0 && (static_cast<unsigned char>(line_end[--last]) & 0xC0) == 0x80) {
	}
	return !LayoutIsUnspaced(line_end, last) || !LayoutIsUnspaced(next, 0);
}

// Words set this much larger than the body font are display type — titles and
// banners, which routinely straddle a gutter. They get no vote on where the
// gutters are, but they are still placed in a band afterwards.
static constexpr double LAYOUT_DISPLAY_FONT_RATIO = 1.6;

static double LayoutMedianCharWidth(const std::vector<LayoutWord> &words) {
	std::vector<double> widths;
	widths.reserve(words.size());
	for (const auto &w : words) {
		if (!w.text.empty() && w.x1 > w.x0) {
			widths.push_back((w.x1 - w.x0) / static_cast<double>(Utf8CodepointCount(w.text)));
		}
	}
	return Median(std::move(widths));
}

static bool LayoutEvenWidths(std::initializer_list<double> widths) {
	return std::min(widths) >= LAYOUT_COLUMN_MIN_WIDTH_RATIO * std::max(widths);
}

// A few words may be drawn out of turn, such as a page number.
static constexpr double LAYOUT_DRAWN_COLUMN_MAX_STRAY_RATIO = 0.05;

// Whether a page draws nearly all of its left side before its right side, as it does with
// columns of text and not with the rows of a table. The last page of a paper has a full
// left column and a few lines in the right one, which only this tells from other pages.
static bool LayoutDrawnOneByOne(const std::vector<int> &left, std::vector<int> &right) {
	if (left.empty() || right.empty() || *std::min_element(left.begin(), left.end()) < 0) {
		return false;
	}
	const auto strays = static_cast<size_t>(LAYOUT_DRAWN_COLUMN_MAX_STRAY_RATIO * static_cast<double>(right.size()));
	std::nth_element(right.begin(), right.begin() + static_cast<std::ptrdiff_t>(strays), right.end());
	const int start = right[strays];
	const auto after = std::count_if(left.begin(), left.end(), [&](int at) { return at > start; });
	return static_cast<double>(after) <= LAYOUT_DRAWN_COLUMN_MAX_STRAY_RATIO * static_cast<double>(left.size());
}

// Keep the existing page-wide candidates first; the vertical-run fallback below
// is only needed when spanning content makes those candidates unusable.
static std::vector<std::pair<double, double>> LayoutGutters(const std::vector<LayoutWord> &words, double min_width) {
	std::vector<std::pair<double, double>> spans;
	spans.reserve(words.size());
	for (const auto &w : words) {
		spans.emplace_back(w.x0, w.x1);
	}
	std::sort(spans.begin(), spans.end());
	std::vector<std::pair<double, double>> gutters;
	if (spans.empty()) {
		return gutters;
	}
	double run_max = spans.front().second;
	for (size_t i = 1; i < spans.size(); i++) {
		if (spans[i].first - run_max >= min_width) {
			gutters.emplace_back(run_max, spans[i].first);
		}
		run_max = MaxValue<double>(run_max, spans[i].second);
	}
	return gutters;
}

// Find edge pairs whose corridor stays clear across the longest vertical run.
// A spanning word blocks only its own y-range rather than the whole page.
static std::vector<std::pair<double, double>> LayoutGuttersByVerticalRun(const std::vector<LayoutWord> &words,
                                                                         double min_width, double narrow_width,
                                                                         double narrowest_width, double page_left,
                                                                         double page_right, double min_band,
                                                                         bool only_prose = false) {
	struct EdgeCluster {
		double position;
		size_t count;
		double only_before; // the start of the column that it is the edge to, 0 for any
	};
	const double edge_tol = LAYOUT_GUTTER_EDGE_TOLERANCE;
	auto cluster_edges = [&](bool right_edges) {
		std::vector<double> positions;
		positions.reserve(words.size());
		for (const auto &word : words) {
			positions.push_back(right_edges ? word.x1 : word.x0);
		}
		std::sort(positions.begin(), positions.end());
		std::vector<EdgeCluster> clusters;
		for (double position : positions) {
			if (clusters.empty() || position - clusters.back().position > edge_tol) {
				clusters.push_back({position, 1, 0.0});
			} else {
				clusters.back().position =
				    (clusters.back().position * static_cast<double>(clusters.back().count) + position) /
				    static_cast<double>(clusters.back().count + 1);
				clusters.back().count++;
			}
		}
		return clusters;
	};
	auto left_edges = cluster_edges(true);
	auto right_edges = cluster_edges(false);
	struct Candidate {
		double first = 0.0;
		double second = 0.0;
		size_t side_lines = 0;     // lines that sit wholly on one side of the corridor
		bool parts_prose = false;  // both sides hold lines of prose, about as many
		bool stands_alone = false; // good evidence without a second gutter
	};
	std::vector<Candidate> candidates;
	// Lines are grouped without regard to columns, so a line of two-column text is
	// one line with words on both sides of the corridor.
	std::vector<int32_t> no_bands(words.size(), 0);
	const auto line_of = LayoutLineIds(words, no_bands);
	int32_t n_lines = 0;
	for (int32_t l : line_of) {
		n_lines = MaxValue<int32_t>(n_lines, l);
	}
	std::vector<size_t> words_on_line(static_cast<size_t>(n_lines) + 1, 0);
	size_t all_words = 0;
	struct PlacedWord {
		double x0;
		double x1;
		size_t line;
		size_t count;      // LayoutWordsIn
		size_t alphabetic; // as many, or 0
		int drawn_at;
	};
	std::vector<PlacedWord> placed;
	placed.reserve(words.size());
	for (size_t i = 0; i < words.size(); i++) {
		const size_t count = LayoutWordsIn(words[i].text);
		placed.push_back({words[i].x0, words[i].x1, static_cast<size_t>(line_of[i]), count,
		                  LayoutIsAlphabeticWord(words[i].text) ? count : 0, words[i].drawn_at});
		words_on_line[static_cast<size_t>(line_of[i])] += count;
		all_words += count;
	}
	std::vector<PlacedWord> in_lines = placed;
	std::sort(in_lines.begin(), in_lines.end(), [](const PlacedWord &a, const PlacedWord &b) {
		return a.line != b.line ? a.line < b.line : a.x0 < b.x0;
	});
	std::vector<double> word_gaps;
	for (size_t i = 1; i < in_lines.size(); i++) {
		if (in_lines[i].line == in_lines[i - 1].line) {
			word_gaps.push_back(in_lines[i].x0 - in_lines[i - 1].x1);
		}
	}
	const double wide_for_words = LAYOUT_NARROW_GUTTER_MIN_WORD_GAPS * Median(std::move(word_gaps));
	narrow_width = MinValue(min_width, MaxValue(narrow_width, wide_for_words));
	narrowest_width = MinValue(min_width, MaxValue(narrowest_width, wide_for_words));
	struct LineSides {
		size_t left_words;
		size_t right_words;
		size_t left_alphabetic;
		size_t right_alphabetic;
		bool crosses;
	};
	std::vector<PlacedWord> by_start = placed;
	std::sort(by_start.begin(), by_start.end(), [](const PlacedWord &a, const PlacedWord &b) { return a.x0 < b.x0; });
	std::vector<const PlacedWord *> not_left;
	std::vector<LineSides> sides(words_on_line.size());
	std::vector<int> left_drawn, right_drawn;
	std::vector<double> left_line_words, right_line_words;
	auto words_left_of = [&](double x) {
		size_t count = 0;
		for (const auto &word : placed) {
			count += word.x1 <= x ? word.count : 0;
		}
		return count;
	};
	auto words_right_of = [&](double x) {
		size_t count = 0;
		for (const auto &word : placed) {
			count += word.x0 >= x ? word.count : 0;
		}
		return count;
	};
	right_edges.erase(std::remove_if(right_edges.begin(), right_edges.end(),
	                                 [&](const EdgeCluster &right) {
		                                 return right.count < LAYOUT_MIN_GUTTER_EDGE_SUPPORT ||
		                                        words_right_of(right.position - edge_tol) <
		                                            LAYOUT_MIN_GUTTER_SIDE_WORDS;
	                                 }),
	                  right_edges.end());
	// The lines of a column may end wherever the words do. Then its longest line is its edge, the
	// last one that ends before a column whose lines do start at one place.
	for (size_t r = 0; r < right_edges.size(); r++) {
		const double start = right_edges[r].position;
		if (right_edges[r].count < LAYOUT_MIN_GUTTER_SIDE_LINES) {
			continue;
		}
		double reach = page_left;
		for (size_t i = 0; i < in_lines.size(); i++) {
			const bool ends_line = i + 1 == in_lines.size() || in_lines[i + 1].line != in_lines[i].line;
			if (in_lines[i].x1 <= start - narrowest_width &&
			    (ends_line || std::fabs(in_lines[i + 1].x0 - start) <= edge_tol)) {
				reach = MaxValue(reach, in_lines[i].x1);
			}
		}
		left_edges.push_back({reach, LAYOUT_MIN_GUTTER_EDGE_SUPPORT, start});
	}
	bool has_plain_gutter = false;
	for (const auto &left : left_edges) {
		const bool by_longest_line = left.only_before > 0.0;
		if (by_longest_line && has_plain_gutter) {
			break; // these come last, for a page without a column that ends at one place
		}
		if (left.count < LAYOUT_MIN_GUTTER_EDGE_SUPPORT ||
		    words_left_of(left.position + edge_tol) < LAYOUT_MIN_GUTTER_SIDE_WORDS) {
			continue;
		}
		// Going through the right edges from left to right, a word that is not on the left side
		// starts on the right one and turns into one that crosses once the edge has passed it.
		std::fill(sides.begin(), sides.end(), LineSides());
		not_left.clear();
		for (const auto &word : by_start) {
			auto &line = sides[word.line];
			if (word.x1 <= left.position + edge_tol) {
				line.left_words += word.count;
				line.left_alphabetic += word.alphabetic;
			} else {
				line.right_words += word.count;
				line.right_alphabetic += word.alphabetic;
				not_left.push_back(&word);
			}
		}
		size_t passed = 0;
		for (const auto &right : right_edges) {
			if (right.position - left.position < narrowest_width ||
			    (by_longest_line && left.only_before != right.position)) {
				continue;
			}
			const double midpoint = 0.5 * (left.position + right.position);
			if (midpoint - page_left < min_band || page_right - midpoint < min_band) {
				continue;
			}
			// A gutter has text on both sides of it, at the same heights, on most lines.
			// Blank space alone is not evidence: the empty middle of a figure is clear
			// too, and cutting there would slice every full-width prose line in two.
			for (; passed < not_left.size() && not_left[passed]->x0 < right.position - edge_tol; passed++) {
				const auto &word = *not_left[passed];
				auto &line = sides[word.line];
				line.right_words -= word.count;
				line.right_alphabetic -= word.alphabetic;
				line.crosses = true;
			}
			// The columns may fill only a part of the page, with lines across it above or below.
			size_t first_parted = sides.size(), last_parted = 0;
			for (size_t l = 1; l < sides.size(); l++) {
				if (!sides[l].crosses && sides[l].left_words > 0 && sides[l].right_words > 0) {
					first_parted = MinValue(first_parted, l);
					last_parted = l;
				}
			}
			size_t crossing_words = 0;
			size_t words_among_columns = 0, crossing_among_columns = 0;
			left_line_words.clear();
			right_line_words.clear();
			size_t left_side_words = 0;
			size_t right_side_words = 0;
			size_t left_side_alphabetic = 0;
			size_t right_side_alphabetic = 0;
			for (size_t l = 1; l < sides.size(); l++) {
				const auto &line = sides[l];
				if (l >= first_parted && l <= last_parted) {
					words_among_columns += words_on_line[l];
					crossing_among_columns += line.crosses ? words_on_line[l] : 0;
				}
				if (line.crosses) {
					crossing_words += words_on_line[l];
					continue;
				}
				if (line.left_words > 0) {
					left_line_words.push_back(static_cast<double>(line.left_words));
					left_side_words += line.left_words;
					left_side_alphabetic += line.left_alphabetic;
				}
				if (line.right_words > 0) {
					right_line_words.push_back(static_cast<double>(line.right_words));
					right_side_words += line.right_words;
					right_side_alphabetic += line.right_alphabetic;
				}
			}
			const size_t left_lines = left_line_words.size();
			const size_t right_lines = right_line_words.size();
			if (left_lines < LAYOUT_MIN_GUTTER_SIDE_LINES || right_lines < LAYOUT_MIN_GUTTER_SIDE_LINES) {
				continue;
			}
			const double crossing_ratio = static_cast<double>(crossing_words) / static_cast<double>(all_words);
			if (static_cast<double>(crossing_among_columns) >
			    LAYOUT_GUTTER_MAX_CROSSING_WORD_RATIO_FOR_COLUMNS * static_cast<double>(words_among_columns)) {
				continue;
			}
			const double left_width = midpoint - page_left;
			const double right_width = page_right - midpoint;
			const double sparser_median = MinValue<double>(Median(left_line_words), Median(right_line_words));
			const double line_ratio = static_cast<double>(MinValue<size_t>(left_lines, right_lines)) /
			                          static_cast<double>(MaxValue<size_t>(left_lines, right_lines));
			// Both sides hold at least LAYOUT_MIN_GUTTER_SIDE_LINES lines of words here.
			const double alphabetic_ratio =
			    MinValue<double>(static_cast<double>(left_side_alphabetic) / static_cast<double>(left_side_words),
			                     static_cast<double>(right_side_alphabetic) / static_cast<double>(right_side_words));
			Candidate candidate;
			candidate.first = left.position;
			candidate.second = right.position;
			candidate.side_lines = left_lines + right_lines;
			left_drawn.clear();
			right_drawn.clear();
			for (const auto &word : placed) {
				if (word.x1 <= left.position + edge_tol) {
					left_drawn.push_back(word.drawn_at);
				} else if (word.x0 >= right.position - edge_tol) {
					right_drawn.push_back(word.drawn_at);
				}
			}
			const bool one_by_one = LayoutDrawnOneByOne(left_drawn, right_drawn);
			candidate.parts_prose = sparser_median >= LAYOUT_COLUMN_MIN_MEDIAN_WORDS &&
			                        (line_ratio >= LAYOUT_COLUMN_MIN_LINE_RATIO || one_by_one) &&
			                        alphabetic_ratio >= LAYOUT_COLUMN_MIN_ALPHABETIC_RATIO;
			const bool is_plain =
			    crossing_ratio <= LAYOUT_GUTTER_MAX_CROSSING_WORD_RATIO && right.position - left.position >= min_width;
			candidate.stands_alone =
			    is_plain || (candidate.parts_prose && (one_by_one || LayoutEvenWidths({left_width, right_width})));
			has_plain_gutter = has_plain_gutter || (candidate.stands_alone && !by_longest_line);
			if (candidate.parts_prose || (candidate.stands_alone && !only_prose && !by_longest_line)) {
				candidates.push_back(candidate);
			}
		}
	}
	const auto is_wide = [&](const Candidate &candidate) {
		return candidate.second - candidate.first >= narrow_width;
	};
	if (std::any_of(candidates.begin(), candidates.end(), is_wide)) {
		candidates.erase(std::remove_if(candidates.begin(), candidates.end(), std::not_fn(is_wide)), candidates.end());
	}
	// Three columns of one width have two gutters, neither of which splits the page evenly.
	std::pair<const Candidate *, const Candidate *> three_columns;
	size_t three_columns_lines = 0;
	for (const auto &a : candidates) {
		for (const auto &b : candidates) {
			const double a_middle = 0.5 * (a.first + a.second), b_middle = 0.5 * (b.first + b.second);
			if (a.parts_prose && b.parts_prose && a.side_lines + b.side_lines > three_columns_lines &&
			    a.second < b.first &&
			    LayoutEvenWidths({a_middle - page_left, b_middle - a_middle, page_right - b_middle})) {
				three_columns = {&a, &b};
				three_columns_lines = a.side_lines + b.side_lines;
			}
		}
	}
	// The sides of a gutter were tested above, and each held two of the columns.
	size_t middle_words = 0, middle_alphabetic = 0;
	for (const auto &word : placed) {
		if (three_columns_lines > 0 && word.x0 >= three_columns.first->second - edge_tol &&
		    word.x1 <= three_columns.second->first + edge_tol) {
			middle_words += word.count;
			middle_alphabetic += word.alphabetic;
		}
	}
	if (middle_words >= LAYOUT_MIN_GUTTER_SIDE_WORDS &&
	    static_cast<double>(middle_alphabetic) >=
	        LAYOUT_COLUMN_MIN_ALPHABETIC_RATIO * static_cast<double>(middle_words)) {
		return {{three_columns.first->first, three_columns.first->second},
		        {three_columns.second->first, three_columns.second->second}};
	}
	candidates.erase(std::remove_if(candidates.begin(), candidates.end(),
	                                [](const Candidate &candidate) { return !candidate.stands_alone; }),
	                 candidates.end());
	if (candidates.empty()) {
		return {};
	}
	Candidate best = candidates.front();
	for (const auto &candidate : candidates) {
		if (candidate.side_lines > best.side_lines || (candidate.side_lines == best.side_lines &&
		                                               candidate.second - candidate.first > best.second - best.first)) {
			best = candidate;
		}
	}
	return {{best.first, best.second}};
}

// Two short-lined columns, such as an index or a list of symbols, are told from a table
// by the order they were drawn in: a page draws all of one column before the next, and a
// table row by row.
static constexpr double LAYOUT_DRAWN_COLUMN_MIN_MEDIAN_WORDS = 3.0;

static std::vector<std::pair<double, double>>
LayoutGutterByDrawingOrder(std::vector<LayoutWord> words, double min_width, double page_left, double page_right) {
	if (std::any_of(words.begin(), words.end(), [](const LayoutWord &word) { return word.drawn_at < 0; })) {
		return {};
	}
	std::sort(words.begin(), words.end(), [](const LayoutWord &a, const LayoutWord &b) { return a.x0 < b.x0; });
	std::vector<int32_t> no_bands(words.size(), 0);
	const auto line_of = LayoutLineIds(words, no_bands);
	auto is_column = [&](size_t begin, size_t end) {
		std::map<int32_t, double> words_on_line;
		size_t alphabetic = 0;
		for (size_t i = begin; i < end; i++) {
			words_on_line[line_of[i]] += static_cast<double>(LayoutWordsIn(words[i].text));
			alphabetic += LayoutIsAlphabeticWord(words[i].text);
		}
		std::vector<double> counts;
		for (const auto &line : words_on_line) {
			counts.push_back(line.second);
		}
		return counts.size() >= LAYOUT_MIN_GUTTER_SIDE_LINES &&
		       static_cast<double>(alphabetic) >=
		           LAYOUT_COLUMN_MIN_ALPHABETIC_RATIO * static_cast<double>(end - begin) &&
		       Median(std::move(counts)) >= LAYOUT_DRAWN_COLUMN_MIN_MEDIAN_WORDS;
	};
	std::vector<int> drawn_at;
	for (const auto &word : words) {
		drawn_at.push_back(word.drawn_at);
	}
	std::sort(drawn_at.begin(), drawn_at.end());
	double reach = words.front().x1;
	for (size_t i = 1; i < words.size(); i++) {
		const double start = words[i].x0, middle = 0.5 * (reach + start);
		if (start - reach >= min_width && i >= LAYOUT_MIN_GUTTER_SIDE_WORDS &&
		    words.size() - i >= LAYOUT_MIN_GUTTER_SIDE_WORDS &&
		    LayoutEvenWidths({middle - page_left, page_right - middle})) {
			const auto strays = static_cast<double>(
			    std::count_if(words.begin(), words.begin() + static_cast<std::ptrdiff_t>(i),
			                  [&](const LayoutWord &word) { return word.drawn_at >= drawn_at[i]; }));
			if (strays <= LAYOUT_DRAWN_COLUMN_MAX_STRAY_RATIO * static_cast<double>(words.size()) && is_column(0, i) &&
			    is_column(i, words.size())) {
				return {{reach, start}};
			}
		}
		reach = MaxValue(reach, words[i].x1);
	}
	return {};
}

// Lines of a scan are level when their middles differ by less than this fraction of their height.
static constexpr double LAYOUT_LEVEL_MAX_OFFSET_RATIO = 0.25;

// Whether the lines on both sides of a gutter are set on the same lines of the page, which is
// what makes them the rows of a table. Columns are set by themselves: where their lines stand
// apart differently, some are level by chance, but others fall between the lines beside them or
// halfway across. In a table a line has its other half level with it, or, like a title or an
// address, stands above or below all of the rows and beside nothing.
static bool LayoutRowsAreLevel(const std::vector<LayoutWord> &words, double middle) {
	struct Line {
		double y0, y1;
		bool is_right;
		bool is_full = false;
	};
	std::vector<Line> lines;
	for (const bool is_right : {false, true}) {
		std::vector<LayoutWord> side;
		for (const auto &word : words) {
			if ((word.x0 > middle) == is_right) {
				side.push_back(word);
			}
		}
		std::vector<int32_t> no_bands(side.size(), 0);
		const auto line_of = LayoutLineIds(side, no_bands);
		std::map<int32_t, std::pair<std::vector<double>, std::vector<double>>> edges;
		for (size_t i = 0; i < side.size(); i++) {
			edges[line_of[i]].first.push_back(side[i].y0);
			edges[line_of[i]].second.push_back(side[i].y1);
		}
		for (auto &line : edges) {
			lines.push_back({Median(std::move(line.second.first)), Median(std::move(line.second.second)), is_right});
		}
	}
	size_t astride = 0;
	double first = 0, last = 0;
	bool any = false;
	for (auto &line : lines) {
		bool touches = false;
		for (const auto &other : lines) {
			if (other.is_right == line.is_right || other.y1 <= line.y0 || other.y0 >= line.y1) {
				continue;
			}
			touches = true;
			const double height = MaxValue(line.y1 - line.y0, other.y1 - other.y0);
			const double offset = 0.5 * std::fabs(line.y0 + line.y1 - other.y0 - other.y1);
			line.is_full = line.is_full || offset <= LAYOUT_LEVEL_MAX_OFFSET_RATIO * height;
		}
		astride += touches && !line.is_full;
		if (line.is_full) {
			const double at = 0.5 * (line.y0 + line.y1);
			first = any ? MinValue(first, at) : at;
			last = any ? MaxValue(last, at) : at;
			any = true;
		}
	}
	size_t full = 0, between = 0;
	for (const auto &line : lines) {
		const double at = 0.5 * (line.y0 + line.y1);
		full += line.is_full;
		between += !line.is_full && at > first && at < last;
	}
	// One line in ten may be out of step: a stamp, or a mark that was read as a word.
	return any && 10 * (astride + between) <= full;
}

// Whether the two sides of a gutter are the halves of rows, such as the names and the
// amounts of an invoice, and not columns of text: the page draws them row by row, and at
// least one side holds no lines of prose; with `only_values`, amounts start most lines on the
// right.
static bool LayoutPartsRows(const std::vector<LayoutWord> &words, const std::pair<double, double> &gutter,
                            bool only_values) {
	struct Row {
		size_t left = 0;
		size_t right = 0;
		const LayoutWord *value = nullptr; // the first word on the right
	};
	const double middle = 0.5 * (gutter.first + gutter.second);
	std::vector<int32_t> no_bands(words.size(), 0);
	const auto line_of = LayoutLineIds(words, no_bands);
	// Without the drawing order, on a scan, the rows are known by standing side by side. The
	// lines across the gutter, which may be prose above or below the table, say nothing then.
	const bool order_known =
	    std::all_of(words.begin(), words.end(), [](const LayoutWord &word) { return word.drawn_at >= 0; });
	std::set<int32_t> crossing;
	if (!order_known) {
		std::map<int32_t, std::pair<double, double>> gap;
		for (size_t i = 0; i < words.size(); i++) {
			auto &sides = gap.emplace(line_of[i], std::make_pair(gutter.first, gutter.second)).first->second;
			if (words[i].x0 > middle) {
				sides.second = MinValue(sides.second, words[i].x0);
			} else {
				sides.first = MaxValue(sides.first, words[i].x1);
			}
		}
		for (const auto &line : gap) {
			if (line.second.second - line.second.first < 0.5 * (gutter.second - gutter.first)) {
				crossing.insert(line.first);
			}
		}
	}
	std::map<int32_t, Row> rows;
	std::vector<std::pair<int, bool>> drawn; // and whether on the right side
	size_t alphabetic[2] = {0, 0}, total[2] = {0, 0};
	for (size_t i = 0; i < words.size(); i++) {
		if (crossing.count(line_of[i])) {
			continue;
		}
		const bool is_right = words[i].x0 > middle;
		const size_t count = LayoutWordsIn(words[i].text);
		auto &row = rows[line_of[i]];
		(is_right ? row.right : row.left) += count;
		if (is_right && (!row.value || words[i].x0 < row.value->x0)) {
			row.value = &words[i];
		}
		total[is_right] += count;
		alphabetic[is_right] += LayoutIsAlphabeticWord(words[i].text) ? count : 0;
		drawn.emplace_back(words[i].drawn_at, is_right);
	}
	std::sort(drawn.begin(), drawn.end());
	size_t changes = 0;
	for (size_t i = 1; i < drawn.size(); i++) {
		changes += drawn[i].second != drawn[i - 1].second;
	}
	size_t full_rows = 0, values = 0;
	std::vector<double> lines[2];
	for (const auto &row : rows) {
		const auto first = row.second.value && !row.second.value->text.empty()
		                       ? static_cast<unsigned char>(row.second.value->text[0])
		                       : 'a';
		values += first < 0x80 && !isalpha(first);
		full_rows += row.second.left > 0 && row.second.right > 0;
		if (row.second.left > 0) {
			lines[0].push_back(static_cast<double>(row.second.left));
		}
		if (row.second.right > 0) {
			lines[1].push_back(static_cast<double>(row.second.right));
		}
	}
	const size_t shorter_side = MinValue(lines[0].size(), lines[1].size());
	bool prose[2], has_values = false;
	for (const int side : {0, 1}) {
		has_values = has_values || static_cast<double>(alphabetic[side]) <
		                               LAYOUT_COLUMN_MIN_ALPHABETIC_RATIO * static_cast<double>(total[side]);
		prose[side] = Median(std::move(lines[side])) >= LAYOUT_COLUMN_MIN_MEDIAN_WORDS &&
		              static_cast<double>(alphabetic[side]) >=
		                  LAYOUT_COLUMN_MIN_ALPHABETIC_RATIO * static_cast<double>(total[side]);
	}
	const bool is_prose = prose[0] && prose[1];
	// A scan can also have a word such as "Paid" before the values of each line, and lines beside
	// nothing: the title, the address and the references of an invoice. Then neither side may
	// read like prose, and all lines have to stand level.
	const bool level =
	    !order_known && 2 * alphabetic[1] < total[1] && !prose[0] && !prose[1] && LayoutRowsAreLevel(words, middle);
	if (only_values && 2 * values <= full_rows && !level) {
		return false;
	}
	if (!order_known) {
		return full_rows >= 3 && 10 * full_rows >= (level ? 5 : 8) * shorter_side && has_values && !is_prose;
	}
	return full_rows >= 3 && changes + 1 >= 2 * full_rows && !is_prose;
}

int LayoutPageRotation(const std::vector<LayoutWord> &words) {
	const int rotation = words.empty() ? 0 : words.front().rotation & 3;
	for (const auto &w : words) {
		if ((w.rotation & 3) != rotation) {
			return 0;
		}
	}
	return rotation;
}

std::vector<LayoutWord> LayoutToReadingCoords(const std::vector<LayoutWord> &words, int rotation) {
	std::vector<LayoutWord> reading = words;
	for (auto &w : reading) {
		const double x0 = w.x0, y0 = w.y0, x1 = w.x1, y1 = w.y1;
		switch (rotation) {
		case 1: // quarter turn: columns separate in y, lines stack in -x
			w.x0 = y0;
			w.x1 = y1;
			w.y0 = -x1;
			w.y1 = -x0;
			break;
		case 2: // upside down: both axes mirror
			w.x0 = -x1;
			w.x1 = -x0;
			w.y0 = -y1;
			w.y1 = -y0;
			break;
		default: // 270: columns separate in -y, lines stack in x
			w.x0 = -y1;
			w.x1 = -y0;
			w.y0 = x0;
			w.y1 = x1;
			break;
		}
		w.rotation = 0;
	}
	return reading;
}

std::vector<int32_t> LayoutColumnBands(const std::vector<LayoutWord> &words, double page_width, double page_height,
                                       std::vector<std::pair<double, double>> *accepted_gutters) {
	std::vector<int32_t> band_of(words.size(), 0);
	if (accepted_gutters) {
		accepted_gutters->clear();
	}
	if (words.size() < LAYOUT_MIN_WORDS_TO_SPLIT || page_width <= 0.0) {
		return band_of;
	}
	const int rotation = LayoutPageRotation(words);
	if (rotation != 0) {
		std::vector<LayoutWord> reading = LayoutToReadingCoords(words, rotation);
		// The recursive analysis runs in reading coordinates, so its band
		// floor needs the reading width: the display height on a quarter
		// turn (the page is that wide in the reading frame), the display
		// width upside down (same dimensions either way). Without this the
		// floor is 12% of the display width and the split decision flips
		// with the page's rotation.
		double reading_width = page_width;
		if (page_height > 0.0 && (rotation == 1 || rotation == 3)) {
			reading_width = page_height;
		}
		return LayoutColumnBands(reading, reading_width, 0.0, nullptr);
	}
	std::vector<double> sizes;
	for (const auto &w : words) {
		if (w.font_size > 0.0) {
			sizes.push_back(w.font_size);
		}
	}
	const double body = Median(std::move(sizes));
	std::vector<LayoutWord> body_words;
	body_words.reserve(words.size());
	for (const auto &w : words) {
		// Turned text (a margin stamp, an axis label) is not body text either: its box
		// runs across lines, so it would join lines that never meet in the fallback's
		// page-wide grouping and inflate the words a corridor appears to cross.
		if (w.rotation == 0 && !w.is_table &&
		    (body <= 0.0 || w.font_size <= 0.0 || w.font_size <= LAYOUT_DISPLAY_FONT_RATIO * body)) {
			body_words.push_back(w);
		}
	}
	if (body_words.size() < LAYOUT_MIN_WORDS_TO_SPLIT) {
		return band_of;
	}
	const double char_width = LayoutMedianCharWidth(body_words);
	const double min_gutter = MaxValue<double>(LAYOUT_GUTTER_MIN_CHARS * char_width, 1.0);
	const double narrow_gutter = MaxValue<double>(LAYOUT_NARROW_GUTTER_MIN_CHARS * char_width, 1.0);
	double left = body_words.front().x0;
	double right = body_words.front().x1;
	for (const auto &w : body_words) {
		left = MinValue<double>(left, w.x0);
		right = MaxValue<double>(right, w.x1);
	}
	// Corridors of the same width are one phenomenon — a table's cell pitch, or
	// the gutters of an N-column layout — so they are accepted or rejected as a
	// class. Judging them one at a time does not work: three of the DuckDB
	// calendar's seven 20.6pt cell gaps sit far enough apart to pass the
	// band-width test individually, which chops its date grid into four columns.
	const double width_tol = MaxValue<double>(1.5, 0.25 * char_width);
	const double min_band =
	    MaxValue<double>(LAYOUT_BAND_MIN_WIDTH_RATIO * page_width, LAYOUT_BAND_MIN_CHARS * char_width);
	auto choose_gutters = [&](const std::vector<std::pair<double, double>> &candidates) {
		std::vector<double> class_width; // representative width per class
		std::vector<std::vector<std::pair<double, double>>> class_gutters;
		for (const auto &g : candidates) {
			const double w = g.second - g.first;
			size_t at = class_width.size();
			for (size_t i = 0; i < class_width.size(); i++) {
				if (std::fabs(class_width[i] - w) <= width_tol) {
					at = i;
					break;
				}
			}
			if (at == class_width.size()) {
				class_width.push_back(w);
				class_gutters.emplace_back();
			}
			class_gutters[at].push_back(g);
		}
		std::vector<std::pair<double, double>> gutters;
		std::vector<size_t> by_width(class_width.size());
		for (size_t i = 0; i < by_width.size(); i++) {
			by_width[i] = i;
		}
		std::sort(by_width.begin(), by_width.end(),
		          [&](size_t a, size_t b) { return class_width[a] > class_width[b]; });

		// Widest class first, and take a class only while every column it leaves
		// behind is still wide enough to be a column rather than a cell.
		for (size_t ci : by_width) {
			const auto &members = class_gutters[ci];
			if (gutters.size() + members.size() + 1 > LAYOUT_MAX_BANDS) {
				continue;
			}
			auto trial = gutters;
			trial.insert(trial.end(), members.begin(), members.end());
			std::sort(trial.begin(), trial.end(),
			          [](const std::pair<double, double> &a, const std::pair<double, double> &b) {
				          return 0.5 * (a.first + a.second) < 0.5 * (b.first + b.second);
			          });
			bool ok = true;
			double prev = left;
			for (const auto &g : trial) {
				double c = 0.5 * (g.first + g.second);
				if (c - prev < min_band) {
					ok = false;
					break;
				}
				prev = c;
			}
			if (ok && right - prev >= min_band) {
				gutters = std::move(trial);
			}
		}
		return gutters;
	};

	// A page-wide sweep can leave only figure/table corridors. Retry with the
	// longest line-spanning runs before concluding that the page is one column.
	auto between_columns = [&](std::vector<std::pair<double, double>> found, bool only_values) {
		found.erase(std::remove_if(found.begin(), found.end(),
		                           [&](const std::pair<double, double> &gutter) {
			                           return LayoutPartsRows(body_words, gutter, only_values);
		                           }),
		            found.end());
		return found;
	};
	auto gutters = choose_gutters(between_columns(LayoutGutters(body_words, min_gutter), false));
	if (gutters.empty()) {
		gutters = choose_gutters(between_columns(
		    LayoutGuttersByVerticalRun(body_words, min_gutter, narrow_gutter,
		                               LAYOUT_NARROWEST_GUTTER_MIN_CHARS * char_width, left, right, min_band),
		    true));
	}
	if (gutters.empty()) {
		gutters = LayoutGutterByDrawingOrder(body_words, char_width, left, right);
	}
	if (gutters.empty()) {
		return band_of;
	}
	// The part beside a wide gutter can be columns itself, set closer together, such as an
	// article next to a box of figures.
	if (gutters.size() == 1) {
		std::vector<LayoutWord> parts[2];
		for (const auto &word : body_words) {
			parts[0.5 * (word.x0 + word.x1) > 0.5 * (gutters[0].first + gutters[0].second)].push_back(word);
		}
		const std::pair<double, double> sides[2] = {{left, gutters[0].first}, {gutters[0].second, right}};
		std::vector<std::pair<double, double>> nested;
		for (const int side : {0, 1}) {
			if (sides[side].second - sides[side].first >= 2.0 * min_band &&
			    parts[side].size() >= 2 * LAYOUT_MIN_GUTTER_SIDE_WORDS) {
				auto found = LayoutGuttersByVerticalRun(
				    parts[side], min_gutter, narrow_gutter, LAYOUT_NARROWEST_GUTTER_MIN_CHARS * char_width,
				    sides[side].first, sides[side].second, min_band, /*only_prose=*/true);
				nested.insert(nested.end(), found.begin(), found.end());
			}
		}
		gutters.insert(gutters.end(), nested.begin(), nested.end());
		std::sort(gutters.begin(), gutters.end());
	}
	if (accepted_gutters) {
		*accepted_gutters = gutters;
	}
	// The first column is the right one where text runs to the left.
	const bool to_left =
	    std::count_if(words.begin(), words.end(), [](const LayoutWord &word) { return word.right_to_left; }) * 2 >
	    static_cast<std::ptrdiff_t>(words.size());
	for (size_t i = 0; i < words.size(); i++) {
		const double mid = 0.5 * (words[i].x0 + words[i].x1);
		int32_t band = 0;
		for (const auto &g : gutters) {
			double c = 0.5 * (g.first + g.second);
			if (to_left ? mid < c : mid > c) {
				band++;
			}
		}
		band_of[i] = band;
	}
	return band_of;
}

struct LineGroup {
	std::vector<size_t> members;
	int32_t band;
	double y0;
	double y1;
	bool spanning;
	bool rotated; // a line of turned text (rotation != 0)
	double x0;
	double x1;
	bool is_table = false;
	bool is_section_heading = false; // starts a new section of all columns
};

// A line set this much larger than the usual one can be a heading.
static constexpr double LAYOUT_SECTION_HEADING_MIN_RATIO = 1.15;

// A heading over all columns that is too short to reach the second one. All columns stop
// above it and start again below it, side by side, so what follows it in its own column is
// read after what stands above it in the others.
static void LayoutFindSectionHeadings(std::vector<LineGroup> &fragments) {
	std::vector<double> heights;
	for (const auto &line : fragments) {
		if (!line.rotated && !line.is_table) {
			heights.push_back(line.y1 - line.y0);
		}
	}
	const double usual = Median(std::move(heights));
	for (auto &heading : fragments) {
		const double height = heading.y1 - heading.y0;
		if (heading.rotated || heading.is_table || heading.band != 0 ||
		    height < LAYOUT_SECTION_HEADING_MIN_RATIO * usual) {
			continue;
		}
		std::map<int32_t, double> next; // the top of the first line below, by column
		bool stands_alone = true;
		bool others_above = false;
		for (const auto &line : fragments) {
			if (&line == &heading || line.rotated) {
				continue;
			}
			if (line.y0 >= heading.y1 - 0.25 * height) {
				auto first = next.emplace(line.band, line.y0).first;
				first->second = MinValue(first->second, line.y0);
			} else if (line.y1 > heading.y0 + 0.25 * height) {
				stands_alone = false;
				break;
			} else {
				others_above = others_above || line.band != heading.band;
			}
		}
		if (!stands_alone || !others_above || next.size() < 2 || next.count(heading.band) == 0) {
			continue;
		}
		heading.is_section_heading =
		    std::all_of(next.begin(), next.end(), [&](const std::pair<const int32_t, double> &top) {
			    return std::fabs(top.second - next[heading.band]) < 0.5 * usual;
		    });
	}
}

// The two parts of a line across a gutter stand no further apart than this fraction of its
// height, which is a wide word space.
static constexpr double LAYOUT_SPAN_MAX_GAP_RATIO = 0.35;

std::vector<int32_t> LayoutLineIds(std::vector<LayoutWord> words, std::vector<int32_t> &bands,
                                   const std::vector<std::pair<double, double>> &gutters,
                                   std::vector<bool> *spanning_lines) {
	std::vector<int32_t> line_of(words.size(), 0);
	if (words.empty()) {
		return line_of;
	}
	// A fully turned page groups its lines in the frame it reads in, not the
	// display frame: the bands already come from reading coordinates, but the
	// grouping below ran on the display boxes, so a quarter-turned row split
	// into one line per column while the upright page merged it
	// (pdf_text_rotated_pages.test:106). Map the words first — rotation
	// cleared, so the upright grouping applies — and the line ids still index
	// the original words, as the bands do. Mixed-rotation pages are untouched:
	// their turned words are margin stamps and axis labels, not the body.
	const int rotation = LayoutPageRotation(words);
	if (rotation != 0) {
		words = LayoutToReadingCoords(words, rotation);
	}
	std::vector<size_t> order(words.size());
	for (size_t i = 0; i < order.size(); i++) {
		order[i] = i;
	}
	std::sort(order.begin(), order.end(), [&](size_t a, size_t b) {
		if (bands[a] != bands[b]) {
			return bands[a] < bands[b];
		}
		if (words[a].y0 != words[b].y0) {
			return words[a].y0 < words[b].y0;
		}
		return words[a].x0 < words[b].x0;
	});
	// Turned text never joins an upright line. Its box runs across the lines it sits
	// beside — arXiv's vertical margin stamp is 20pt wide and 20-56pt tall beside 13pt
	// lines of the abstract — and a line grows to cover every word it takes in, so one
	// stamp word used to swallow the next three to five lines and interleave their words.
	std::vector<LineGroup> fragments;
	std::vector<size_t> turned;
	std::vector<size_t> tables;
	for (size_t idx : order) {
		const auto &w = words[idx];
		if (w.is_table) {
			tables.push_back(idx);
			continue;
		}
		if (w.rotation != 0) {
			turned.push_back(idx);
			continue;
		}
		bool joined = !fragments.empty() && bands[idx] == fragments.back().band;
		if (joined) {
			const auto &fragment = fragments.back();
			const double overlap = MinValue<double>(w.y1, fragment.y1) - MaxValue<double>(w.y0, fragment.y0);
			const double shorter = MinValue<double>(w.y1 - w.y0, fragment.y1 - fragment.y0);
			joined = shorter > 0.0 && overlap >= LAYOUT_LINE_OVERLAP_MIN_RATIO * shorter;
		}
		if (joined) {
			auto &fragment = fragments.back();
			fragment.members.push_back(idx);
			fragment.y0 = MinValue<double>(fragment.y0, w.y0);
			fragment.y1 = MaxValue<double>(fragment.y1, w.y1);
			fragment.x0 = MinValue<double>(fragment.x0, w.x0);
			fragment.x1 = MaxValue<double>(fragment.x1, w.x1);
		} else {
			fragments.push_back({{idx}, bands[idx], w.y0, w.y1, false, false, w.x0, w.x1});
		}
	}
	// A table comes after the lines to its left and before those to its right, so that it
	// does not cut the text beside it in two.
	const size_t text_fragments = fragments.size();
	for (size_t idx : tables) {
		const auto &table = words[idx];
		double y0 = table.y0;
		for (size_t i = 0; i < text_fragments; i++) {
			const auto &line = fragments[i];
			const bool beside = line.band == bands[idx] && line.y1 > table.y0 && line.y0 < table.y1;
			if (beside && line.x0 < table.x0) {
				y0 = MaxValue<double>(y0, std::nextafter(line.y0, line.y1));
			}
		}
		fragments.push_back({{idx}, bands[idx], y0, table.y1, false, false, table.x0, table.x1, true});
	}
	// A line of turned text is the same test turned with it: words of one rotation in
	// one band whose boxes overlap across the direction they are read. Upside-down
	// text (rotation 2) runs horizontally, so it groups by height like upright text;
	// quarter-turned text (1, 3) runs vertically, so it groups by column. And two
	// vertical runs that share an x but sit far apart along the reading direction
	// are two lines, not one — a rotated two-column page maps both columns onto the
	// same x — so a quarter-turned word also has to sit next to the line it joins:
	// no further along the reading direction than its own width (about one em).
	std::stable_sort(turned.begin(), turned.end(),
	                 [&](size_t a, size_t b) { return (words[a].rotation & 3) < (words[b].rotation & 3); });
	for (size_t begin = 0; begin < turned.size();) {
		std::vector<LayoutWord> upright;
		const int rotation = words[turned[begin]].rotation & 3;
		std::vector<size_t> same;
		for (; begin < turned.size() && (words[turned[begin]].rotation & 3) == rotation; begin++) {
			same.push_back(turned[begin]);
			upright.push_back(words[turned[begin]]);
		}
		upright = LayoutToReadingCoords(upright, rotation);
		std::vector<size_t> by_line(same.size());
		for (size_t i = 0; i < by_line.size(); i++) {
			by_line[i] = i;
		}
		std::sort(by_line.begin(), by_line.end(), [&](size_t a, size_t b) {
			if (bands[same[a]] != bands[same[b]]) {
				return bands[same[a]] < bands[same[b]];
			}
			return upright[a].y0 != upright[b].y0 ? upright[a].y0 < upright[b].y0 : upright[a].x0 < upright[b].x0;
		});
		for (size_t line_begin = 0; line_begin < by_line.size();) {
			double y0 = upright[by_line[line_begin]].y0, y1 = upright[by_line[line_begin]].y1;
			size_t line_end = line_begin + 1;
			for (; line_end < by_line.size(); line_end++) {
				const auto &w = upright[by_line[line_end]];
				const double shorter = MinValue<double>(w.y1 - w.y0, y1 - y0);
				if (bands[same[by_line[line_end]]] != bands[same[by_line[line_begin]]] || shorter <= 0.0 ||
				    MinValue(w.y1, y1) - MaxValue(w.y0, y0) < LAYOUT_LINE_OVERLAP_MIN_RATIO * shorter) {
					break;
				}
				y0 = MinValue(y0, w.y0);
				y1 = MaxValue(y1, w.y1);
			}
			std::sort(by_line.begin() + static_cast<std::ptrdiff_t>(line_begin),
			          by_line.begin() + static_cast<std::ptrdiff_t>(line_end),
			          [&](size_t a, size_t b) { return upright[a].x0 < upright[b].x0; });
			double reach = 0.0;
			for (size_t i = line_begin; i < line_end; i++) {
				const auto &line_word = upright[by_line[i]];
				const auto idx = same[by_line[i]];
				const auto &w = words[idx];
				if (i > line_begin && (rotation == 2 || line_word.x0 - reach <= line_word.y1 - line_word.y0)) {
					auto &fragment = fragments.back();
					fragment.members.push_back(idx);
					fragment.y0 = MinValue<double>(fragment.y0, w.y0);
					fragment.y1 = MaxValue<double>(fragment.y1, w.y1);
					fragment.x0 = MinValue<double>(fragment.x0, w.x0);
					fragment.x1 = MaxValue<double>(fragment.x1, w.x1);
					reach = MaxValue(reach, line_word.x1);
				} else {
					fragments.push_back({{idx}, bands[idx], w.y0, w.y1, false, true, w.x0, w.x1});
					reach = line_word.x1;
				}
			}
			line_begin = line_end;
		}
	}
	for (auto &fragment : fragments) {
		if (fragment.rotated) {
			continue;
		}
		for (size_t idx : fragment.members) {
			for (const auto &gutter : gutters) {
				if (words[idx].x0 < gutter.second - LAYOUT_GUTTER_EDGE_TOLERANCE &&
				    words[idx].x1 > gutter.first + LAYOUT_GUTTER_EDGE_TOLERANCE) {
					fragment.spanning = true;
					break;
				}
			}
			if (fragment.spanning) {
				break;
			}
		}
	}
	if (!gutters.empty()) {
		LayoutFindSectionHeadings(fragments);
	}
	std::vector<LineGroup> groups;
	std::vector<bool> consumed(fragments.size(), false);
	auto overlaps = [](const LineGroup &a, const LineGroup &b) {
		const double overlap = MinValue<double>(a.y1, b.y1) - MaxValue<double>(a.y0, b.y0);
		const double shorter = MinValue<double>(a.y1 - a.y0, b.y1 - b.y0);
		return shorter > 0.0 && overlap >= LAYOUT_LINE_OVERLAP_MIN_RATIO * shorter;
	};
	const double max_span_gap = MaxValue<double>(6.0, 1.5 * LayoutMedianCharWidth(words));
	auto connects = [&](const LineGroup &a, const LineGroup &b) {
		if (a.band == b.band) {
			return false;
		}
		const auto &left_group = a.x0 < b.x0 ? a : b;
		const auto &right_group = a.x0 < b.x0 ? b : a;
		double left_end = left_group.members.empty() ? 0.0 : words[left_group.members.front()].x1;
		for (size_t idx : left_group.members) {
			left_end = MaxValue<double>(left_end, words[idx].x1);
		}
		double right_start = right_group.members.empty() ? 0.0 : words[right_group.members.front()].x0;
		for (size_t idx : right_group.members) {
			right_start = MinValue<double>(right_start, words[idx].x0);
		}
		// The spaces of a title in display type are wider than those of the body.
		const double height = MinValue<double>(a.y1 - a.y0, b.y1 - b.y0);
		return right_start - left_end <= MaxValue<double>(max_span_gap, LAYOUT_SPAN_MAX_GAP_RATIO * height);
	};
	for (size_t i = 0; i < fragments.size(); i++) {
		if (consumed[i]) {
			continue;
		}
		if (fragments[i].is_section_heading) {
			groups.push_back(fragments[i]);
			groups.back().spanning = true;
			consumed[i] = true;
			continue;
		}
		bool merge = fragments[i].spanning && !fragments[i].is_table;
		if (!merge && !fragments[i].rotated && !fragments[i].is_table) {
			for (size_t j = 0; j < fragments.size(); j++) {
				if (fragments[j].spanning && !fragments[j].is_table && overlaps(fragments[i], fragments[j])) {
					merge = true;
					break;
				}
			}
		}
		LineGroup group = fragments[i];
		consumed[i] = true;
		if (merge) {
			bool changed = true;
			while (changed) {
				changed = false;
				for (size_t j = 0; j < fragments.size(); j++) {
					if (consumed[j] || fragments[j].rotated || fragments[j].is_table ||
					    !overlaps(group, fragments[j]) || !connects(group, fragments[j])) {
						continue;
					}
					group.members.insert(group.members.end(), fragments[j].members.begin(), fragments[j].members.end());
					group.y0 = MinValue<double>(group.y0, fragments[j].y0);
					group.y1 = MaxValue<double>(group.y1, fragments[j].y1);
					consumed[j] = true;
					changed = true;
				}
			}
			group.spanning = false;
			for (size_t member : group.members) {
				if (bands[member] != group.band) {
					group.spanning = true;
					break;
				}
			}
		}
		groups.push_back(std::move(group));
	}
	std::vector<size_t> spanning_groups;
	for (size_t i = 0; i < groups.size(); i++) {
		if (groups[i].spanning) {
			spanning_groups.push_back(i);
		}
	}
	std::sort(spanning_groups.begin(), spanning_groups.end(),
	          [&](size_t a, size_t b) { return groups[a].y0 < groups[b].y0; });
	// How many spanning lines come before a group: they cut the page into sections, each
	// read column by column.
	std::vector<size_t> section(groups.size(), 0);
	for (size_t i = 0; i < groups.size(); i++) {
		for (size_t span : spanning_groups) {
			section[i] += groups[span].y0 <= groups[i].y0;
		}
	}
	for (size_t rank = 0; rank < spanning_groups.size(); rank++) {
		section[spanning_groups[rank]] = rank;
	}
	std::vector<size_t> group_order(groups.size());
	for (size_t i = 0; i < group_order.size(); i++) {
		group_order[i] = i;
	}
	std::sort(group_order.begin(), group_order.end(), [&](size_t a, size_t b) {
		// Turned text is its own flow — margin stamps, axis labels, a sideways table
		// header — read after the page's upright text. Within it, lines follow the
		// direction the page turns: a quarter turn's columns run right to left (1)
		// or left to right (3), and upside-down lines run bottom to top (2).
		// Within one column the order follows the reading key.
		if (groups[a].rotated != groups[b].rotated) {
			return !groups[a].rotated;
		}
		if (groups[a].rotated) {
			if (groups[a].band != groups[b].band) {
				return groups[a].band < groups[b].band;
			}
			const int ra = words[groups[a].members.front()].rotation;
			const int rb = words[groups[b].members.front()].rotation;
			if (ra != rb) {
				return ra < rb;
			}
			if (ra == 2) {
				if (groups[a].y0 != groups[b].y0) {
					return groups[a].y0 > groups[b].y0;
				}
				return groups[a].x1 > groups[b].x1;
			}
			if (groups[a].x0 != groups[b].x0) {
				return ra == 1 ? groups[a].x0 > groups[b].x0 : groups[a].x0 < groups[b].x0;
			}
			return ra == 1 ? groups[a].y0 < groups[b].y0 : groups[a].y1 > groups[b].y1;
		}
		if (section[a] != section[b]) {
			return section[a] < section[b];
		}
		if (groups[a].spanning != groups[b].spanning) {
			return !groups[a].spanning;
		}
		if (!groups[a].spanning && groups[a].band != groups[b].band) {
			return groups[a].band < groups[b].band;
		}
		return groups[a].y0 < groups[b].y0;
	});
	for (const auto &group : groups) {
		if (!group.spanning || group.members.empty()) {
			continue;
		}
		int32_t band = bands[group.members.front()];
		for (size_t idx : group.members) {
			band = MinValue<int32_t>(band, bands[idx]);
		}
		for (size_t idx : group.members) {
			bands[idx] = band;
		}
	}
	int32_t line_no = 0;
	for (size_t group_index : group_order) {
		line_no++;
		for (size_t idx : groups[group_index].members) {
			line_of[idx] = line_no;
		}
		if (spanning_lines) {
			spanning_lines->push_back(groups[group_index].spanning);
		}
	}
	return line_of;
}

// Byte length of an end-of-line hyphen that is removed when the line continues: the
// characters that Poppler 26.05 takes for one in its 'reading' text (TextOutputDev
// isHyphenChar). Older versions know only '-'.
size_t TrailingLineHyphenBytes(const string &line) {
	static const char *const HYPHENS[] = {"-", "\xC2\xAD", "\xE2\x80\x90", "\xEF\xB9\xA3", "\xEF\xBC\x8D"};
	for (const char *hyphen : HYPHENS) {
		if (StringUtil::EndsWith(line, hyphen)) {
			return strlen(hyphen);
		}
	}
	return 0;
}

// A page that draws no space character leaves a gap where words part. Within a formula
// the gaps are smaller: up to a sixth of the font size beside an operator or a comma,
// and a hair after an index. Between words even a tightly set line keeps a fifth.
static constexpr double LAYOUT_SPACE_MIN_GAP_RATIO = 0.15;

static constexpr double LAYOUT_DOTS_MAX_GAP_RATIO = 0.25;

bool LayoutSpaceBetween(const LayoutWord &word, const LayoutWord &next) {
	if (word.rotation != next.rotation) {
		return true;
	}
	if (word.font_size <= 0.0 || next.font_size <= 0.0) {
		return LayoutLinesNeedSpace(word.text, next.text); // words of a scan, which OCR has parted
	}
	const bool leftwards = word.right_to_left || word.turned_run >= 0;
	double gap = LayoutReadingKey(next) - LayoutReadingEnd(word);
	if (leftwards) {
		gap = MaxValue(gap, LayoutReadingKey(word) - LayoutReadingEnd(next));
	}
	const double size = MaxValue(word.font_size, next.font_size);
	// The dots of an ellipsis or of a leader stand apart, but not as words do.
	auto is_dots = [](const string &text) {
		return text.find_first_not_of('.') == string::npos;
	};
	const bool drawn = word.space_drawn_after || next.space_drawn_before ||
	                   (leftwards && (word.space_drawn_before || next.space_drawn_after));
	if (!drawn && gap > 0.0 && gap < LAYOUT_DOTS_MAX_GAP_RATIO * size && is_dots(word.text) && is_dots(next.text)) {
		return false;
	}
	if (gap > LAYOUT_SPACE_MIN_GAP_RATIO * size || gap < -0.5 * size) {
		return true;
	}
	return drawn;
}

// Boxes that share less than this fraction of the smaller one's height or width touch
// only because fonts claim some room around their letters.
static constexpr double LAYOUT_CLEAR_OVERLAP_RATIO = 0.15;

static bool LayoutOverlaps(double a0, double a1, double b0, double b1) {
	const double shared = MinValue(a1, b1) - MaxValue(a0, b0);
	return shared > LAYOUT_CLEAR_OVERLAP_RATIO * MinValue(a1 - a0, b1 - b0);
}

static bool LayoutKnowsDrawingOrder(const std::vector<LayoutWord> &words, const std::vector<size_t> &line) {
	return std::all_of(line.begin(), line.end(),
	                   [&](size_t i) { return words[i].drawn_at >= 0 && words[i].rotation == 0; });
}

static void LayoutSortAsDrawn(const std::vector<LayoutWord> &words, std::vector<size_t> &line) {
	std::stable_sort(line.begin(), line.end(),
	                 [&](size_t a, size_t b) { return words[a].drawn_at < words[b].drawn_at; });
}

// Puts the words of a line, sorted from left to right, in the order they are typed. False
// when that is the order they are in.
bool LayoutTurnLine(const std::vector<LayoutWord> &words, std::vector<size_t> &line) {
	const auto to_left = std::count_if(line.begin(), line.end(), [&](size_t i) { return words[i].right_to_left; }) * 2 >
	                     static_cast<std::ptrdiff_t>(line.size());
	if (!to_left && std::none_of(line.begin(), line.end(), [&](size_t i) { return words[i].turned_run >= 0; })) {
		return false;
	}
	if (to_left) {
		std::reverse(line.begin(), line.end());
	}
	for (size_t begin = 0; begin < line.size();) {
		const int run = words[line[begin]].turned_run;
		size_t end = begin + 1;
		while (run >= 0 && end < line.size() && words[line[end]].turned_run == run) {
			end++;
		}
		std::reverse(line.begin() + static_cast<std::ptrdiff_t>(begin),
		             line.begin() + static_cast<std::ptrdiff_t>(end));
		begin = end;
	}
	return true;
}

// Sorts the words of one line into reading order.
static void LayoutSortLine(const std::vector<LayoutWord> &words, std::vector<size_t> &line) {
	std::sort(line.begin(), line.end(),
	          [&](size_t a, size_t b) { return LayoutReadingKey(words[a]) < LayoutReadingKey(words[b]); });
	if (LayoutTurnLine(words, line)) {
		return;
	}
	// Words above one another, as in a fraction, have no order from left to right. The
	// page draws them in the order they were typed.
	bool stacked = false;
	for (size_t i = 1; i < line.size() && !stacked; i++) {
		const auto &left = words[line[i - 1]];
		const auto &right = words[line[i]];
		stacked = LayoutOverlaps(left.x0, left.x1, right.x0, right.x1);
	}
	if (stacked && LayoutKnowsDrawingOrder(words, line)) {
		LayoutSortAsDrawn(words, line);
	}
}

// Lines set closer than this fraction of a letter's height belong together.
static constexpr double LAYOUT_TIGHT_GAP_RATIO = 0.5;

// Whether the next line starts with something drawn before anything on this line and to
// the left of it all: the name in "f(x) = ", with the first row of a matrix above it.
static bool LayoutDrawnBefore(const std::vector<LayoutWord> &words, const std::vector<size_t> &next,
                              const std::vector<size_t> &line) {
	const auto &name = words[next.front()];
	return std::all_of(line.begin(), line.end(), [&](size_t i) {
		const auto &word = words[i];
		const double height = MinValue(word.y1 - word.y0, name.y1 - name.y0);
		return name.drawn_at < word.drawn_at && name.x1 <= word.x0 &&
		       name.y0 - word.y1 < LAYOUT_TIGHT_GAP_RATIO * height;
	});
}

// Whether two consecutive lines are parts of one formula, such as a fraction and the
// text beside it: they overlap in height, and their words stand clear of each other.
static bool LayoutSameFormula(const std::vector<LayoutWord> &words, const std::vector<size_t> &line,
                              const std::vector<size_t> &next) {
	if (!LayoutKnowsDrawingOrder(words, line) || !LayoutKnowsDrawingOrder(words, next)) {
		return false;
	}
	if (LayoutDrawnBefore(words, next, line)) {
		return true;
	}
	bool beside = false;
	for (const size_t i : line) {
		for (const size_t j : next) {
			const auto &a = words[i];
			const auto &b = words[j];
			if (LayoutOverlaps(a.y0, a.y1, b.y0, b.y1)) {
				if (LayoutOverlaps(a.x0, a.x1, b.x0, b.x1)) {
					return false;
				}
				beside = true;
			}
		}
	}
	return beside;
}

std::vector<LayoutLine> LayoutLines(const std::vector<LayoutWord> &words, double page_width, double page_height) {
	std::vector<LayoutLine> lines;
	if (words.empty()) {
		return lines;
	}
	std::vector<std::pair<double, double>> gutters;
	auto bands = LayoutColumnBands(words, page_width, page_height, &gutters);
	std::vector<bool> spanning;
	const auto line_ids = LayoutLineIds(words, bands, gutters, &spanning);
	lines.resize(static_cast<size_t>(MaxValue<int32_t>(0, *std::max_element(line_ids.begin(), line_ids.end()))));
	for (size_t i = 0; i < words.size(); i++) {
		if (line_ids[i] > 0) {
			lines[static_cast<size_t>(line_ids[i] - 1)].words.push_back(i);
		}
	}
	for (size_t l = 0; l < lines.size(); l++) {
		// Spanning lines share one band and form their own flow.
		lines[l].band = spanning[l] ? -1 : bands[lines[l].words.front()];
		LayoutSortLine(words, lines[l].words);
	}
	// The lines of one formula become one line, in drawing order.
	std::vector<LayoutLine> joined;
	const std::vector<size_t> *previous = nullptr;
	for (const auto &line : lines) {
		if (previous && joined.back().band == line.band && LayoutSameFormula(words, *previous, line.words)) {
			auto &formula = joined.back().words;
			formula.insert(formula.end(), line.words.begin(), line.words.end());
			LayoutSortAsDrawn(words, formula);
		} else {
			joined.push_back(line);
		}
		previous = &line.words;
	}
	return joined;
}

static utf8proc_category_t CategoryAt(const string &text, size_t at) {
	utf8proc_int32_t letter = 0;
	utf8proc_iterate(reinterpret_cast<const utf8proc_uint8_t *>(text.data()) + at,
	                 UnsafeNumericCast<int64_t>(text.size() - at), &letter);
	return utf8proc_category(letter);
}

enum class LineEnd : uint8_t { BREAK, JOIN, JOIN_WITHOUT_HYPHEN };

// How a line that ends in a hyphen goes on in the next one. A hyphen that divides a word goes,
// that of "2026-2027" or "Jean-Pierre" stays, and a sign on its own is no hyphen. German and
// English also end a line in a hyphen that stands for a later word: "Vor- und Nachteile".
static LineEnd LayoutLineEnd(const string &line, const string &next) {
	const size_t hyphen = TrailingLineHyphenBytes(line);
	if (hyphen == 0 || line.size() == hyphen || next.empty()) {
		return LineEnd::BREAK;
	}
	if (StringUtil::EndsWith(line, "\xC2\xAD")) {
		return LineEnd::JOIN_WITHOUT_HYPHEN; // a soft hyphen is nothing else
	}
	const string stem = line.substr(line.rfind(' ') + 1, line.size() - hyphen - line.rfind(' ') - 1);
	size_t last = stem.size();
	while (last > 0 && (static_cast<unsigned char>(stem[--last]) & 0xC0) == 0x80) {
	}
	const auto is_letter = [](utf8proc_category_t category) {
		return category >= UTF8PROC_CATEGORY_LU && category <= UTF8PROC_CATEGORY_LO;
	};
	const auto is_mark = [](utf8proc_category_t category) {
		return category == UTF8PROC_CATEGORY_MN || category == UTF8PROC_CATEGORY_MC;
	};
	const auto is_number = [](utf8proc_category_t category) {
		return category >= UTF8PROC_CATEGORY_ND && category <= UTF8PROC_CATEGORY_NO;
	};
	if (stem.empty() || next == "und" || next == "oder" || next == "and" || next == "or") {
		return LineEnd::BREAK;
	}
	const auto before = CategoryAt(stem, last), after = CategoryAt(next, 0);
	if ((!is_letter(before) && !is_mark(before) && !is_number(before)) || (!is_letter(after) && !is_number(after))) {
		return LineEnd::BREAK;
	}
	const bool all_capitals = StringUtil::Upper(stem) == stem && StringUtil::Upper(next) == next && next.size() > 1;
	if (is_number(before) || is_number(after) || (after == UTF8PROC_CATEGORY_LU && !all_capitals)) {
		return LineEnd::JOIN;
	}
	return LineEnd::JOIN_WITHOUT_HYPHEN;
}

string LayoutPageText(const std::vector<LayoutWord> &words, double page_width, double page_height) {
	const auto lines = LayoutLines(words, page_width, page_height);
	string out;
	bool continues = false;
	for (size_t l = 0; l < lines.size(); l++) {
		const auto &idxs = lines[l].words;
		if (!out.empty() && !continues) {
			out += "\n";
		}
		string line;
		for (size_t k = 0; k < idxs.size(); k++) {
			if (k > 0 && LayoutSpaceBetween(words[idxs[k - 1]], words[idxs[k]])) {
				line += " ";
			}
			line += words[idxs[k]].text;
		}
		const bool same_flow = l + 1 < lines.size() && lines[l].band == lines[l + 1].band &&
		                       words[idxs.front()].rotation == words[lines[l + 1].words.front()].rotation;
		const LineEnd line_end =
		    same_flow ? LayoutLineEnd(line, words[lines[l + 1].words.front()].text) : LineEnd::BREAK;
		continues = line_end != LineEnd::BREAK;
		if (line_end == LineEnd::JOIN_WITHOUT_HYPHEN) {
			line.resize(line.size() - TrailingLineHyphenBytes(line));
		}
		out += line;
	}
	return out;
}

// The height of a word's box comes from its font, and symbol fonts claim up to twice
// their size, enough to reach the next line. Letters stand on the baseline, so their
// height is known without the font's word for it.
static constexpr double LAYOUT_GLYPH_ASCENT = 0.75;
static constexpr double LAYOUT_GLYPH_DESCENT = 0.22;

static void TrimToGlyphs(const pdf_page::Word &box, LayoutWord &word) {
	const double up = LAYOUT_GLYPH_ASCENT * box.font_size;
	const double down = LAYOUT_GLYPH_DESCENT * box.font_size;
	switch (box.rotation & 3) {
	case 0:
		word.y0 = box.baseline - up;
		word.y1 = box.baseline + down;
		break;
	case 1:
		word.x0 = box.baseline - down;
		word.x1 = box.baseline + up;
		break;
	case 2:
		word.y0 = box.baseline - down;
		word.y1 = box.baseline + up;
		break;
	default:
		word.x0 = box.baseline - up;
		word.x1 = box.baseline + down;
		break;
	}
}

LayoutWord LayoutWordFromBox(const pdf_page::Word &box) {
	LayoutWord word;
	word.x0 = box.x0;
	word.y0 = box.y0;
	word.x1 = box.x1;
	word.y1 = box.y1;
	if (box.has_font && box.font_size > 0.0) {
		TrimToGlyphs(box, word);
		word.font_size = box.font_size;
	}
	word.rotation = box.rotation;
	word.drawn_at = box.drawn_at;
	word.space_drawn_before = box.space_drawn_before;
	word.space_drawn_after = box.space_drawn_after;
	word.right_to_left = box.right_to_left;
	word.turned_run = box.turned_run;
	word.text = box.text;
	return word;
}

LayoutWord LayoutWordFromOcr(const pdf_ocr::Word &read) {
	LayoutWord word;
	word.x0 = read.upright.x0;
	word.y0 = read.upright.y0;
	word.x1 = read.upright.x1;
	word.y1 = read.upright.y1;
	word.right_to_left = read.right_to_left;
	word.turned_run = read.turned_run;
	word.text = read.text;
	return word;
}

// Text that runs on from line to line is broken where the column ends, so most of its lines
// reach the edge. The names and descriptions of a table end where they end.
static constexpr double LAYOUT_FILLED_LINE_MIN_RATIO = 0.85;
static constexpr double LAYOUT_RUNNING_TEXT_MIN_FILLED_RATIO = 0.6;
static constexpr size_t LAYOUT_RUNNING_TEXT_MIN_WORDS = 4;

// A line under another in its column belongs to that one, as the second line of a cell does,
// when the next one stands further away by this factor.
static constexpr double LAYOUT_CELL_LINE_MIN_GAP_RATIO = 1.2;

bool LayoutScanHasRows(const std::vector<LayoutWord> &words, const std::vector<int> &line_of) {
	struct Piece {
		double x0 = 0, x1 = 0, y0 = 0, y1 = 0;
		size_t words = 0, alphabetic = 0;
		bool is_level = false, is_astride = false;
		double Middle() const {
			return 0.5 * (y0 + y1);
		}
	};
	std::map<int, std::vector<size_t>> members;
	double letters = 0, width = 0;
	for (size_t i = 0; i < words.size(); i++) {
		members[line_of[i]].push_back(i);
		letters += static_cast<double>(words[i].text.size());
		width += words[i].x1 - words[i].x0;
	}
	std::vector<Piece> pieces;
	for (const auto &member : members) {
		Piece piece;
		std::vector<double> tops, bottoms;
		piece.x0 = words[member.second.front()].x0;
		piece.x1 = words[member.second.front()].x1;
		for (const size_t i : member.second) {
			piece.x0 = MinValue(piece.x0, words[i].x0);
			piece.x1 = MaxValue(piece.x1, words[i].x1);
			tops.push_back(words[i].y0);
			bottoms.push_back(words[i].y1);
			piece.words++;
			piece.alphabetic += LayoutIsAlphabeticWord(words[i].text);
		}
		piece.y0 = Median(std::move(tops));
		piece.y1 = Median(std::move(bottoms));
		pieces.push_back(piece);
	}
	size_t rows = 0, level = 0, out_of_step = 0, alone = 0;
	double first = 0, last = 0, right_half = width; // where the other halves of rows start
	for (auto &piece : pieces) {
		bool has_left = false;
		for (const auto &other : pieces) {
			if (other.x0 < piece.x1 && other.x1 > piece.x0) {
				continue; // above or below it, or itself
			}
			const double shared = MinValue(piece.y1, other.y1) - MaxValue(piece.y0, other.y0);
			const double taller = MaxValue(piece.y1 - piece.y0, other.y1 - other.y0);
			if (std::fabs(piece.Middle() - other.Middle()) <= LAYOUT_LEVEL_MAX_OFFSET_RATIO * taller) {
				piece.is_level = true;
				has_left = has_left || other.x0 < piece.x0;
			} else if (shared > LAYOUT_LEVEL_MAX_OFFSET_RATIO * taller) {
				piece.is_astride = true;
			}
		}
		if (piece.is_level) {
			first = level ? MinValue(first, piece.Middle()) : piece.Middle();
			last = level ? MaxValue(last, piece.Middle()) : piece.Middle();
			level++;
			rows += !has_left;
			right_half = has_left ? MinValue(right_half, piece.x0) : right_half;
		}
	}
	if (rows < 3) {
		return false;
	}
	for (const auto &piece : pieces) {
		if (piece.is_level || piece.Middle() <= first || piece.Middle() >= last) {
			continue;
		}
		double above = 0, below = 0; // to the next line of its column
		for (const auto &other : pieces) {
			const double distance = other.Middle() - piece.Middle();
			if (other.x0 < piece.x1 && other.x1 > piece.x0 && distance != 0) {
				double &nearest = distance < 0 ? above : below;
				nearest = nearest == 0 ? std::fabs(distance) : MinValue(nearest, std::fabs(distance));
			}
		}
		const bool in_a_cell =
		    above > 0 && below > 0 && MaxValue(above, below) >= LAYOUT_CELL_LINE_MIN_GAP_RATIO * MinValue(above, below);
		if (!piece.is_astride && !in_a_cell && piece.x1 <= right_half) {
			alone++; // perhaps the label of an empty field
			continue;
		}
		out_of_step += piece.is_astride || !in_a_cell;
	}
	// One in ten may be out of step: a stamp, or a mark that was read as a word.
	// In a form some labels have no value, but each value has its label. Lists that stand side by
	// side by chance, with one line in step with every second or third of the other, leave at
	// least half of the closer one alone.
	if (10 * out_of_step > level || 2 * alone > rows) {
		return false;
	}
	const double letter = letters > 0 ? width / letters : 0;
	for (const auto &piece : pieces) {
		double edge = 0;
		std::vector<double> ends;
		for (const auto &other : pieces) {
			if (other.is_level && other.words >= LAYOUT_RUNNING_TEXT_MIN_WORDS &&
			    10 * other.alphabetic >= 7 * other.words && std::fabs(other.x0 - piece.x0) <= 2 * letter) {
				ends.push_back(other.x1);
				edge = MaxValue(edge, other.x1);
			}
		}
		const auto filled = std::count_if(ends.begin(), ends.end(), [&](double end) {
			return end - piece.x0 >= LAYOUT_FILLED_LINE_MIN_RATIO * (edge - piece.x0);
		});
		if (ends.size() >= 3 && 4 * ends.size() >= rows &&
		    static_cast<double>(filled) >= LAYOUT_RUNNING_TEXT_MIN_FILLED_RATIO * static_cast<double>(ends.size())) {
			return false;
		}
	}
	return true;
}

std::vector<LayoutWord> LayoutWordsFromBoxes(const std::vector<pdf_page::Word> &boxes) {
	std::vector<LayoutWord> words;
	words.reserve(boxes.size());
	for (const auto &box : boxes) {
		words.push_back(LayoutWordFromBox(box));
	}
	return words;
}

string LayoutAwarePageText(const PdfPage &page, bool auto_layout, poppler::page::text_layout_enum layout,
                           double page_width, double page_height) {
	if (auto_layout) {
		return LayoutPageText(LayoutWordsFromBoxes(MergeSpacelessBoxes(page.Words())), page_width, page_height);
	}
	return PopplerPageText(*page, layout);
}

} // namespace pdf
} // namespace duckdb
