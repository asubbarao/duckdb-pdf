// Characters for glyph names that Poppler does not know.
#include "glyph_names.hpp"

#include <unordered_map>

namespace duckdb {
namespace pdf_page {

namespace {

const std::unordered_map<std::string, char32_t> CHARACTERS = {
    // Brackets, whole. The large sizes add a suffix to these names.
    {"parenleft", U'('},
    {"parenright", U')'},
    {"bracketleft", U'['},
    {"bracketright", U']'},
    {"braceleft", U'{'},
    {"braceright", U'}'},
    {"angbracketleft", 0x27E8},
    {"angbracketright", 0x27E9},
    {"floorleft", 0x230A},
    {"floorright", 0x230B},
    {"ceilingleft", 0x2308},
    {"ceilingright", 0x2309},
    {"slash", U'/'},
    {"backslash", U'\\'},
    // Brackets built from pieces.
    {"parenlefttp", 0x239B},
    {"parenleftex", 0x239C},
    {"parenleftbt", 0x239D},
    {"parenrighttp", 0x239E},
    {"parenrightex", 0x239F},
    {"parenrightbt", 0x23A0},
    {"bracketlefttp", 0x23A1},
    {"bracketleftex", 0x23A2},
    {"bracketleftbt", 0x23A3},
    {"bracketrighttp", 0x23A4},
    {"bracketrightex", 0x23A5},
    {"bracketrightbt", 0x23A6},
    {"bracelefttp", 0x23A7},
    {"braceleftmid", 0x23A8},
    {"braceleftbt", 0x23A9},
    {"braceex", 0x23AA},
    {"bracerighttp", 0x23AB},
    {"bracerightmid", 0x23AC},
    {"bracerightbt", 0x23AD},
    {"bracehtipdownleft", 0xFE37},
    {"bracehtipdownright", 0xFE37},
    {"bracehtipupleft", 0xFE38},
    {"bracehtipupright", 0xFE38},
    {"vextendsingle", 0x2223},
    {"vextenddouble", 0x2225},
    // Large operators.
    {"summation", 0x2211},
    {"product", 0x220F},
    {"coproduct", 0x2210},
    {"integral", 0x222B},
    {"contintegral", 0x222E},
    {"union", 0x22C3},
    {"intersection", 0x22C2},
    {"unionmulti", 0x2A04},
    {"unionsq", 0x2A06},
    {"logicaland", 0x22C0},
    {"logicalor", 0x22C1},
    {"circledot", 0x2A00},
    {"circleplus", 0x2A01},
    {"circlemultiply", 0x2A02},
    {"radical", 0x221A},
    {"tildewide", 0x02DC},
    {"tildewider", 0x02DC},
    {"tildewidest", 0x02DC},
    {"hatwide", 0x02C6},
    {"hatwider", 0x02C6},
    {"hatwidest", 0x02C6},
    // Signs of the symbol font.
    {"prime", 0x2032},
    {"bardbl", 0x2016},
    {"negationslash", 0x0338},
    {"mapsto", 0x21A6},
    {"owner", 0x220B},
    {"triangle", 0x25B3},
    {"triangleinv", 0x25BD},
    {"diamondmath", 0x22C4},
    {"asteriskmath", 0x2217},
    {"circleminus", 0x2296},
    {"circledivide", 0x2298},
    {"circlecopyrt", 0x25EF},
    {"equivasymptotic", 0x224D},
    {"reflexsubset", 0x2286},
    {"reflexsuperset", 0x2287},
    {"precedesequal", 0x2AAF},
    {"followsequal", 0x2AB0},
    {"precedes", 0x227A},
    {"follows", 0x227B},
    {"lessmuch", 0x226A},
    {"greatermuch", 0x226B},
    {"similarequal", 0x2243},
    {"arrownortheast", 0x2197},
    {"arrowsoutheast", 0x2198},
    {"arrownorthwest", 0x2196},
    {"arrowsouthwest", 0x2199},
    {"arrowdbldown", 0x21D3},
    {"arrowdblup", 0x21D1},
    {"arrowdblbothv", 0x21D5},
    {"latticetop", 0x22A4},
    {"turnstileleft", 0x22A2},
    {"turnstileright", 0x22A3},
    {"wreathproduct", 0x2240},
    {"nabla", 0x2207},
    {"subsetsqequal", 0x2291},
    {"supersetsqequal", 0x2292},
    {"section", 0x00A7},
    {"club", 0x2663},
    {"diamond", 0x2662},
    {"heart", 0x2661},
    {"spade", 0x2660},
    // Signs of the letter font.
    {"arrowhookleft", 0x21AA},
    {"arrowhookright", 0x21A9},
    {"harpoonleftup", 0x21BC},
    {"harpoonleftdown", 0x21BD},
    {"harpoonrightup", 0x21C0},
    {"harpoonrightdown", 0x21C1},
    {"triangleright", 0x25B7},
    {"triangleleft", 0x25C1},
    {"lscript", 0x2113},
    {"dotlessj", 0x0237},
    {"flat", 0x266D},
    {"natural", 0x266E},
    {"sharp", 0x266F},
    {"slurbelow", 0x2323},
    {"slurabove", 0x2322},
    {"epsilon1", 0x03B5},
    {"rho1", 0x03F1},
    {"sigma1", 0x03C2},
    {"theta1", 0x03D1},
    {"pi1", 0x03D6},
    // Signs of the American Mathematical Society's fonts.
    {"square", 0x25A1},
    {"squaresolid", 0x25A0},
    {"squaredot", 0x22A1},
    {"squareplus", 0x229E},
    {"squaremultiply", 0x22A0},
    {"measuredangle", 0x2221},
    {"sphericalangle", 0x2222},
    {"lozenge", 0x25CA},
    {"lozengesolid", 0x29EB},
    {"star", 0x22C6},
    {"trianglesolid", 0x25B2},
    {"triangleleftequal", 0x22B4},
    {"trianglerightequal", 0x22B5},
    {"lessorequalslant", 0x2A7D},
    {"greaterorequalslant", 0x2A7E},
    {"lessorsimilar", 0x2272},
    {"greaterorsimilar", 0x2273},
    {"lessorapproxeql", 0x2A85},
    {"greaterorapproxeql", 0x2A86},
    {"therefore", 0x2234},
    {"because", 0x2235},
    {"checkmark", 0x2713},
    {"maltesecross", 0x2720},
    {"notequal", 0x2260},
    {"notless", 0x226E},
    {"notgreater", 0x226F},
    {"notlessequal", 0x2270},
    {"notgreaterequal", 0x2271},
    {"notbar", 0x2224},
    {"notparallel", 0x2226},
    {"notsubsetequal", 0x2288},
    {"notsupersetequal", 0x2289},
    {"subsetnotequal", 0x228A},
    {"supersetnotequal", 0x228B},
    {"notexistential", 0x2204},
    {"notarrowright", 0x219B},
    {"notarrowleft", 0x219A},
    {"emptyset", 0x2205},
    {"multicloseleft", 0x22C9},
    {"multicloseright", 0x22CA},
    {"planckover2pi", 0x210F},
    {"planckover2pi1", 0x210F},
    {"forces", 0x22A9},
    {"satisfies", 0x22A8},
    {"arrowdblleft", 0x21D0},
    {"arrowdblright", 0x21D2},
    {"arrowdblboth", 0x21D4},
};

const std::unordered_map<std::string, std::string> NEGATED = {
    {"=", "≠"}, {"<", "≮"}, {">", "≯"}, {"∈", "∉"}, {"∋", "∌"}, {"∣", "∤"}, {"∥", "∦"}, {"∼", "≁"},
    {"≃", "≄"}, {"≅", "≇"}, {"≈", "≉"}, {"≡", "≢"}, {"≤", "≰"}, {"≥", "≱"}, {"⊂", "⊄"}, {"⊃", "⊅"},
    {"⊆", "⊈"}, {"⊇", "⊉"}, {"⊢", "⊬"}, {"∃", "∄"}, {"→", "↛"}, {"←", "↚"}, {"⇒", "⇏"}, {"⇐", "⇍"},
};

char32_t Lookup(const std::string &name) {
	auto entry = CHARACTERS.find(name);
	return entry == CHARACTERS.end() ? 0 : entry->second;
}

std::string NegatedCharacter(const std::string &character) {
	auto entry = NEGATED.find(character);
	return entry == NEGATED.end() ? std::string() : entry->second;
}

} // namespace

char32_t CharacterFromGlyphName(const std::string &name) {
	if (char32_t character = Lookup(name)) {
		return character;
	}
	for (const std::string suffix : {"display", "text", "bigg", "Bigg", "big", "Big"}) {
		if (name.size() > suffix.size() && name.compare(name.size() - suffix.size(), suffix.size(), suffix) == 0) {
			return Lookup(name.substr(0, name.size() - suffix.size()));
		}
	}
	return 0;
}

std::string JoinNegations(std::string text) {
	static const std::string SLASH = "\xCC\xB8"; // U+0338
	for (size_t at = text.find(SLASH); at != std::string::npos; at = text.find(SLASH, at + 1)) {
		const size_t next = at + SLASH.size();
		const auto lead = next < text.size() ? static_cast<unsigned char>(text[next]) : 0;
		const size_t bytes = lead < 0x80 ? 1 : lead < 0xE0 ? 2 : lead < 0xF0 ? 3 : 4;
		if (lead == 0 || next + bytes > text.size()) {
			break;
		}
		const std::string negated = NegatedCharacter(text.substr(next, bytes));
		if (!negated.empty()) {
			text.replace(at, SLASH.size() + bytes, negated);
		}
	}
	return text;
}

} // namespace pdf_page
} // namespace duckdb
