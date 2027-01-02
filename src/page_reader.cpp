// The words of a page, read through Poppler's private API in one pass (C++20 TU).
//
// MUST NOT include duckdb.hpp, for the reason given in poppler_private_ops.cpp.

#include "page_reader.hpp"
#include "box_geometry.hpp"
#include "poppler_compat.hpp"
#include "cjk_cmaps.hpp"
#include "embedded_font.hpp"
#include "glyph_names.hpp"
#include "logical_order.hpp"
#include "page_drawing.hpp"
#include "pdf_interrupt.hpp"

#include "Object.h"
#include "PDFDoc.h"
#include "GfxState.h"
#include "GfxFont.h"
#include "Page.h"
#include "Stream.h"
#include "TextOutputDev.h"
#include "XRef.h"
#include "goo/GooString.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <deque>
#include <initializer_list>
#include <iterator>
#include <map>
#include <numeric>
#include <optional>
#include <set>
#include <string>
#include <type_traits>
#include <utility>

namespace duckdb {
namespace pdf_page {

namespace {

// Fonts beyond this many decompressed bytes per document are left to Poppler, which
// decompresses them on every page they appear on.
constexpr size_t MAX_KEPT_STREAM_BYTES = 64 * 1024 * 1024;

Object StreamObject(std::unique_ptr<MemStream> stream) {
	return Holding(std::unique_ptr<Stream>(std::move(stream)));
}

// getText returns an owned GooString pointer up to Poppler 25 and a unique_ptr to a
// std::string after it.
std::string TakeText(std::unique_ptr<std::string> text) {
	return text ? *text : std::string();
}
std::string TakeText(GooString *text) {
	std::unique_ptr<GooString> owned(text);
	return owned ? owned->toStr() : std::string();
}

FontStyle StyleOf(const TextFontInfo &font) {
	std::string name = font.getFontName() ? font.getFontName()->toStr() : std::string();
	if (name.size() > 7 && name[6] == '+') {
		name.erase(0, 7); // the tag of an embedded subset
	}
	std::transform(name.begin(), name.end(), name.begin(), [](unsigned char c) { return std::tolower(c); });
	auto contains = [&](std::initializer_list<const char *> parts) {
		return std::any_of(parts.begin(), parts.end(),
		                   [&](const char *part) { return name.find(part) != std::string::npos; });
	};
	// TeX names its fonts by family, weight and shape: cmbx is Computer Modern bold
	// extended, cmti text italic, cmmi math italic and cmtt typewriter; sf and ec are the
	// same fonts with accented letters.
	const std::string tex = name.rfind("cm", 0) == 0 || name.rfind("sf", 0) == 0 || name.rfind("ec", 0) == 0
	                            ? name.substr(2)
	                            : std::string();
	const bool is_math = tex.rfind("mi", 0) == 0 || tex.rfind("sy", 0) == 0 || contains({"math"});
	FontStyle style;
	// URW calls the bold faces of its fonts "Medi" and "Demi" (NimbusRomNo9L-Medi is what
	// LaTeX embeds for Times bold); "Medium" is another weight.
	style.bold = font.isBold() || contains({"bold", "black", "heavy", "demi"}) || tex.rfind("bx", 0) == 0 ||
	             (contains({"-medi"}) && !contains({"medium"}));
	style.italic = !is_math && (font.isItalic() || contains({"italic", "oblique"}) || tex.rfind("ti", 0) == 0);
	style.monospaced =
	    font.isFixedWidth() || contains({"courier", "mono", "consolas", "menlo"}) || tex.rfind("tt", 0) == 0;
	return style;
}

// The list changed from get(i) to a vector in Poppler 25.
template <class LIST, class FUNCTION>
void ForEachWord(LIST &list, FUNCTION function) {
	if constexpr (requires { list.getWords(); }) {
		for (const TextWord *word : list.getWords()) {
			function(*word);
		}
	} else {
		for (int i = 0; i < list.getLength(); i++) {
			function(*list.get(i));
		}
	}
}

// Whether a line this far across and along counts as horizontal or vertical: scans and
// some drawing programs tilt their rules by a fraction of a degree.
bool IsStraight(double across, double along) {
	return across <= std::max(1.0, 0.02 * along);
}

// How much of an Asian letter's square stands above the baseline.
constexpr double ASIAN_ASCENT = 0.88;

// A filled rectangle no thicker than this is a rule drawn as a rectangle.
constexpr double MAX_FILLED_RULE_THICKNESS = 3.0;

// Turns painted paths into rules, cut to what the clip path leaves visible.
class RuleCollector {
public:
	std::vector<Rule> rules;
	std::vector<Dot> dots;
	size_t letter_shapes = 0; // filled shapes of the size of a letter that are no rectangles

	void Stroke(const GfxState &state) {
		AddDot(state);
		ForEachSubpath(state, [&](const std::vector<Point> &points) {
			for (size_t i = 1; i < points.size(); i++) {
				if (!points[i].curved) {
					Add(state, points[i - 1], points[i]);
				}
			}
		});
	}

