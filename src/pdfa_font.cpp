// One font as a PDF/A check needs it: what its dictionary says next to what its embedded program holds.
#include "pdfa_font.hpp"

#include "pdfa_lexer.hpp"

#include <qpdf/Buffer.hh>

#include <cmath>
#include <cstdlib>

namespace pdf_pdfa {

static std::string StreamBytes(QPDFObjectHandle stream) {
	const auto data = stream.getStreamData(qpdf_dl_generalized);
	return std::string(reinterpret_cast<const char *>(data->getBuffer()), data->getSize());
}

static std::string NameOf(QPDFObjectHandle object) {
	return object.isName() ? object.getName().substr(1) : std::string();
}

static unsigned CodeOf(const std::string &bytes) {
	unsigned value = 0;
	for (unsigned char c : bytes) {
		value = value * 256 + c;
	}
	return value;
}

void CMap::Read(const std::string &text) {
	Lexer lexer(text);
	std::vector<Token> operands;
	auto value = [&](size_t i) {
		return operands[i].IsNumber() ? static_cast<unsigned>(operands[i].Number()) : CodeOf(operands[i].text);
	};
	for (auto token = lexer.Next(); token.kind != Token::End; token = lexer.Next()) {
		if (token.kind != Token::Word) {
			operands.push_back(token);
			continue;
		}
		if (token.text == "usecmap" && !operands.empty()) {
			parent = operands.back().text;
		} else if (token.text == "def" && operands.size() > 1 && operands[operands.size() - 2].text == "WMode") {
			vertical = operands.back().text == "1";
		} else if (token.text == "endcodespacerange") {
			for (size_t i = 0; i + 1 < operands.size(); i += 2) {
				spaces.push_back({operands[i].text.size(), value(i), value(i + 1)});
			}
		} else if (token.text == "endnotdefrange") {
			for (size_t i = 0; i + 2 < operands.size(); i += 3) {
				fallbacks.push_back({operands[i].text.size(), value(i), value(i + 1), value(i + 2)});
			}
		} else if (token.text == "endcidrange" || token.text == "endcidchar") {
			const size_t step = token.text == "endcidrange" ? 3 : 2;
			for (size_t i = 0; i + step <= operands.size(); i += step) {
				ranges.push_back({operands[i].text.size(), value(i), value(i + step - 2), value(i + step - 1)});
				largest_cid = std::max(largest_cid, ranges.back().cid + (ranges.back().last - ranges.back().first));
			}
		}
		operands.clear();
	}
}

std::vector<std::pair<unsigned, long>> CMap::Decode(const std::string &text) const {
	std::vector<std::pair<unsigned, long>> decoded;
	for (size_t at = 0; at < text.size();) {
		size_t length = identity ? 2 : 0;
		for (size_t n = 1; !identity && length == 0 && n <= 4 && at + n <= text.size(); n++) {
			const unsigned code = CodeOf(text.substr(at, n));
			for (auto &space : spaces) {
				if (space.bytes == n && code >= space.first && code <= space.last) {
					length = n;
				}
			}
		}
		length = std::min(length == 0 ? 1 : length, text.size() - at);
		const unsigned code = CodeOf(text.substr(at, length));
		long cid = identity ? static_cast<long>(code) : -1;
		for (auto &range : fallbacks) {
			if (range.bytes == length && code >= range.first && code <= range.last) {
				cid = static_cast<long>(range.cid);
			}
		}
		for (auto &range : ranges) {
			if (range.bytes == length && code >= range.first && code <= range.last) {
				cid = static_cast<long>(range.cid + (code - range.first));
			}
		}
		decoded.emplace_back(code, cid);
		at += length;
	}
	return decoded;
}

// The first UTF-16 unit that each character code stands for.
static std::map<unsigned, unsigned> ReadToUnicode(const std::string &text) {
	std::map<unsigned, unsigned> values;
	Lexer lexer(text);
	std::vector<Token> operands;
	auto first_unit = [](const Token &token) {
		return CodeOf(token.text.substr(0, 2));
	};
	for (auto token = lexer.Next(); token.kind != Token::End; token = lexer.Next()) {
		if (token.kind != Token::Word) {
			operands.push_back(token);
			continue;
		}
		if (token.text == "endbfchar") {
			for (size_t i = 0; i + 1 < operands.size(); i += 2) {
				values[CodeOf(operands[i].text)] = first_unit(operands[i + 1]);
			}
		} else if (token.text == "endbfrange") {
			for (size_t i = 0; i + 2 < operands.size(); i += 3) {
				unsigned code = CodeOf(operands[i].text);
				const unsigned last = CodeOf(operands[i + 1].text);
				const unsigned count = last < code ? 0 : std::min(last - code, 65535U) + 1;
				if (operands[i + 2].kind != Token::ArrayOpen) {
					const bool one_unit = operands[i + 2].text.size() <= 2;
					for (unsigned step = 0; step < count; step++) {
						values[code + step] = first_unit(operands[i + 2]) + (one_unit ? step : 0);
					}
					continue;
				}
				for (i += 3; i < operands.size() && operands[i].kind != Token::ArrayClose; i++) {
					values[code++] = first_unit(operands[i]);
				}
				i -= 2;
			}
		}
		operands.clear();
	}
	return values;
}

FontChecker::Font::Font(FT_Library library, QPDFObjectHandle dictionary) : dict(dictionary), program(dictionary) {
	subtype = NameOf(dict.getKey("/Subtype"));
	composite = subtype == "Type0";
	if (composite) {
		auto descendants = dict.getKey("/DescendantFonts");
		if (descendants.isArray() && descendants.getArrayNItems() > 0) {
			program = descendants.getArrayItem(0);
		}
		ReadCMap();
	}
	name = NameOf(dict.getKey("/BaseFont"));
	descriptor = program.getKeyIfDict("/FontDescriptor");
	auto flags = descriptor.getKeyIfDict("/Flags");
	symbolic = flags.isInteger() && (flags.getIntValue() & 4) != 0;
	for (const char *key : {"/FontFile", "/FontFile2", "/FontFile3"}) {
		auto candidate = descriptor.getKeyIfDict(key);
		if (candidate.isStream()) {
			file = candidate;
		}
	}
	if (file.isStream()) {
		bytes = StreamBytes(file);
		if (FT_New_Memory_Face(library, reinterpret_cast<const FT_Byte *>(bytes.data()),
		                       static_cast<FT_Long>(bytes.size()), 0, &face) != 0) {
			face = nullptr;
		}
	}
	auto unicode = dict.getKey("/ToUnicode");
	has_to_unicode = !unicode.isNull();
	if (unicode.isStream()) {
		to_unicode = ReadToUnicode(StreamBytes(unicode));
	}
	if (composite) {
		ReadCidWidths();
		ReadCidGlyphs();
	}
}

FontChecker::Font::~Font() {
	if (face) {
		FT_Done_Face(face);
	}
}

void FontChecker::Font::ReadCMap() {
	auto encoding = dict.getKey("/Encoding");
	if (encoding.isName()) {
		cmap.name = NameOf(encoding);
		cmap.identity = cmap.name == "Identity-H" || cmap.name == "Identity-V";
	} else if (encoding.isStream()) {
		cmap.embedded = true;
		cmap.name = NameOf(encoding.getDict().getKey("/CMapName"));
		auto base = encoding.getDict().getKey("/UseCMap");
		if (base.isStream()) {
			cmap.Read(StreamBytes(base));
			cmap.parent.clear();
		}
		cmap.Read(StreamBytes(encoding));
		cmap.incomplete = !base.isStream() && (base.isName() || !cmap.parent.empty());
	}
}

void FontChecker::Font::ReadCidWidths() {
	auto widths = program.getKeyIfDict("/W");
	if (!widths.isArray()) {
		return;
	}
	const auto items = widths.getArrayAsVector();
	for (size_t i = 0; i + 1 < items.size();) {
		if (!items[i].isNumber()) {
			return;
		}
		const double start = items[i].getNumericValue();
		if (!(start >= 0 && start <= 65535)) {
			return;
		}
		const long first = std::lround(start);
		auto second = items[i + 1];
		if (second.isArray()) {
			long cid = first;
			for (auto &width : second.getArrayAsVector()) {
				cid_widths[cid++] = width.isNumber() ? width.getNumericValue() : 0;
			}
			i += 2;
		} else if (i + 2 < items.size() && second.isNumber() && items[i + 2].isNumber()) {
			const long last = std::lround(std::min(second.getNumericValue(), 65535.0));
			for (long cid = first; cid <= last; cid++) {
				cid_widths[cid] = items[i + 2].getNumericValue();
			}
			i += 3;
		} else {
			return;
		}
	}
}

void FontChecker::Font::ReadCidGlyphs() {
	auto map = program.getKeyIfDict("/CIDToGIDMap");
	if (map.isStream()) {
		cid_to_gid = StreamBytes(map);
		has_gid_map = true;
	}
	if (!face || !FT_IS_CID_KEYED(face)) {
		return;
	}
	for (FT_UInt glyph = 0; glyph < static_cast<FT_UInt>(face->num_glyphs); glyph++) {
		FT_UInt cid = 0;
		if (FT_Get_CID_From_Glyph_Index(face, glyph, &cid) == 0) {
			keyed_glyphs[cid] = glyph;
		}
	}
}

long FontChecker::Font::GlyphOfCid(long cid) const {
	if (cid < 0) {
		return -1;
	}
	if (has_gid_map) {
		const size_t at = static_cast<size_t>(cid) * 2;
		return at + 1 < cid_to_gid.size() ? static_cast<long>(CodeOf(cid_to_gid.substr(at, 2))) : -1;
	}
	if (!keyed_glyphs.empty()) {
		const auto found = keyed_glyphs.find(static_cast<unsigned long>(cid));
		// In a bare CFF program FT_Load_Glyph counts by CID, in an OpenType file by glyph.
		return found == keyed_glyphs.end() ? -1 : FT_IS_SFNT(face) ? static_cast<long>(found->second) : cid;
	}
	return cid < face->num_glyphs ? cid : -1;
}

// Characters 128 to 255 of the two encodings that a font dictionary can name. 0 is an unused code.
static const unsigned short WIN_ANSI[128] = {0x20AC, 0x2022, 0x201A, 0x0192, 0x201E, 0x2026, 0x2020, 0x2021,
                                             0x02C6, 0x2030, 0x0160, 0x2039, 0x0152, 0x2022, 0x017D, 0x2022,
                                             0x2022, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2013, 0x2014,
                                             0x02DC, 0x2122, 0x0161, 0x203A, 0x0153, 0x2022, 0x017E, 0x0178};
static const unsigned short MAC_ROMAN[128] = {
    0xC4,   0xC5,  0xC7,   0xC9,   0xD1,   0xD6,   0xDC,   0xE1,   0xE0,   0xE2,   0xE4,   0xE3, 0xE5,   0xE7,   0xE9,
    0xE8,   0xEA,  0xEB,   0xED,   0xEC,   0xEE,   0xEF,   0xF1,   0xF3,   0xF2,   0xF4,   0xF6, 0xF5,   0xFA,   0xF9,
    0xFB,   0xFC,  0x2020, 0xB0,   0xA2,   0xA3,   0xA7,   0x2022, 0xB6,   0xDF,   0xAE,   0xA9, 0x2122, 0xB4,   0xA8,
    0,      0xC6,  0xD8,   0,      0xB1,   0,      0,      0xA5,   0xB5,   0,      0,      0,    0,      0,      0xAA,
    0xBA,   0,     0xE6,   0xF8,   0xBF,   0xA1,   0xAC,   0,      0x192,  0,      0,      0xAB, 0xBB,   0x2026, 0x20,
    0xC0,   0xC3,  0xD5,   0x152,  0x153,  0x2013, 0x2014, 0x201C, 0x201D, 0x2018, 0x2019, 0xF7, 0,      0xFF,   0x178,
    0x2044, 0xA4,  0x2039, 0x203A, 0xFB01, 0xFB02, 0x2021, 0xB7,   0x201A, 0x201E, 0x2030, 0xC2, 0xCA,   0xC1,   0xCB,
    0xC8,   0xCD,  0xCE,   0xCF,   0xCC,   0xD3,   0xD4,   0,      0xD2,   0xDA,   0xDB,   0xD9, 0x131,  0x2C6,  0x2DC,
    0xAF,   0x2D8, 0x2D9,  0x2DA,  0xB8,   0x2DD,  0x2DB,  0x2C7};

static unsigned long UnicodeOf(const std::string &encoding, unsigned code) {
	if (code < 128) {
		return code < 32 ? 0 : code;
	}
	if (encoding == "MacRomanEncoding") {
		return MAC_ROMAN[code - 128];
	}
	return code < 160 ? WIN_ANSI[code - 128] : code;
}

std::string FontChecker::Font::BaseEncoding() const {
	auto font = dict;
	auto encoding = font.getKey("/Encoding");
	return NameOf(encoding.isDictionary() ? encoding.getKey("/BaseEncoding") : encoding);
}

std::map<unsigned, std::string> FontChecker::Font::Differences() const {
	std::map<unsigned, std::string> differences;
	auto font = dict;
	auto list = font.getKey("/Encoding").getKeyIfDict("/Differences");
	if (!list.isArray()) {
		return differences;
	}
	unsigned code = 0;
	for (auto &item : list.getArrayAsVector()) {
		if (item.isInteger()) {
			code = static_cast<unsigned>(item.getIntValue());
		} else if (item.isName()) {
			differences[code++] = item.getName().substr(1);
		}
	}
	return differences;
}

// Glyph 0 is .notdef. UNKNOWN when only a viewer's own rules could tell.
long FontChecker::Font::GlyphOfCode(unsigned code) const {
	const auto differences = Differences();
	const auto difference = differences.find(code);
	if (difference != differences.end()) {
		if (difference->second == ".notdef") {
			return 0;
		}
		if (FT_HAS_GLYPH_NAMES(face)) {
			const FT_UInt glyph = FT_Get_Name_Index(face, difference->second.c_str());
			if (glyph != 0) {
				return static_cast<long>(glyph);
			}
			return subtype == "TrueType" ? UNKNOWN : -1;
		}
		return UNKNOWN;
	}
	const std::string base = BaseEncoding();
	if (subtype == "TrueType") {
		if (!symbolic || !base.empty()) {
			if (FT_Select_Charmap(face, FT_ENCODING_UNICODE) != 0) {
				return UNKNOWN;
			}
			const FT_UInt glyph = FT_Get_Char_Index(face, UnicodeOf(base, code));
			return glyph != 0 ? static_cast<long>(glyph) : symbolic ? UNKNOWN : 0;
		}
		for (int i = 0; i < face->num_charmaps; i++) {
			FT_Set_Charmap(face, face->charmaps[i]);
			for (unsigned long offset : {0x0000UL, 0xF000UL, 0xF100UL, 0xF200UL}) {
				const FT_UInt glyph = FT_Get_Char_Index(face, offset + code);
				if (glyph != 0) {
					return static_cast<long>(glyph);
				}
			}
		}
		return 0;
	}
	if (base.empty()) { // the encoding inside the font program
		if (FT_Select_Charmap(face, FT_ENCODING_ADOBE_CUSTOM) != 0 &&
		    FT_Select_Charmap(face, FT_ENCODING_ADOBE_STANDARD) != 0) {
			return UNKNOWN;
		}
		return static_cast<long>(FT_Get_Char_Index(face, code));
	}
	if (FT_Select_Charmap(face, FT_ENCODING_UNICODE) != 0) {
		return UNKNOWN;
	}
	const FT_UInt glyph = FT_Get_Char_Index(face, UnicodeOf(base, code));
	return glyph != 0 ? static_cast<long>(glyph) : FT_HAS_GLYPH_NAMES(face) ? -1 : UNKNOWN;
}

std::string FontChecker::Font::GlyphName(unsigned code) const {
	const auto differences = Differences();
	const auto difference = differences.find(code);
	if (difference != differences.end()) {
		return difference->second;
	}
	const long glyph = face && FT_HAS_GLYPH_NAMES(face) ? GlyphOfCode(code) : -1;
	char glyph_name[128] = "";
	if (glyph > 0) {
		FT_Get_Glyph_Name(face, static_cast<FT_UInt>(glyph), glyph_name, sizeof(glyph_name));
	}
	return glyph_name;
}

double FontChecker::Font::WidthInProgram(long glyph) const {
	if (FT_Load_Glyph(face, static_cast<FT_UInt>(glyph), FT_LOAD_NO_SCALE | FT_LOAD_NO_HINTING) != 0 ||
	    face->units_per_EM == 0) {
		return -1;
	}
	return static_cast<double>(face->glyph->metrics.horiAdvance) * 1000.0 / face->units_per_EM;
}

bool FontChecker::Font::InCidSet(long cid) const {
	const size_t at = static_cast<size_t>(cid) / 8;
	return at < cid_set.size() && (static_cast<unsigned char>(cid_set[at]) & (0x80 >> (cid % 8))) != 0;
}

double FontChecker::Font::WidthInDictionary(unsigned code, long cid) const {
	if (composite) {
		const auto found = cid_widths.find(cid);
		if (found != cid_widths.end()) {
			return found->second;
		}
		auto font = program;
		auto fallback = font.getKeyIfDict("/DW");
		return fallback.isNumber() ? fallback.getNumericValue() : 1000;
	}
	auto font = dict;
	auto widths = font.getKey("/Widths");
	auto first = font.getKey("/FirstChar");
	if (!widths.isArray() || !first.isInteger()) {
		return -1;
	}
	const long long at = static_cast<long long>(code) - first.getIntValue();
	if (at >= 0 && at < widths.getArrayNItems()) {
		auto width = widths.getArrayItem(static_cast<int>(at));
		return width.isNumber() ? width.getNumericValue() : -1;
	}
	auto descriptor_copy = descriptor;
	auto missing = descriptor_copy.getKeyIfDict("/MissingWidth");
	return missing.isNumber() ? missing.getNumericValue() : 0;
}

} // namespace pdf_pdfa
