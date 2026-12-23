// PDF/A rules about fonts: each is in the file, complete, and agrees with its dictionary.
#include "pdfa_font.hpp"
#include "pdfa_lexer.hpp"

#include <qpdf/Buffer.hh>

#include <cmath>

namespace pdf_pdfa {

static const Rule FONT_DICTIONARY = {"6.3.2", "6.2.11.2",
                                     "A font dictionary has the entries that the PDF standard requires"};
static const Rule FONT_FILE_TYPE = {"6.3.2", "6.2.11.2", "An embedded font program is of a permitted type"};
static const Rule FONT_PROGRAM = {"6.3.2", "6.2.11.2", "An embedded font program can be read"};
static const Rule CID_SYSTEM = {"6.3.3.1", "6.2.11.3.1",
                                "A composite font and its CMap are for the same character collection"};
static const Rule CID_TO_GID = {"6.3.3.2", "6.2.11.3.2",
                                "A TrueType CID font has a CIDToGIDMap that is a stream or Identity"};
static const Rule CMAP_EMBEDDED = {"6.3.3.3", "6.2.11.3.3", "A CMap that is not predefined is embedded"};
static const Rule CMAP_DIRECTION = {"6.3.3.3", "6.2.11.3.3", "An embedded CMap and its dictionary agree on WMode"};
static const Rule CMAP_PARENT = {nullptr, "6.2.11.3.3", "An embedded CMap refers only to predefined CMaps"};
static const Rule CID_LIMIT = {"6.1.12", "6.1.13", "Character identifiers are at most 65535"};
static const Rule EMBEDDED = {"6.3.4", "6.2.11.4.1", "Fonts for visible text are embedded"};
static const Rule GLYPH_PRESENT = {"6.3.5", "6.2.11.4.1", "An embedded font has every glyph that the text uses"};
static const Rule CHAR_SET = {"6.3.5", "6.2.11.4.2", "The CharSet of a Type 1 subset lists its glyphs"};
static const Rule CID_SET = {"6.3.5", "6.2.11.4.2", "The CIDSet of a CID font subset lists its characters"};
static const Rule WIDTHS = {"6.3.6", "6.2.11.5", "Glyph widths in the dictionary and in the font program agree"};
static const Rule TRUETYPE_ENCODING = {"6.3.7", "6.2.11.6",
                                       "A TrueType font for ordinary text has MacRoman or WinAnsi encoding"};
static const Rule TRUETYPE_SYMBOLIC = {"6.3.7", "6.2.11.6", "A symbolic TrueType font has no Encoding"};
static const Rule TRUETYPE_CMAP = {"6.3.7", "6.2.11.6", "The cmap table of a TrueType font fits the way it is used"};
static const Rule NO_NOTDEF = {nullptr, "6.2.11.8", "The text does not use the .notdef glyph"};
static const Rule HAS_UNICODE = {nullptr, "6.2.11.7.2", "Every character has a Unicode value"};
static const Rule UNICODE_VALUE = {nullptr, "6.2.11.7.2", "The Unicode values are not 0, FEFF or FFFE"};

static FT_Library Library() {
	// Used under the qpdf lock, and kept for the life of the process.
	static FT_Library library = nullptr;
	if (!library) {
		FT_Init_FreeType(&library);
	}
	return library;
}

FontChecker::FontChecker(Checker &checker) : checker(checker) {
}

FontChecker::~FontChecker() = default;

static bool IsStandardFont(const std::string &name) {
	static const std::set<std::string> names = {
	    "Courier",        "Courier-Bold",      "Courier-Oblique",  "Courier-BoldOblique",  "Helvetica",
	    "Helvetica-Bold", "Helvetica-Oblique", "Symbol",           "ZapfDingbats",         "Times-Roman",
	    "Times-Bold",     "Times-Italic",      "Times-BoldItalic", "Helvetica-BoldOblique"};
	return names.count(name) > 0;
}

static bool IsPredefinedCMap(const std::string &name, int part) {
	static const std::set<std::string> names = {"GB-EUC-H",
	                                            "GB-EUC-V",
	                                            "GBpc-EUC-H",
	                                            "GBpc-EUC-V",
	                                            "GBK-EUC-H",
	                                            "GBK-EUC-V",
	                                            "GBKp-EUC-H",
	                                            "GBKp-EUC-V",
	                                            "GBK2K-H",
	                                            "GBK2K-V",
	                                            "UniGB-UCS2-H",
	                                            "UniGB-UCS2-V",
	                                            "UniGB-UTF16-H",
	                                            "UniGB-UTF16-V",
	                                            "B5pc-H",
	                                            "B5pc-V",
	                                            "HKscs-B5-H",
	                                            "HKscs-B5-V",
	                                            "ETen-B5-H",
	                                            "ETen-B5-V",
	                                            "ETenms-B5-H",
	                                            "ETenms-B5-V",
	                                            "CNS-EUC-H",
	                                            "CNS-EUC-V",
	                                            "UniCNS-UCS2-H",
	                                            "UniCNS-UCS2-V",
	                                            "UniCNS-UTF16-H",
	                                            "UniCNS-UTF16-V",
	                                            "83pv-RKSJ-H",
	                                            "90ms-RKSJ-H",
	                                            "90ms-RKSJ-V",
	                                            "90msp-RKSJ-H",
	                                            "90msp-RKSJ-V",
	                                            "90pv-RKSJ-H",
	                                            "Add-RKSJ-H",
	                                            "Add-RKSJ-V",
	                                            "EUC-H",
	                                            "EUC-V",
	                                            "Ext-RKSJ-H",
	                                            "Ext-RKSJ-V",
	                                            "H",
	                                            "V",
	                                            "UniJIS-UCS2-H",
	                                            "UniJIS-UCS2-V",
	                                            "UniJIS-UCS2-HW-H",
	                                            "UniJIS-UCS2-HW-V",
	                                            "UniJIS-UTF16-H",
	                                            "UniJIS-UTF16-V",
	                                            "KSC-EUC-H",
	                                            "KSC-EUC-V",
	                                            "KSCms-UHC-H",
	                                            "KSCms-UHC-V",
	                                            "KSCms-UHC-HW-H",
	                                            "KSCms-UHC-HW-V",
	                                            "KSCpc-EUC-H",
	                                            "UniKS-UCS2-H",
	                                            "UniKS-UCS2-V",
	                                            "UniKS-UTF16-H",
	                                            "UniKS-UTF16-V"};
	return name == "Identity-H" || name == "Identity-V" || (part > 1 && names.count(name) > 0);
}

static bool IsSubset(const std::string &name) {
	return name.size() > 7 && name[6] == '+' && name.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZ") == 6;
}

static void CheckDictionary(Checker &checker, FontChecker::Font &font, int page) {
	static const std::set<std::string> kinds = {"Type1", "MMType1", "TrueType", "Type3", "Type0"};
	auto broken = [&](const std::string &detail) {
		checker.Broken(FONT_DICTIONARY, font.name + ": " + detail, font.dict, page);
	};
	if (!font.dict.getKey("/Type").isNameAndEquals("/Font")) {
		broken("Type is not Font");
	}
	if (!kinds.count(font.subtype)) {
		broken("Subtype is " + font.dict.getKey("/Subtype").unparse());
	}
	if (font.name.empty() && font.subtype != "Type3") {
		broken("no BaseFont");
	}
	if (!font.composite && !(IsStandardFont(font.name) && !font.file.isStream())) {
		auto first = font.dict.getKey("/FirstChar"), last = font.dict.getKey("/LastChar"),
		     widths = font.dict.getKey("/Widths");
		if (!first.isInteger() || !last.isInteger()) {
			broken("no FirstChar or LastChar");
		} else if (!widths.isArray() || widths.getArrayNItems() != last.getIntValue() - first.getIntValue() + 1) {
			broken("Widths does not fit FirstChar and LastChar");
		}
	}
	if (font.file.isStream()) {
		if (!font.face) {
			checker.Broken(FONT_PROGRAM, font.name, font.dict, page);
		}
		auto type = font.file.getDict().getKey("/Subtype");
		const std::string name = type.isName() ? type.getName() : "";
		if (!type.isNull() && name != "/Type1C" && name != "/CIDFontType0C" &&
		    !(name == "/OpenType" && checker.part > 1)) {
			checker.Broken(FONT_FILE_TYPE, font.name + ": " + type.unparse(), font.dict, page);
		}
	}
}

static std::string SystemInfo(QPDFObjectHandle holder, const char *key) {
	auto value = holder.getKeyIfDict("/CIDSystemInfo").getKeyIfDict(key);
	return value.isString() ? value.getStringValue() : "";
}

static void CheckComposite(Checker &checker, FontChecker::Font &font, int page) {
	auto encoding = font.dict.getKey("/Encoding");
	const auto &cmap = font.cmap;
	if (!IsPredefinedCMap(cmap.name, checker.part) && !cmap.embedded) {
		checker.Broken(CMAP_EMBEDDED, font.name + ": " + cmap.name, font.dict, page);
	}
	if (cmap.embedded) {
		auto dict = encoding.getDict();
		auto direction = dict.getKey("/WMode");
		if ((direction.isInteger() && direction.getIntValue() == 1) != cmap.vertical) {
			checker.Broken(CMAP_DIRECTION, font.name, encoding, page);
		}
		auto parent = dict.getKey("/UseCMap");
		const std::string parent_name = parent.isStream() ? parent.getDict().getKey("/CMapName").unparse().substr(1)
		                                : parent.isName() ? parent.getName().substr(1)
		                                                  : cmap.parent;
		if (!parent_name.empty() && !IsPredefinedCMap(parent_name, 2)) {
			checker.Broken(CMAP_PARENT, font.name + ": " + parent_name, encoding, page);
		}
		if (cmap.largest_cid > 65535) {
			checker.Broken(CID_LIMIT, font.name + ": " + std::to_string(cmap.largest_cid), encoding, page);
		}
		if (cmap.name != "Identity-H" && cmap.name != "Identity-V") {
			for (const char *key : {"/Registry", "/Ordering"}) {
				if (SystemInfo(dict, key) != SystemInfo(font.program, key) || SystemInfo(dict, key).empty()) {
					checker.Broken(CID_SYSTEM,
					               font.name + ": " + SystemInfo(font.program, key) + " and " + SystemInfo(dict, key),
					               font.dict, page);
				}
			}
			auto supplement = font.program.getKeyIfDict("/CIDSystemInfo").getKeyIfDict("/Supplement");
			auto cmap_supplement = dict.getKey("/CIDSystemInfo").getKeyIfDict("/Supplement");
			if (checker.part > 1 && supplement.isInteger() && cmap_supplement.isInteger() &&
			    supplement.getIntValue() > cmap_supplement.getIntValue()) {
				checker.Broken(CID_SYSTEM, font.name + ": newer supplement than its CMap", font.dict, page);
			}
		}
	} else if (cmap.name != "Identity-H" && cmap.name != "Identity-V") {
		static const std::vector<std::pair<const char *, const char *>> collections = {
		    {"GB", "GB1"}, {"B5", "CNS1"}, {"CNS", "CNS1"}, {"KS", "Korea1"}};
		std::string expected = "Japan1";
		for (auto &collection : collections) {
			if (cmap.name.find(collection.first) != std::string::npos) {
				expected = collection.second;
				break;
			}
		}
		if (SystemInfo(font.program, "/Ordering") != expected || SystemInfo(font.program, "/Registry") != "Adobe") {
			checker.Broken(CID_SYSTEM, font.name + ": " + SystemInfo(font.program, "/Ordering") + " with " + cmap.name,
			               font.dict, page);
		}
	}
}

static void CheckGlyphMap(Checker &checker, FontChecker::Font &font, int page) {
	if (!font.program.getKeyIfDict("/Subtype").isNameAndEquals("/CIDFontType2")) {
		return;
	}
	auto map = font.program.getKey("/CIDToGIDMap");
	if (!map.isStream() && !map.isNameAndEquals("/Identity") && (checker.part == 1 || font.file.isStream())) {
		checker.Broken(CID_TO_GID, font.name + ": " + map.unparse(), font.dict, page);
	}
}

// d0 or d1 in the drawing of a Type 3 glyph gives its width.
static void CheckType3Width(Checker &checker, FontChecker::Font &font, unsigned code, int page) {
	auto drawing = font.dict.getKey("/CharProcs").getKeyIfDict("/" + font.GlyphName(code));
	if (!drawing.isStream()) {
		return;
	}
	const auto data = drawing.getStreamData(qpdf_dl_generalized);
	const std::string text(reinterpret_cast<const char *>(data->getBuffer()), data->getSize());
	Lexer lexer(text);
	const auto width = lexer.Next();
	auto token = width;
	while (token.IsNumber()) {
		token = lexer.Next();
	}
	const double in_dictionary = font.WidthInDictionary(code, -1);
	if ((token.text == "d0" || token.text == "d1") && in_dictionary >= 0 &&
	    std::fabs(width.Number() - in_dictionary) > 1.0) {
		checker.Broken(WIDTHS,
		               "character " + std::to_string(code) + " is " + std::to_string(std::lround(in_dictionary)) +
		                   " wide, in the program " + std::to_string(std::lround(width.Number())),
		               font.dict, page);
	}
}

static void CheckTrueType(Checker &checker, FontChecker::Font &font, int page) {
	int tables = 0;
	bool symbol_table = false;
	for (int i = 0; font.face && i < font.face->num_charmaps; i++) {
		// FreeType can add a Unicode table made from glyph names; that one is not in the file.
		if (FT_Get_CMap_Format(font.face->charmaps[i]) >= 0) {
			tables++;
			symbol_table |= font.face->charmaps[i]->platform_id == 3 && font.face->charmaps[i]->encoding_id == 0;
		}
	}
	const std::string base = font.BaseEncoding();
	if (font.symbolic) {
		if (font.dict.hasKey("/Encoding")) {
			checker.Broken(TRUETYPE_SYMBOLIC, font.name, font.dict, page);
		}
		if (font.face && tables != 1 && !(symbol_table && checker.part > 1)) {
			checker.Broken(TRUETYPE_CMAP, font.name + ": symbolic, " + std::to_string(tables) + " tables", font.dict,
			               page);
		}
		return;
	}
	const auto differences = font.Differences();
	bool differences_fit = differences.empty();
	if (checker.part > 1 && !differences.empty()) {
		bool unicode_table = false;
		for (int i = 0; font.face && i < font.face->num_charmaps; i++) {
			unicode_table |= font.face->charmaps[i]->platform_id == 3 && font.face->charmaps[i]->encoding_id == 1;
		}
		differences_fit = unicode_table || !font.face;
		for (auto &difference : differences) {
			differences_fit = differences_fit && IsAdobeGlyphName(difference.second);
		}
	}
	if ((base != "MacRomanEncoding" && base != "WinAnsiEncoding") || !differences_fit) {
		checker.Broken(TRUETYPE_ENCODING, font.name + ": " + (base.empty() ? "no encoding" : base), font.dict, page);
	}
	if (checker.part > 1 && font.face && tables <= (symbol_table ? 1 : 0)) {
		checker.Broken(TRUETYPE_CMAP, font.name + ": " + std::to_string(tables) + " tables", font.dict, page);
	}
}

static bool ListsName(const std::string &char_set, const std::string &name) {
	const std::string names = char_set + "/", wanted = "/" + name;
	for (size_t at = names.find(wanted); at != std::string::npos; at = names.find(wanted, at + 1)) {
		const char next = names[at + wanted.size()];
		if (next == '/' || next == ' ') {
			return true;
		}
	}
	return false;
}

// Part 2 wants every glyph of the program in the CharSet.
static void CheckCharSet(Checker &checker, FontChecker::Font &font, int page) {
	auto list = font.descriptor.getKeyIfDict("/CharSet");
	if (!list.isString()) {
		if (checker.part == 1) {
			checker.Broken(CHAR_SET, font.name + ": no CharSet", font.dict, page);
		}
		return;
	}
	if (checker.part == 1 || !font.face || !FT_HAS_GLYPH_NAMES(font.face)) {
		return;
	}
	for (FT_UInt glyph = 0; glyph < static_cast<FT_UInt>(font.face->num_glyphs); glyph++) {
		char name[128];
		if (FT_Get_Glyph_Name(font.face, glyph, name, sizeof(name)) == 0 && std::string(name) != ".notdef" &&
		    !ListsName(list.getStringValue(), name)) {
			checker.Broken(CHAR_SET, font.name + ": without " + name, font.dict, page);
			return;
		}
	}
}

// Part 1 is read as wanting the glyphs that the text uses.
static void CheckCharSetHas(Checker &checker, FontChecker::Font &font, unsigned code, int page) {
	auto list = font.descriptor.getKeyIfDict("/CharSet");
	if (checker.part != 1 || !list.isString() || !IsSubset(font.name) || font.GlyphOfCode(code) <= 0) {
		return;
	}
	const std::string name = font.GlyphName(code);
	if (!name.empty() && !ListsName(list.getStringValue(), name)) {
		checker.Broken(CHAR_SET, font.name + ": without " + name, font.dict, page);
	}
}

// Part 2 wants every glyph of the program in the CIDSet, part 1 is read as wanting what the text uses.
static void CheckCidSet(Checker &checker, FontChecker::Font &font, int page) {
	auto set = font.descriptor.getKeyIfDict("/CIDSet");
	if (!set.isStream()) {
		if (checker.part == 1) {
			checker.Broken(CID_SET, font.name + ": no CIDSet", font.dict, page);
		}
		return;
	}
	const auto data = set.getStreamData(qpdf_dl_generalized);
	font.has_cid_set = true;
	font.cid_set.assign(reinterpret_cast<const char *>(data->getBuffer()), data->getSize());
	if (checker.part == 1 || !font.face) {
		return;
	}
	for (long cid = 1; cid < 65536; cid++) {
		const long glyph = font.GlyphOfCid(cid);
		if (glyph <= 0 || font.InCidSet(cid)) {
			continue;
		}
		// A subset can keep the numbers of glyphs it dropped: those are empty and not counted.
		if (FT_Load_Glyph(font.face, static_cast<FT_UInt>(glyph), FT_LOAD_NO_SCALE | FT_LOAD_NO_HINTING) == 0 &&
		    font.face->glyph->outline.n_points > 0) {
			checker.Broken(CID_SET, font.name + ": without CID " + std::to_string(cid), font.dict, page);
			return;
		}
	}
}

static bool HasUnicode(Checker &checker, FontChecker::Font &font, unsigned code) {
	if (font.has_to_unicode) {
		return true;
	}
	if (font.composite) {
		static const std::set<std::string> collections = {"GB1", "CNS1", "Japan1", "Korea1"};
		return (IsPredefinedCMap(font.cmap.name, checker.part) && !font.cmap.identity) ||
		       (SystemInfo(font.program, "/Registry") == "Adobe" &&
		        collections.count(SystemInfo(font.program, "/Ordering")));
	}
	const std::string base = font.BaseEncoding();
	const bool named = base == "MacRomanEncoding" || base == "WinAnsiEncoding" || base == "MacExpertEncoding";
	if (font.Differences().count(code) || (!named && font.subtype != "TrueType" && font.symbolic)) {
		const std::string name = font.GlyphName(code);
		return name.empty() ? !font.symbolic : IsAdobeGlyphName(name);
	}
	return named || !font.symbolic;
}

static void CheckUnicode(Checker &checker, FontChecker::Font &font, unsigned code, int page) {
	if (checker.conformance == 'b') {
		return;
	}
	if (!HasUnicode(checker, font, code)) {
		checker.Broken(HAS_UNICODE, font.name + ": character " + std::to_string(code) + " without ToUnicode", font.dict,
		               page);
	}
	const auto value = font.to_unicode.find(code);
	if (value != font.to_unicode.end() && (value->second == 0 || value->second == 0xFEFF || value->second == 0xFFFE)) {
		checker.Broken(UNICODE_VALUE, font.name + ": character " + std::to_string(code), font.dict, page);
	}
}

static void CheckGlyph(Checker &checker, FontChecker::Font &font, unsigned code, long cid, bool invisible, int page) {
	if (!font.face) {
		return;
	}
	const long glyph = font.composite ? font.GlyphOfCid(cid) : font.GlyphOfCode(code);
	const std::string which = font.name + ": character " + std::to_string(code);
	if (glyph == 0 || (glyph == -1 && !font.composite)) {
		checker.Broken(NO_NOTDEF, which, font.dict, page);
	}
	if (glyph == FontChecker::Font::UNKNOWN || invisible) {
		return;
	}
	if (font.subtype == "Type1") {
		CheckCharSetHas(checker, font, code, page);
	}
	if (checker.part == 1 && glyph > 0 && font.has_cid_set && !font.InCidSet(cid)) {
		checker.Broken(CID_SET, font.name + ": without CID " + std::to_string(cid), font.dict, page);
	}
	if (glyph < 0 || (glyph == 0 && !(font.composite && cid == 0))) {
		checker.Broken(GLYPH_PRESENT, which, font.dict, page);
		return;
	}
	const double in_program = font.WidthInProgram(glyph);
	const double in_dictionary = font.WidthInDictionary(code, cid);
	if (in_program >= 0 && in_dictionary >= 0 && std::fabs(in_program - in_dictionary) > 1.0) {
		checker.Broken(WIDTHS,
		               which + " is " + std::to_string(std::lround(in_dictionary)) + " wide, in the program " +
		                   std::to_string(std::lround(in_program)),
		               font.dict, page);
	}
}

bool FontChecker::Show(QPDFObjectHandle dictionary, const std::string &text, bool invisible, int page) {
	if (!dictionary.isDictionary()) {
		return false;
	}
	auto &slot = fonts[dictionary.getObjGen()];
	if (!slot || !dictionary.isIndirect()) {
		slot.reset(new Font(Library(), dictionary));
	}
	Font &font = *slot;
	const bool first_use = !font.checked;
	if (first_use) {
		font.checked = true;
		CheckDictionary(checker, font, page);
		if (font.composite) {
			CheckComposite(checker, font, page);
		}
		if (font.subtype == "TrueType") {
			CheckTrueType(checker, font, page);
		}
		if (IsSubset(font.name) && font.subtype.find("Type1") != std::string::npos) {
			CheckCharSet(checker, font, page);
		} else if (IsSubset(font.name) && font.composite) {
			CheckCidSet(checker, font, page);
		}
	}
	if (!invisible && !text.empty() && !font.checked_visible) {
		font.checked_visible = true;
		CheckGlyphMap(checker, font, page);
		if (!font.file.isStream() && font.subtype != "Type3") {
			checker.Broken(EMBEDDED, font.name, font.dict, page);
		}
	}
	if (font.composite) {
		for (auto &character : font.cmap.Decode(text)) {
			if (!font.checked_codes.insert(character.first).second) {
				continue;
			}
			CheckUnicode(checker, font, character.first, page);
			// A predefined CMap that is not in the file: which CIDs it gives is not known here.
			if (font.cmap.identity || (font.cmap.embedded && !(font.cmap.incomplete && character.second < 0))) {
				CheckGlyph(checker, font, character.first, character.second, invisible, page);
			}
		}
	} else {
		for (unsigned char code : text) {
			if (!font.checked_codes.insert(code).second) {
				continue;
			}
			CheckUnicode(checker, font, code, page);
			if (font.subtype == "Type3") {
				CheckType3Width(checker, font, code, page);
			} else {
				CheckGlyph(checker, font, code, -1, invisible, page);
			}
		}
	}
	return first_use;
}

} // namespace pdf_pdfa