	void Fill(const GfxState &state) {
		GfxRGB colour;
		state.getFillRGB(&colour);
		constexpr double almost_white = 0.95;
		const bool shows = std::min({colToDbl(colour.r), colToDbl(colour.g), colToDbl(colour.b)}) < almost_white;
		if (shows) {
			AddDot(state);
		}
		ForEachSubpath(state, [&](const std::vector<Point> &points) {
			if (!IsRectangle(points)) {
				letter_shapes += shows && IsLetterSize(points);
				return;
			}
			const double x0 = std::min(points[0].x, points[2].x), x1 = std::max(points[0].x, points[2].x);
			const double y0 = std::min(points[0].y, points[2].y), y1 = std::max(points[0].y, points[2].y);
			const double middle_x = 0.5 * (x0 + x1), middle_y = 0.5 * (y0 + y1);
			if (y1 - y0 <= MAX_FILLED_RULE_THICKNESS && x1 - x0 > y1 - y0) {
				Add(state, {x0, middle_y}, {x1, middle_y});
			} else if (x1 - x0 <= MAX_FILLED_RULE_THICKNESS) {
				Add(state, {middle_x, y0}, {middle_x, y1});
			} else {
				Add(state, {x0, y0}, {x1, y0}, /*is_fill_edge=*/true);
				Add(state, {x0, y1}, {x1, y1}, /*is_fill_edge=*/true);
				Add(state, {x0, y0}, {x0, y1}, /*is_fill_edge=*/true);
				Add(state, {x1, y0}, {x1, y1}, /*is_fill_edge=*/true);
			}
		});
	}

private:
	struct Point {
		double x = 0.0;
		double y = 0.0;
		bool curved = false; // reached by a curve
	};

	template <class FUNCTION>
	static void ForEachSubpath(const GfxState &state, FUNCTION function) {
		const GfxPath *path = state.getPath();
		for (int s = 0; path && s < path->getNumSubpaths(); s++) {
			const GfxSubpath *subpath = path->getSubpath(s);
			std::vector<Point> points;
			for (int i = 0; i < subpath->getNumPoints(); i++) {
				Point point;
				state.transform(subpath->getX(i), subpath->getY(i), &point.x, &point.y);
				// Control points are marked; the point after them ends the curve.
				point.curved = subpath->getCurve(i) || (i > 0 && subpath->getCurve(i - 1));
				points.push_back(point);
			}
			function(points);
		}
	}

	void AddDot(const GfxState &state) {
		constexpr double min_size = 1.5, max_size = 10.0;
		const GfxPath *path = state.getPath();
		if (!path || path->getNumSubpaths() != 1) {
			return;
		}
		ForEachSubpath(state, [&](const std::vector<Point> &points) {
			if (points.size() < 4) {
				return;
			}
			Dot dot {points[0].x, points[0].y, points[0].x, points[0].y};
			for (const Point &point : points) {
				GrowBox(dot, Dot {point.x, point.y, point.x, point.y});
			}
			const double width = dot.x1 - dot.x0, height = dot.y1 - dot.y0;
			if (std::min(width, height) >= min_size && std::max(width, height) <= max_size &&
			    std::fabs(width - height) <= 0.2 * std::max(width, height)) {
				dots.push_back(dot);
			}
		});
	}

	static bool IsLetterSize(const std::vector<Point> &points) {
		constexpr double min_size = 1.5, max_size = 40.0;
		if (points.empty()) {
			return false;
		}
		Dot box {points[0].x, points[0].y, points[0].x, points[0].y};
		for (const Point &point : points) {
			GrowBox(box, Dot {point.x, point.y, point.x, point.y});
		}
		const double longer = std::max(box.x1 - box.x0, box.y1 - box.y0);
		return longer >= min_size && longer <= max_size;
	}

	static bool IsRectangle(const std::vector<Point> &points) {
		if (points.size() < 4 || points.size() > 5) {
			return false;
		}
		for (size_t i = 0; i < 4; i++) {
			const Point &a = points[i], &b = points[(i + 1) % 4];
			const double dx = std::fabs(a.x - b.x), dy = std::fabs(a.y - b.y);
			if (a.curved || b.curved || !IsStraight(std::min(dx, dy), std::max(dx, dy))) {
				return false;
			}
		}
		return points.size() == 4 ||
		       (std::fabs(points[4].x - points[0].x) < 0.1 && std::fabs(points[4].y - points[0].y) < 0.1);
	}

	void Add(const GfxState &state, const Point &a, const Point &b, bool is_fill_edge = false) {
		const double dx = std::fabs(a.x - b.x), dy = std::fabs(a.y - b.y);
		if (!IsStraight(std::min(dx, dy), std::max(dx, dy))) {
			return;
		}
		double clip_x0, clip_y0, clip_x1, clip_y1;
		state.getClipBBox(&clip_x0, &clip_y0, &clip_x1, &clip_y1);
		Rule rule;
		rule.is_fill_edge = is_fill_edge;
		rule.x0 = std::max(std::min(a.x, b.x), clip_x0);
		rule.x1 = std::min(std::max(a.x, b.x), clip_x1);
		rule.y0 = std::max(std::min(a.y, b.y), clip_y0);
		rule.y1 = std::min(std::max(a.y, b.y), clip_y1);
		// The clip box may cut half of a line's own thickness, not more.
		if (rule.x1 < rule.x0 - 1.0 || rule.y1 < rule.y0 - 1.0) {
			return;
		}
		if (dx >= dy) {
			rule.y0 = rule.y1 = 0.5 * (rule.y0 + rule.y1);
		} else {
			rule.x0 = rule.x1 = 0.5 * (rule.x0 + rule.x1);
		}
		rules.push_back(rule);
	}
};

// Collects a page's words and rules, and remembers which of the drawn characters were spaces:
// Poppler ends a word at a space and then forgets it.
class WordOutput : public TextOutputDev {
public:
	WordOutput()
	    : TextOutputDev(nullptr, /*physLayout=*/false, /*fixedPitch=*/0, /*rawOrder=*/false, /*append=*/false) {
	}

