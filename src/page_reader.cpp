// The words of a page, read through Poppler's private API in one pass (C++20 TU).
//
// MUST NOT include duckdb.hpp, for the reason given in poppler_private_ops.cpp.

#include "page_reader.hpp"
#include "glyph_names.hpp"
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
#include <optional>
#include <set>
#include <type_traits>
#include <utility>

namespace duckdb {
namespace pdf_page {

namespace {

// Fonts beyond this many decompressed bytes per document are left to Poppler, which
// decompresses them on every page they appear on.
constexpr size_t MAX_KEPT_STREAM_BYTES = 64 * 1024 * 1024;

std::optional<GooString> OptionalPassword(const std::string &password) {
	return password.empty() ? std::optional<GooString>() : std::optional<GooString>(GooString(password));
}

// Object takes a raw Stream pointer up to Poppler 25 and a unique_ptr after it.
template <class OBJECT = Object>
OBJECT StreamObject(std::unique_ptr<MemStream> stream) {
	if constexpr (std::is_constructible_v<OBJECT, std::unique_ptr<Stream>>) {
		return OBJECT(std::unique_ptr<Stream>(std::move(stream)));
	} else {
		return OBJECT(static_cast<Stream *>(stream.release()));
	}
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
	style.bold = font.isBold() || contains({"bold", "black", "heavy"}) || tex.rfind("bx", 0) == 0;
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

// A filled rectangle no thicker than this is a rule drawn as a rectangle.
constexpr double MAX_FILLED_RULE_THICKNESS = 3.0;

// Turns painted paths into rules, cut to what the clip path leaves visible.
class RuleCollector {
public:
	std::vector<Rule> rules;

	void Stroke(const GfxState &state) {
		ForEachSubpath(state, [&](const std::vector<Point> &points) {
			for (size_t i = 1; i < points.size(); i++) {
				if (!points[i].curved) {
					Add(state, points[i - 1], points[i]);
				}
			}
		});
	}

	void Fill(const GfxState &state) {
		ForEachSubpath(state, [&](const std::vector<Point> &points) {
			if (!IsRectangle(points)) {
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
		drawn.push_back({position, length == 1 && (unicode[0] == 0x20 || unicode[0] == 0xA0)});
		position += bytes;
		TextOutputDev::drawChar(state, x, y, dx, dy, origin_x, origin_y, code, bytes, unicode, length);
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

	// A character's position counts the bytes of text drawn before it, as TextWord does.
	bool SpaceBefore(int character) const {
		auto at = Find(character);
		return at != drawn.begin() && at != drawn.end() && std::prev(at)->is_space;
	}
	bool SpaceAfter(int character) const {
		auto at = Find(character);
		return at != drawn.end() && std::next(at) != drawn.end() && std::next(at)->is_space;
	}

private:
	struct DrawnCharacter {
		int position;
		bool is_space;
	};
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
	std::vector<DrawnCharacter> drawn; // by position
	int position = 0;
};

} // namespace

struct PageReader::State {
	std::deque<std::vector<unsigned char>> kept; // backs the streams put into the document
	size_t kept_bytes = 0;
	std::set<int> visited; // object numbers of the fonts, forms and streams already seen
	PDFDoc doc;
	std::vector<Rule> rules; // of `rules_page`
	int rules_page = -1;

	State(const std::string &bytes, const std::string &password)
	    : doc(new MemStream(bytes.data(), 0, static_cast<Goffset>(bytes.size()), Object::null()),
	          OptionalPassword(password), OptionalPassword(password)) {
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
		for (int i = 0; fonts.isDict() && i < fonts.dictGetLength(); i++) {
			const Object &reference = fonts.dictGetValNF(i);
			if (reference.isRef() && !visited.insert(reference.getRefNum()).second) {
				continue;
			}
			Object font = fonts.dictGetVal(i);
			if (font.isDict()) {
				KeepFont(font);
			}
		}
		Object forms = resources->lookup("XObject");
		for (int i = 0; forms.isDict() && i < forms.dictGetLength(); i++) {
			const Object &reference = forms.dictGetValNF(i);
			if (!reference.isRef() || !visited.insert(reference.getRefNum()).second) {
				continue;
			}
			Object form = forms.dictGetVal(i);
			if (form.isStream() && form.streamGetDict()->lookup("Subtype").isName("Form")) {
				Object nested = form.streamGetDict()->lookup("Resources");
				KeepFonts(nested.isDict() ? nested.getDict() : nullptr, depth + 1);
			}
		}
	}
};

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

// Poppler asks this while it works through a page. An exception must not pass through it.
static bool IsInterrupted(void *) {
	try {
		pdf_interrupt::Check();
		return false;
	} catch (...) {
		return true;
	}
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
	                     /*printing=*/false, -1, -1, -1, -1, IsInterrupted);
	pdf_interrupt::Check(); // the page is not complete then
	state->rules = output.TakeRules();
	state->rules_page = page_index;
	auto list = output.makeWordList();
	if (!list) {
		return words;
	}
	std::map<const TextFontInfo *, FontStyle> styles;
	ForEachWord(*list, [&](const TextWord &source) {
		Word word;
		word.text = JoinNegations(TakeText(source.getText()));
		source.getBBox(&word.x0, &word.y0, &word.x1, &word.y1);
		word.has_font = true;
		word.font_size = source.getFontSize();
		word.baseline = source.getBaseline();
		word.drawn_at = source.getCharPos();
		word.rotation = source.getRotation();
		word.has_space_after = source.hasSpaceAfter();
		word.space_drawn_before = output.SpaceBefore(source.getCharPos());
		word.space_drawn_after = output.SpaceAfter(source.getCharPos() + source.getCharLen());
		if (source.getLength() > 0) {
			if (const GooString *name = source.getFontName(0)) {
				word.font_name = name->toStr();
			}
			if (const TextFontInfo *font = source.getFontInfo(0)) {
				auto known = styles.find(font);
				if (known == styles.end()) {
					known = styles.emplace(font, StyleOf(*font)).first;
				}
				word.style = known->second;
			}
		}
		words.push_back(std::move(word));
	});
	return words;
}

const std::vector<Rule> &PageReader::Rules(int page_index) {
	if (Open().rules_page != page_index) {
		state->rules.clear();
		Words(page_index);
	}
	return state->rules;
}

} // namespace pdf_page
} // namespace duckdb