	void drawChar(GfxState *state, double x, double y, double dx, double dy, double origin_x, double origin_y,
	              CharCode code, int bytes, const Unicode *unicode, int length) override {
		const Unicode named = length <= 1 ? NamedCharacter(state->getFont().get(), code) : 0;
		// Only where Poppler had nothing better than the position in the font.
		if (named && (length == 0 || unicode[0] == code)) {
			unicode = &named;
			length = 1;
		}
		// The third glyph of nearly every TrueType font is the space. Fonts that name their glyphs
		// by number, or say nothing about them, leave it as that number.
		static constexpr Unicode SPACE = 0x20;
		if (length == 1 && unicode[0] == 3) {
			unicode = &SPACE;
		}
		// A glyph that stands for several letters names them in the order they are read, while the
		// letters of a page are listed from left to right.
		std::vector<Unicode> as_seen;
		if (length > 1 && std::any_of(unicode, unicode + length, RunsToTheLeft)) {
			as_seen.assign(unicode, unicode + length);
			std::reverse(std::find_if(as_seen.begin(), as_seen.end(), RunsToTheLeft),
			             std::find_if(as_seen.rbegin(), as_seen.rend(), RunsToTheLeft).base());
			unicode = as_seen.data();
		}
		const bool is_type3 = state->getFont() && state->getFont()->getType() == fontType3;
		drawn.push_back(
		    {position, length == 1 && (unicode[0] == 0x20 || unicode[0] == 0xA0), is_type3 ? Type3Size(*state) : 0.0});
		position += bytes;
		// Poppler works out how a Type 3 letter is turned from the font's own matrix, and is wrong
		// for fonts drawn upside down, as Chromium writes them. The way the text runs is certain.
		const bool flip = is_type3 && RunsAgainstItsRotation(*state, dx, dy);
		if (flip) {
			FlipTextMatrix(*state);
		}
		if (length == 1 && IsMark(unicode[0])) {
			ReachEndOfLetter(x, y, dx, dy);
		}
		letter_x = x, letter_y = y, letter_dx = dx, letter_dy = dy;
		if (length > 1 && std::find(unicode, unicode + length, SPACE) != unicode + length) {
			// Poppler ends a word at a space only where the space is a glyph of its own.
			double spacing_x = 0, spacing_y = 0;
			const double spacing = state->getCharSpace() + (code == SPACE ? state->getWordSpace() : 0.0);
			state->textTransformDelta(spacing * state->getHorizScaling(), 0, &spacing_x, &spacing_y);
			const double step_x = (dx - spacing_x) / length, step_y = (dy - spacing_y) / length;
			for (int i = 0; i < length; i++) {
				TextOutputDev::drawChar(state, x + i * step_x, y + i * step_y, step_x + spacing_x, step_y + spacing_y,
				                        origin_x, origin_y, code, i + 1 < length ? 0 : bytes, unicode + i, 1);
			}
		} else {
			TextOutputDev::drawChar(state, x, y, dx, dy, origin_x, origin_y, code, bytes, unicode, length);
		}
		if (flip) {
			FlipTextMatrix(*state);
		}
	}
	// Colour gradients hold no text. Poppler otherwise cuts each into thousands of small
	// polygons and hands them over one by one.
	bool useShadedFills(int) override {
		return true;
	}
	bool functionShadedFill(GfxState *, GfxFunctionShading *) override {
		return true;
	}
	bool axialShadedFill(GfxState *, GfxAxialShading *, double, double) override {
		return true;
	}
	bool radialShadedFill(GfxState *, GfxRadialShading *, double, double) override {
		return true;
	}
	bool gouraudTriangleShadedFill(GfxState *, GfxGouraudTriangleShading *) override {
		return true;
	}
	bool patchMeshShadedFill(GfxState *, GfxPatchMeshShading *) override {
		return true;
	}

	void incCharCount(int count) override {
		position += count;
		TextOutputDev::incCharCount(count);
	}

	void stroke(GfxState *state) override {
		rules.Stroke(*state);
	}
	void fill(GfxState *state) override {
		rules.Fill(*state);
	}
	void eoFill(GfxState *state) override {
		rules.Fill(*state);
	}
	std::vector<Rule> TakeRules() {
		return std::move(rules.rules);
	}
	std::vector<Dot> TakeDots() {
		return std::move(rules.dots);
	}
	size_t LetterShapes() const {
		return rules.letter_shapes;
	}

	// A character's position counts the bytes of text drawn before it, as TextWord does.
	bool SpaceBefore(int character) const {
		auto at = Find(character);
		return at != drawn.begin() && at != drawn.end() && std::prev(at)->is_space;
	}
	// The type size where Poppler can only guess it, or 0.
	double SizeAt(int character) const {
		auto at = Find(character);
		return at == drawn.end() ? 0.0 : at->type3_size;
	}
	bool SpaceAfter(int character) const {
		auto at = Find(character);
		return at != drawn.end() && std::next(at) != drawn.end() && std::next(at)->is_space;
	}

private:
	struct DrawnCharacter {
		int position;
		bool is_space;
		double type3_size;
	};
	// A Type 3 font may be drawn to any scale, and Poppler guesses its size from the width of
	// some letter: twice the real one for Asian text. A font whose units are the usual fractions
	// of the type size needs no guess.
	static double Type3Size(const GfxState &state) {
		const double unit = std::fabs(state.getFont()->getFontMatrix()[0]);
		return unit >= 1.0 / 4100.0 && unit <= 1.0 / 990.0 && state.getFontSize() > 1.0 ? state.getTransformedFontSize()
		                                                                                : 0.0;
	}
	static bool RunsAgainstItsRotation(const GfxState &state, double dx, double dy) {
		double m[4], width, height;
		state.getFontTransMat(&m[0], &m[1], &m[2], &m[3]);
		state.transformDelta(dx, dy, &width, &height);
		const auto &font = state.getFont()->getFontMatrix();
		// As in Poppler's TextPage::beginWord.
		const double across_x = font[2] * m[0] + font[3] * m[2], across_y = font[2] * m[1] + font[3] * m[3];
		const double along_x = font[0] * m[0] + font[1] * m[2], along_y = font[0] * m[1] + font[1] * m[3];
		if (std::fabs(along_x * across_y) > std::fabs(along_y * across_x)) {
			return (along_x > 0 || across_y < 0) ? width < 0 : width > 0;
		}
		return across_x > 0 ? height < 0 : height > 0;
	}
	static void FlipTextMatrix(GfxState &state) {
		const auto &m = state.getTextMat();
		state.setTextMat(m[0], m[1], -m[2], -m[3], m[4], m[5]);
	}
	// What the font calls the glyph, if that is a name Poppler does not know.
	Unicode NamedCharacter(const GfxFont *font, CharCode code) {
		if (!font || font->isCIDFont() || code > 0xFF) {
			return 0;
		}
		if (font != named_font) {
			named_font = font;
			auto &characters = named_characters[font];
			if (!characters) {
				characters = std::make_unique<std::array<Unicode, 256>>();
				for (int i = 0; i < 256; i++) {
					const char *name = static_cast<const Gfx8BitFont *>(font)->getCharName(i);
					(*characters)[i] = name ? CharacterFromGlyphName(name) : 0;
				}
			}
			current_characters = characters.get();
		}
		return (*current_characters)[code];
	}
	std::vector<DrawnCharacter>::const_iterator Find(int character) const {
		auto at = std::lower_bound(drawn.begin(), drawn.end(), character,
		                           [](const DrawnCharacter &c, int wanted) { return c.position < wanted; });
		return at != drawn.end() && at->position == character ? at : drawn.end();
	}
	std::map<const GfxFont *, std::unique_ptr<std::array<Unicode, 256>>> named_characters;
	const GfxFont *named_font = nullptr;
	const std::array<Unicode, 256> *current_characters = nullptr;
	RuleCollector rules;
	// A mark without a width that was moved back over its letter, as Thai vowels are, ends where
	// the letter does. Otherwise the way to the next letter looks like a space.
	void ReachEndOfLetter(double x, double y, double &dx, double &dy) const {
		const double width = std::hypot(letter_dx, letter_dy);
		if (width <= 0 || std::hypot(dx, dy) > 0.01 * width) {
			return;
		}
		const double left =
		    ((letter_x + letter_dx - x) * letter_dx + (letter_y + letter_dy - y) * letter_dy) / (width * width);
		if (left > 0 && left < 1.01) {
			dx = left * letter_dx;
			dy = left * letter_dy;
		}
	}

	std::vector<DrawnCharacter> drawn;                               // by position
	double letter_x = 0, letter_y = 0, letter_dx = 0, letter_dy = 0; // the last drawn character
	int position = 0;
};

// A soft hyphen marks where a word may be parted. It shows only where a line ends with it.
std::string WithoutSoftHyphens(std::string text, const TextWord &word) {
	static const std::string SOFT_HYPHEN = "\xC2\xAD";
	size_t at = text.find(SOFT_HYPHEN);
	if (at == std::string::npos) {
		return text;
	}
	double x0, y0, x1, y1;
	word.getCharBBox(word.getLength() - 1, &x0, &y0, &x1, &y1);
	const double width = word.getRotation() % 2 == 0 ? x1 - x0 : y1 - y0;
	const bool shows = text.size() > SOFT_HYPHEN.size() &&
	                   text.compare(text.size() - SOFT_HYPHEN.size(), SOFT_HYPHEN.size(), SOFT_HYPHEN) == 0 &&
	                   width > 0.1 * word.getFontSize();
	for (; at != std::string::npos; at = text.find(SOFT_HYPHEN, at)) {
		text.erase(at, SOFT_HYPHEN.size());
	}
	return shows ? text + "-" : text;
}

// A font's name is bytes in whatever encoding its maker used. Those that are not UTF-8 are shown
// as Latin-1, the way other tools do.
std::string FontNameText(const std::string &name) {
	if (IsUtf8(name)) {
		return name;
	}
	std::string text;
	for (const char c : name) {
		const auto byte = static_cast<unsigned char>(c);
		if (byte < 0x80) {
			text += c;
		} else {
			text += static_cast<char>(0xC0 | (byte >> 6));
			text += static_cast<char>(0x80 | (byte & 0x3F));
		}
	}
	return text;
}

// Gives a word its real type size and the box that goes with it.
void SetTypeSize(Word &word, double size, double ascent = ASIAN_ASCENT, double descent = 1.0 - ASIAN_ASCENT) {
	word.font_size = size;
	SetHeightAroundBaseline(word, word.rotation, word.baseline, ascent * size, descent * size);
}

// Letters that are set in columns from top to bottom as well as in lines.
bool MayStandInColumns(const std::string &text) {
	const auto lead = text.empty() ? 0 : static_cast<unsigned char>(text[0]);
	return lead >= 0xE3 && lead <= 0xED;
}

size_t LetterCount(const std::string &text) {
	return static_cast<size_t>(
	    std::count_if(text.begin(), text.end(), [](char c) { return (static_cast<unsigned char>(c) & 0xC0) != 0x80; }));
}

// Many programs write vertical Chinese and Japanese as upright letters placed below one
// another. Such words are given the rotation of vertical text, by which they are read.
void FindVerticalText(std::vector<Word> &words) {
	std::vector<size_t> letters; // in the order they are drawn
	for (size_t i = 0; i < words.size(); i++) {
		if (words[i].rotation == 0 && words[i].font_size > 0.0 && MayStandInColumns(words[i].text)) {
			letters.push_back(i);
		}
	}
	std::sort(letters.begin(), letters.end(),
	          [&](size_t a, size_t b) { return words[a].drawn_at < words[b].drawn_at; });
	std::vector<bool> stands(words.size(), false);
	size_t below = 0, beside = 0;
	for (size_t i = 0; i < letters.size(); i++) {
		const Word &word = words[letters[i]];
		if (word.x1 - word.x0 > 1.5 * word.font_size) {
			beside += LetterCount(word.text) - 1;
			continue;
		}
		if (i == 0) {
			continue;
		}
		const Word &before = words[letters[i - 1]];
		const double down = (word.baseline - before.baseline) / static_cast<double>(LetterCount(before.text));
		if (std::fabs(word.x0 - before.x0) < 0.3 * word.font_size && down > 0.7 * word.font_size &&
		    down < 1.5 * word.font_size) {
			below++;
			stands[letters[i]] = stands[letters[i - 1]] = true;
		} else if (std::fabs(word.baseline - before.baseline) < 0.3 * word.font_size) {
			beside++;
		}
	}
	if (below < 3 || below <= beside) {
		return;
	}
	// A date in vertical text has its digits upright and its signs of one letter each, some of
	// them between two that are turned.
	std::vector<size_t> drawn(words.size());
	std::iota(drawn.begin(), drawn.end(), size_t(0));
	std::sort(drawn.begin(), drawn.end(), [&](size_t a, size_t b) { return words[a].drawn_at < words[b].drawn_at; });
	auto join = [&](size_t i, size_t neighbour) {
		const Word &word = words[i], &other = words[neighbour];
		const double size = word.font_size;
		if (word.rotation == 0 && word.x1 - word.x0 < 1.5 * size && (stands[neighbour] || other.rotation == 1) &&
		    std::fabs(word.x0 + word.x1 - other.x0 - other.x1) < 0.6 * size && word.y0 - other.y1 < size &&
		    other.y0 - word.y1 < size) {
			stands[i] = true;
		}
	};
	for (size_t i = 1; i < drawn.size(); i++) {
		join(drawn[i], drawn[i - 1]);
	}
	for (size_t i = drawn.size(); i > 1; i--) {
		join(drawn[i - 2], drawn[i - 1]);
	}
	for (size_t i = 0; i < words.size(); i++) {
		if (stands[i]) {
			Word &word = words[i];
			word.rotation = 1;
			word.y0 = word.baseline - ASIAN_ASCENT * word.font_size;
			word.y1 = word.y0 + (MayStandInColumns(word.text) ? static_cast<double>(LetterCount(word.text)) : 1.0) *
			                        word.font_size;
			word.baseline = word.x0 + (1.0 - ASIAN_ASCENT) * word.font_size;
		}
	}
}

// The first character of a word that is no quotation mark, comma or other sign, whose font may
// be another. In Hebrew and Arabic the comma after a word comes first here.
int FirstLetter(const TextWord &word) {
	for (int i = 0; i < word.getLength(); i++) {
		const Unicode character = *word.getChar(i);
		const bool is_sign = character < 0x80 ? !std::isalnum(static_cast<int>(character))
		                                      : character == 0x60C || (character >= 0x2010 && character <= 0x2027);
		if (!is_sign) {
			return i;
		}
	}
	return 0;
}

} // namespace

struct PageReader::State {
	std::deque<std::vector<unsigned char>> kept; // backs the streams put into the document
	std::deque<std::string> kept_text;           // likewise
	size_t kept_bytes = 0;
	std::set<int> visited; // object numbers of the fonts, forms and streams already seen
	PDFDoc doc;
	std::vector<Rule> rules; // of `rules_page`
	std::vector<Dot> dots;   // likewise
	size_t letter_shapes = 0;
	int rules_page = -1;

	State(const std::string &bytes, const std::string &password)
	    : doc(DocumentStream<PDFDoc>(bytes), OptionalPassword(password), OptionalPassword(password)) {
	}

	// Replace the stream object `holder[key]` refers to by its decompressed bytes, in
	// memory only, so that Poppler reads it without decompressing it again.
	void KeepDecompressed(const Object &holder, const char *key) {
		const Object &reference = holder.dictLookupNF(key);
		if (!reference.isRef() || !visited.insert(reference.getRefNum()).second) {
			return;
		}
		Object compressed = reference.fetch(doc.getXRef());
		if (!compressed.isStream() || kept_bytes >= MAX_KEPT_STREAM_BYTES) {
			return;
		}
		kept.push_back(compressed.getStream()->toUnsignedChars());
		const auto &bytes = kept.back();
		kept_bytes += bytes.size();
		Object plain = StreamObject(std::make_unique<MemStream>(reinterpret_cast<const char *>(bytes.data()), 0,
		                                                        static_cast<Goffset>(bytes.size()),
		                                                        compressed.getStream()->getDictObject()->copy()));
		doc.getXRef()->setModifiedObject(&plain, reference.getRef());
	}

	Object TextStream(const std::string &text) {
		return StreamObject(std::make_unique<MemStream>(text.data(), 0, static_cast<Goffset>(text.size()),
		                                                Holding(std::make_unique<Dict>(doc.getXRef()))));
	}

	// A font may name its encoding, or number its glyphs as one of Adobe's collections does, and
	// leave it to the reader to know the tables. Poppler has them in files that are not installed
	// everywhere. Whether the font was completed with them.
	bool CompleteCJKFont(Object &font) {
		Object encoding = font.dictLookup("Encoding");
		Object descendant = Descendant(font);
		if (!encoding.isName() || !descendant.isDict()) {
			return false;
		}
		std::string collection;
		Object system = descendant.dictLookup("CIDSystemInfo");
		if (system.isDict()) {
			Object registry = system.dictLookup("Registry"), ordering = system.dictLookup("Ordering");
			if (registry.isString() && ordering.isString()) {
				collection = TextOf(registry.getString()) + "-" + TextOf(ordering.getString());
			}
		}
		const FontCMaps cmaps = FindFontCMaps(collection, encoding.getName());
		const bool complete = cmaps.to_unicode && !font.dictLookup("ToUnicode").isStream();
		if (cmaps.encoding) {
			font.dictSet("Encoding", TextStream(*cmaps.encoding));
		}
		if (complete) {
			font.dictSet("ToUnicode", TextStream(*cmaps.to_unicode));
		}
		return cmaps.encoding || complete;
	}

	static Object Descendant(const Object &font) {
		Object descendants = font.dictLookup("DescendantFonts");
		return descendants.isArray() && descendants.arrayGetLength() > 0 ? descendants.arrayGet(0) : Object::null();
	}

	// A ToUnicode table may build on one of Adobe's, which Poppler has only in files, or be
	// damaged beyond use. Whether the font was changed.
	bool RepairToUnicode(Object &font) {
		Object table = font.dictLookup("ToUnicode");
		if (!table.isStream()) {
			return false;
		}
		const auto bytes = table.getStream()->toUnsignedChars();
		const std::string text(bytes.begin(), bytes.end());
		const size_t use = text.find("usecmap");
		if (use != std::string::npos) {
			for (const char *collection : {"Adobe-CNS1", "Adobe-GB1", "Adobe-Japan1", "Adobe-Korea1", "Adobe-KR"}) {
				if (text.rfind("/" + std::string(collection) + "-UCS2", use) == std::string::npos) {
					continue;
				}
				if (const std::string *base = FindFontCMaps(collection, "Identity-H").to_unicode) {
					kept_text.push_back(*base + text);
					font.dictSet("ToUnicode", TextStream(kept_text.back()));
					return true;
				}
			}
			return false;
		}
		if (text.find("beginbf") == std::string::npos && text.find("begincid") == std::string::npos) {
			font.dictRemove("ToUnicode");
			return true;
		}
		return false;
	}

	// A font without a ToUnicode table often carries its own list of characters. Poppler would
	// take the number of the glyph for the character.
	bool CompleteFromFontFile(Object &font) {
		Object encoding = font.dictLookup("Encoding");
		if (font.dictLookup("ToUnicode").isStream() ||
		    !(encoding.isName("Identity-H") || encoding.isName("Identity-V"))) {
			return false;
		}
		Object descendant = Descendant(font);
		Object descriptor = descendant.isDict() ? descendant.dictLookup("FontDescriptor") : Object::null();
		if (!descriptor.isDict()) {
			return false;
		}
		Object file = descriptor.dictLookup("FontFile2");
		if (!file.isStream()) {
			file = descriptor.dictLookup("FontFile3");
		}
		if (!file.isStream()) {
			return false;
		}
		std::vector<uint32_t> characters = CharactersOfGlyphs(file.getStream()->toUnsignedChars());
		if (characters.empty()) {
			return false;
		}
		Object glyphs = descendant.dictLookup("CIDToGIDMap");
		if (glyphs.isStream()) {
			const auto map = glyphs.getStream()->toUnsignedChars();
			std::vector<uint32_t> by_code(map.size() / 2, 0);
			for (size_t code = 0; code < by_code.size(); code++) {
				const size_t glyph = static_cast<size_t>(map[2 * code]) << 8 | map[2 * code + 1];
				by_code[code] = glyph < characters.size() ? characters[glyph] : 0;
			}
			characters = std::move(by_code);
		}
		kept_text.push_back(WriteToUnicode(characters));
		font.dictSet("ToUnicode", TextStream(kept_text.back()));
		return true;
	}

	// Old Chinese programs wrote text in the GBK encoding and called its font a Western one.
	// Only the name of the font, in GBK as well, gives it away.
	bool CompleteGBKFont(Object &font) {
		static const std::array<std::string, 6> NAMES = {"\xCB\xCE\xCC\xE5",  // SimSun
		                                                 "\xBA\xDA\xCC\xE5",  // SimHei
		                                                 "\xBF\xAC\xCC\xE5",  // KaiTi
		                                                 "\xB7\xC2\xCB\xCE",  // FangSong
		                                                 "\xC1\xA5\xCA\xE9",  // LiSu
		                                                 "\xD3\xD7\xD4\xB2"}; // YouYuan
		Object name = font.dictLookup("BaseFont");
		Object descriptor = font.dictLookup("FontDescriptor");
		if (!name.isName() || !font.dictLookup("Subtype").isName("TrueType") ||
		    font.dictLookup("ToUnicode").isStream() ||
		    (descriptor.isDict() && descriptor.dictLookup("FontFile2").isStream()) ||
		    std::none_of(NAMES.begin(), NAMES.end(),
		                 [&](const std::string &known) { return std::string(name.getName()).rfind(known, 0) == 0; })) {
			return false;
		}
		XRef *xref = doc.getXRef();
		const FontCMaps cmaps = FindFontCMaps("Adobe-GB1", "GBK-EUC-H");
		if (!cmaps.encoding || !cmaps.to_unicode) {
			return false;
		}
		// Letters and digits are half as wide as the characters.
		Object widths = Holding(std::make_unique<Array>(xref));
		for (const int number : {1, 95, 500, 814, 939, 500}) {
			widths.getArray()->add(Object(number));
		}
		Object descendant = Holding(std::make_unique<Dict>(xref));
		descendant.dictAdd("Type", NameObject("Font"));
		descendant.dictAdd("Subtype", NameObject("CIDFontType2"));
		descendant.dictAdd("BaseFont", name.copy());
		descendant.dictAdd("DW", Object(1000));
		descendant.dictAdd("W", std::move(widths));
		if (descriptor.isDict()) {
			descendant.dictAdd("FontDescriptor", std::move(descriptor));
		}
		Object descendants = Holding(std::make_unique<Array>(xref));
		descendants.getArray()->add(std::move(descendant));
		Object composite = Holding(std::make_unique<Dict>(xref));
		composite.dictAdd("Type", NameObject("Font"));
		composite.dictAdd("Subtype", NameObject("Type0"));
		composite.dictAdd("BaseFont", std::move(name));
		composite.dictAdd("Encoding", TextStream(*cmaps.encoding));
		composite.dictAdd("ToUnicode", TextStream(*cmaps.to_unicode));
		composite.dictAdd("DescendantFonts", std::move(descendants));
		font = std::move(composite);
		return true;
	}

	// Poppler ignores a ToUnicode that is the name of the identity instead of a table.
	bool CompleteIdentity(Object &font) {
		static const std::string IDENTITY = "1 beginbfrange\n<0000><FFFF><0000>\nendbfrange\n";
		Object to_unicode = font.dictLookup("ToUnicode");
		if (!to_unicode.isName("Identity-H") && !to_unicode.isName("Identity-V")) {
			return false;
		}
		font.dictSet("ToUnicode", TextStream(IDENTITY));
		return true;
	}

	bool CompleteComposite(Object &font) {
		const bool repaired = RepairToUnicode(font);
		return CompleteCJKFont(font) || CompleteIdentity(font) || CompleteFromFontFile(font) || repaired;
	}

	void KeepFont(const Object &font) {
		KeepDecompressed(font, "ToUnicode");
		// Poppler reads the font file itself only for the encoding of a Type 1 font.
		Object descriptor = font.dictLookup("FontDescriptor");
		if (font.dictLookup("Subtype").isName("Type1") && descriptor.isDict()) {
			KeepDecompressed(descriptor, "FontFile");
			KeepDecompressed(descriptor, "FontFile3");
		}
	}

	void KeepFonts(Dict *resources, int depth = 0) {
		if (!resources || depth > 8) {
			return;
		}
		Object fonts = resources->lookup("Font");
		bool changed = false;
		for (int i = 0; fonts.isDict() && i < fonts.dictGetLength(); i++) {
			const Object &reference = fonts.getDict()->getValNF(i);
			if (reference.isRef() && !visited.insert(reference.getRefNum()).second) {
				continue;
			}
			Object font = fonts.getDict()->getVal(i);
			if (font.isDict()) {
				KeepFont(font);
				if (font.dictLookup("Subtype").isName("Type0") ? CompleteComposite(font) : CompleteGBKFont(font)) {
					if (reference.isRef()) {
						doc.getXRef()->setModifiedObject(&font, reference.getRef());
					} else {
						fonts.dictSet(fonts.getDict()->getKey(i), std::move(font));
						changed = true;
					}
				}
			}
		}
		const Object &fonts_reference = resources->lookupNF("Font");
		if (changed && fonts_reference.isRef()) {
			doc.getXRef()->setModifiedObject(&fonts, fonts_reference.getRef());
		}
		Object forms = resources->lookup("XObject");
		for (int i = 0; forms.isDict() && i < forms.dictGetLength(); i++) {
			const Object &reference = forms.getDict()->getValNF(i);
			if (!reference.isRef() || !visited.insert(reference.getRefNum()).second) {
				continue;
			}
			Object form = forms.getDict()->getVal(i);
			if (form.isStream() && form.getStream()->getDict()->lookup("Subtype").isName("Form")) {
				Object nested = form.getStream()->getDict()->lookup("Resources");
				KeepFonts(nested.isDict() ? nested.getDict() : nullptr, depth + 1);
			}
		}
	}
};

void LimitHeight(Word &word) {
	static constexpr double MAX_TYPE_HEIGHT = 2.0;
	const double height = word.rotation % 2 == 0 ? word.y1 - word.y0 : word.x1 - word.x0;
	if (word.has_font && word.font_size > 0 && height > MAX_TYPE_HEIGHT * word.font_size) {
		SetTypeSize(word, word.font_size, 0.95, 0.35); // what Poppler takes for a font that gives no height
	}
}

PageReader::PageReader(const std::string &bytes, const std::string &password) : bytes(bytes), password(password) {
}

PageReader::~PageReader() = default;

PageReader::State &PageReader::Open() {
	if (!state) {
		state = std::make_unique<State>(bytes, password);
	}
	return *state;
}

bool PageReader::HasPageLabels() {
	auto &doc = Open().doc;
	if (!doc.isOk()) {
		return false;
	}
	Object catalog = doc.getXRef()->getCatalog();
	return catalog.isDict() && catalog.dictLookup("PageLabels").isDict();
}

bool PageReader::ShowsMoreThanText(int page_index) {
	auto &doc = Open().doc;
	return !doc.isOk() || pdf_page::ShowsMoreThanText(doc, page_index);
}

double PageReader::ScanDotsPerInch(int page_index) {
	auto &doc = Open().doc;
	return doc.isOk() ? pdf_page::ScanDotsPerInch(doc, page_index) : 0.0;
}

std::vector<Word> PageReader::Words(int page_index) {
	std::vector<Word> words;
	auto &doc = Open().doc;
	Page *page = doc.isOk() ? doc.getPage(page_index + 1) : nullptr;
	if (!page) {
		return words;
	}
	state->KeepFonts(page->getResourceDict());
	// The same settings as poppler-cpp's page::text_list(): reading order, 72 dpi, no
	// extra rotation.
	WordOutput output;
	doc.displayPageSlice(&output, page_index + 1, 72, 72, /*rotate=*/0, /*useMediaBox=*/false, /*crop=*/false,
	                     /*printing=*/false, -1, -1, -1, -1, [](void *) { return pdf_interrupt::IsCancelled(); });
	pdf_interrupt::Check(); // the page is not complete then
	state->rules = output.TakeRules();
	state->dots = output.TakeDots();
	state->letter_shapes = output.LetterShapes();
	state->rules_page = page_index;
	auto list = output.makeWordList();
	if (!list) {
		return words;
	}
	std::map<const TextFontInfo *, FontStyle> styles;
	ForEachWord(*list, [&](const TextWord &source) {
		Word word;
		word.text = WithoutSoftHyphens(JoinNegations(TakeText(source.getText())), source);
		source.getBBox(&word.x0, &word.y0, &word.x1, &word.y1);
		word.has_font = true;
		word.font_size = source.getFontSize();
		word.baseline = source.getBaseline();
		word.drawn_at = source.getCharPos();
		word.rotation = source.getRotation();
		if (const double size = output.SizeAt(source.getCharPos())) {
			SetTypeSize(word, size);
		}
		word.has_space_after = source.hasSpaceAfter();
		word.space_drawn_before = output.SpaceBefore(source.getCharPos());
		word.space_drawn_after = output.SpaceAfter(source.getCharPos() + source.getCharLen());
		if (source.getLength() > 0) {
			const int letter = FirstLetter(source);
			if (const GooString *name = source.getFontName(letter)) {
				word.font_name = FontNameText(name->toStr());
			}
			if (const TextFontInfo *font = source.getFontInfo(letter)) {
				auto known = styles.find(font);
				if (known == styles.end()) {
					known = styles.emplace(font, StyleOf(*font)).first;
				}
				word.style = known->second;
				// The letters of Chinese, Japanese and Korean have one width in every font.
				const Unicode character = *source.getChar(letter);
				word.style.monospaced = word.style.monospaced && !(character >= 0x2E80 && character < 0xE000);
			}
		}
		words.push_back(std::move(word));
	});
	FindVerticalText(words);
	ToLogicalOrder(words);
	return words;
}

const std::vector<Rule> &PageReader::Rules(int page_index) {
	if (Open().rules_page != page_index) {
		state->rules.clear();
		state->dots.clear();
		state->letter_shapes = 0;
		Words(page_index);
	}
	return state->rules;
}

const std::vector<Dot> &PageReader::Dots(int page_index) {
	Rules(page_index);
	return state->dots;
}

size_t PageReader::LetterShapes(int page_index) {
	Rules(page_index);
	return state->letter_shapes;
}

} // namespace pdf_page
} // namespace duckdb
