// The letters, widths and font program of the text that this extension writes; see text_font.hpp.
#include "text_font.hpp"
#include "base14_fonts.hpp"

#include "utf8proc_wrapper.hpp"

#include <ft2build.h>
#include FT_FREETYPE_H

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <stdexcept>

namespace pdf_text {

bool NextLetter(const std::string &utf8, size_t &pos, uint32_t &letter) {
	const auto lead = static_cast<uint8_t>(utf8[pos]);
	const size_t length = lead < 0x80           ? 1
	                      : (lead >> 5) == 0x6  ? 2
	                      : (lead >> 4) == 0xE  ? 3
	                      : (lead >> 3) == 0x1E ? 4
	                                            : 0;
	if (length == 0 || pos + length > utf8.size()) {
		return false;
	}
	letter = length == 1 ? lead : lead & (0x7F >> length);
	for (size_t i = 1; i < length; i++) {
		const auto next = static_cast<uint8_t>(utf8[pos + i]);
		if ((next & 0xC0) != 0x80) {
			return false;
		}
		letter = (letter << 6) | (next & 0x3F);
	}
	pos += length;
	return true;
}

void AppendLetter(std::string &utf8, uint32_t letter) {
	if (letter < 0x80) {
		utf8 += static_cast<char>(letter);
	} else if (letter < 0x800) {
		utf8 += static_cast<char>(0xC0 | (letter >> 6));
		utf8 += static_cast<char>(0x80 | (letter & 0x3F));
	} else if (letter < 0x10000) {
		utf8 += static_cast<char>(0xE0 | (letter >> 12));
		utf8 += static_cast<char>(0x80 | ((letter >> 6) & 0x3F));
		utf8 += static_cast<char>(0x80 | (letter & 0x3F));
	} else {
		utf8 += static_cast<char>(0xF0 | (letter >> 18));
		utf8 += static_cast<char>(0x80 | ((letter >> 12) & 0x3F));
		utf8 += static_cast<char>(0x80 | ((letter >> 6) & 0x3F));
		utf8 += static_cast<char>(0x80 | (letter & 0x3F));
	}
}

double LetterWidths::Of(const std::string &utf8) const {
	double width = 0;
	uint32_t letter;
	for (size_t pos = 0; pos < utf8.size() && NextLetter(utf8, pos, letter);) {
		width += Width(letter);
	}
	return width;
}

//===--------------------------------------------------------------------===//
// The font program
//
// A Type 1 font is a plain-text part, and an encrypted part with one short program per glyph, itself encrypted:
//   /CharStrings 855 dict dup begin
//   /A 64 RD <64 bytes> ND
//===--------------------------------------------------------------------===//

namespace {

constexpr uint16_t PROGRAM_KEY = 55665;
constexpr uint16_t GLYPH_KEY = 4330;
constexpr size_t RANDOM_BYTES = 4; // at the start of whatever is encrypted
constexpr uint32_t COMMON_LETTERS = 0x250;

std::string Decrypt(const std::string &bytes, uint16_t key) {
	std::string out;
	out.reserve(bytes.size());
	for (char c : bytes) {
		const auto byte = static_cast<uint8_t>(c);
		out += static_cast<char>(byte ^ (key >> 8));
		key = static_cast<uint16_t>((byte + key) * 52845u + 22719u);
	}
	return out.substr(std::min(RANDOM_BYTES, out.size()));
}

std::string Encrypt(const std::string &bytes, uint16_t key) {
	std::string out;
	out.reserve(bytes.size() + RANDOM_BYTES);
	for (char c : std::string(RANDOM_BYTES, '\0') + bytes) {
		const auto byte = static_cast<uint8_t>(static_cast<uint8_t>(c) ^ (key >> 8));
		out += static_cast<char>(byte);
		key = static_cast<uint16_t>((byte + key) * 52845u + 22719u);
	}
	return out;
}

struct GlyphProgram {
	std::string name;
	size_t start; // of the whole entry
	size_t end;
	std::string code; // still encrypted
};

// The glyphs in order, and where the first of them starts.
std::vector<GlyphProgram> ReadGlyphs(const std::string &secret) {
	std::vector<GlyphProgram> glyphs;
	size_t pos = secret.find("/CharStrings");
	pos = pos == std::string::npos ? pos : secret.find("begin", pos);
	if (pos == std::string::npos) {
		return glyphs;
	}
	pos = secret.find('/', pos);
	while (pos != std::string::npos) {
		const auto name_end = secret.find(' ', pos);
		const auto length_end = name_end == std::string::npos ? name_end : secret.find(' ', name_end + 1);
		if (length_end == std::string::npos) {
			break;
		}
		const auto length = static_cast<size_t>(std::atoi(secret.c_str() + name_end + 1));
		const auto code = length_end + 4; // " RD "
		const auto end = secret.find('\n', code + length);
		if (length == 0 || end == std::string::npos) {
			break;
		}
		glyphs.push_back({secret.substr(pos + 1, name_end - pos - 1), pos, end + 1, secret.substr(code, length)});
		pos = end + 1 < secret.size() && secret[end + 1] == '/' ? end + 1 : std::string::npos;
	}
	return glyphs;
}

// An accented letter can be made of two others, which the program names by their codes in StandardEncoding. These
// are the ones in use there: letters, and accents from 193 on.
std::vector<std::string> PartsOf(const std::string &encrypted_code) {
	static const char *const ACCENTS[] = {"grave",   "acute",     "circumflex",   "tilde",  "macron",
	                                      "breve",   "dotaccent", "dieresis",     "",       "ring",
	                                      "cedilla", "",          "hungarumlaut", "ogonek", "caron"};
	const auto code = Decrypt(encrypted_code, GLYPH_KEY);
	std::vector<int> numbers;
	for (size_t i = 0; i < code.size(); i++) {
		const auto byte = static_cast<uint8_t>(code[i]);
		if (byte >= 32 && byte <= 246) {
			numbers.push_back(byte - 139);
		} else if (byte >= 247 && byte <= 254 && i + 1 < code.size()) {
			const int next = static_cast<uint8_t>(code[++i]);
			numbers.push_back(byte <= 250 ? (byte - 247) * 256 + next + 108 : -(byte - 251) * 256 - next - 108);
		} else if (byte == 255) {
			numbers.push_back(0); // never a code
			i += 4;
		} else if (byte == 12 && i + 1 < code.size() && code[i + 1] == 6 && numbers.size() >= 2) {
			std::vector<std::string> parts;
			for (int number : {numbers[numbers.size() - 2], numbers.back()}) {
				if (number >= 193 && number <= 207) {
					parts.emplace_back(ACCENTS[number - 193]);
				} else if (number == 245) {
					parts.emplace_back("dotlessi");
				} else if (number > 32 && number < 127) {
					parts.emplace_back(1, static_cast<char>(number));
				}
			}
			return parts;
		} else {
			i += byte == 12 ? 1 : 0;
			numbers.clear();
		}
	}
	return {};
}

} // namespace

TextFont::TextFont(const std::string &name_p) : name(name_p) {
	const auto file = duckdb::Base14FontProgram(name);
	// The PFB file format: segments with a six-byte header.
	std::string parts[2];
	for (size_t pos = 0; pos + 6 <= file.size() && static_cast<uint8_t>(file[pos]) == 0x80;) {
		const int type = file[pos + 1];
		if (type != 1 && type != 2) {
			break;
		}
		size_t length = 0;
		for (int i = 5; i >= 2; i--) {
			length = length << 8 | static_cast<uint8_t>(file[pos + i]);
		}
		if (parts[type - 1].empty()) {
			parts[type - 1] = file.substr(pos + 6, length);
		}
		pos += 6 + length;
	}
	clear = parts[0];
	secret = Decrypt(parts[1], PROGRAM_KEY);
	const auto end = secret.rfind("closefile");
	secret = end == std::string::npos ? std::string() : secret.substr(0, end + 9) + "\n";

	FT_Library library;
	if (FT_Init_FreeType(&library) != 0) {
		throw std::runtime_error("could not start FreeType");
	}
	FT_Face face;
	if (FT_New_Memory_Face(library, reinterpret_cast<const FT_Byte *>(file.data()), static_cast<FT_Long>(file.size()),
	                       0, &face) != 0) {
		FT_Done_FreeType(library);
		throw std::runtime_error("could not read the built-in font");
	}
	const char *postscript_name = FT_Get_Postscript_Name(face);
	embedded_name = postscript_name ? postscript_name : name;
	common_widths.assign(COMMON_LETTERS, 0);
	FT_UInt glyph;
	for (FT_ULong letter = FT_Get_First_Char(face, &glyph); glyph != 0;
	     letter = FT_Get_Next_Char(face, letter, &glyph)) {
		char glyph_name[128] = "";
		if (letter < 0x20 || FT_Get_Glyph_Name(face, glyph, glyph_name, sizeof(glyph_name)) != 0 ||
		    FT_Load_Glyph(face, glyph, FT_LOAD_NO_SCALE) != 0) {
			continue;
		}
		const double width = static_cast<double>(face->glyph->metrics.horiAdvance) / face->units_per_EM;
		glyphs[static_cast<uint32_t>(letter)] = {width, glyph_name};
		if (letter < COMMON_LETTERS) {
			common_widths[letter] = width;
		}
	}
	FT_Done_Face(face);
	FT_Done_FreeType(library);
}

const TextFont &TextFont::Regular() {
	static const TextFont font("Helvetica");
	return font;
}

const TextFont &TextFont::Bold() {
	static const TextFont font("Helvetica-Bold");
	return font;
}

bool TextFont::Has(uint32_t letter) const {
	return glyphs.count(letter) != 0;
}

double TextFont::Width(uint32_t letter) const {
	if (letter < COMMON_LETTERS) {
		return common_widths[letter];
	}
	const auto found = glyphs.find(letter);
	return found == glyphs.end() ? 0 : found->second.width;
}

const std::string &TextFont::GlyphName(uint32_t letter) const {
	static const std::string missing = ".notdef";
	const auto found = glyphs.find(letter);
	return found == glyphs.end() ? missing : found->second.name;
}

TextFont::Program TextFont::Subset(std::set<std::string> names) const {
	names.insert(".notdef");
	const auto all = ReadGlyphs(secret);
	if (all.empty()) {
		throw std::runtime_error("could not read the built-in font");
	}
	for (auto &glyph : all) {
		if (names.count(glyph.name)) {
			for (auto &part : PartsOf(glyph.code)) {
				names.insert(part);
			}
		}
	}
	auto kept = secret.substr(0, all.front().start);
	for (auto &glyph : all) {
		if (names.count(glyph.name)) {
			kept += secret.substr(glyph.start, glyph.end - glyph.start);
		}
	}
	kept += secret.substr(all.back().end);
	Program program;
	const auto encrypted = Encrypt(kept, PROGRAM_KEY);
	program.bytes = clear + encrypted;
	program.clear_length = clear.size();
	program.encrypted_length = encrypted.size();
	return program;
}

//===--------------------------------------------------------------------===//
// Text
//===--------------------------------------------------------------------===//

static std::string CodeName(uint32_t letter) {
	char code[16];
	snprintf(code, sizeof(code), "U+%04X", static_cast<unsigned>(letter));
	return code;
}

// Letters that look the same as another one in print, and those that do not show at all.
static uint32_t PrintedAs(uint32_t letter) {
	const uint32_t nothing = 0;
	if ((letter >= 0x2000 && letter <= 0x200A) || letter == 0x202F || letter == 0x205F) {
		return ' ';
	}
	if (letter == 0x2010 || letter == 0x2011) {
		return '-';
	}
	if ((letter >= 0x200B && letter <= 0x200D) || letter == 0x2060 || letter == 0xFEFF) {
		return nothing;
	}
	return letter;
}

static std::string Composed(const std::string &text) {
	std::unique_ptr<char, decltype(&std::free)> composed(duckdb::Utf8Proc::Normalize(text.data(), text.size()),
	                                                     &std::free);
	return composed ? std::string(composed.get()) : text;
}

std::string PrintableText(const std::string &text, const char *field, std::string &out) {
	out.clear();
	if (std::all_of(text.begin(), text.end(), [](char c) { return c >= 0x20 && c < 0x7F; })) {
		out = text;
		return std::string();
	}
	// First, since composing reads a NUL as the end.
	size_t number = 0;
	uint32_t letter;
	for (size_t pos = 0; pos < text.size();) {
		const size_t start = pos;
		number++;
		if (!NextLetter(text, pos, letter)) {
			return std::string(field) + " is not valid UTF-8 at byte " + std::to_string(start) + ".";
		}
		if ((letter < 0x20 && letter != '\t' && letter != '\n' && letter != '\r') ||
		    (letter >= 0x7F && letter < 0xA0)) {
			return std::string(field) + " character " + std::to_string(number) + " (" + CodeName(letter) +
			       "), is a control character, which cannot be printed.";
		}
	}
	auto &font = TextFont::Regular();
	const auto composed = Composed(text);
	out.reserve(composed.size());
	number = 0;
	for (size_t pos = 0; pos < composed.size();) {
		const size_t start = pos;
		number++;
		if (!NextLetter(composed, pos, letter)) {
			return std::string(field) + " is not valid UTF-8 at byte " + std::to_string(start) + ".";
		}
		if (letter == '\r') {
			if (pos >= composed.size() || composed[pos] != '\n') {
				out += '\n';
			}
			continue;
		}
		if (letter == '\n') {
			out += '\n';
			continue;
		}
		if (letter == '\t') {
			out += "    ";
			continue;
		}
		const auto printed = PrintedAs(letter);
		if (printed != 0 && !font.Has(printed)) {
			return std::string(field) + " character " + std::to_string(number) + ", '" +
			       composed.substr(start, pos - start) + "' (" + CodeName(letter) +
			       "), is not in the built-in font, which has Latin, Greek and Cyrillic letters.";
		}
		if (printed != 0) {
			AppendLetter(out, printed);
		}
	}
	return std::string();
}

std::string OneLine(std::string text) {
	std::replace(text.begin(), text.end(), '\n', ' ');
	return text;
}

std::vector<std::string> WrapLine(const LetterWidths &widths, const std::string &line, double max_width) {
	std::vector<std::string> out;
	if (widths.Of(line) <= max_width) {
		out.push_back(line);
		return out;
	}
	std::string current;
	double current_width = 0;
	const double space = widths.Width(' ');
	for (size_t pos = 0; pos < line.size();) {
		const size_t gap_start = pos;
		pos = std::min(line.find_first_not_of(' ', pos), line.size());
		if (pos == line.size()) {
			break; // spaces at the end
		}
		size_t gap = pos - gap_start;
		const size_t word_end = std::min(line.find(' ', pos), line.size());
		auto word = line.substr(pos, word_end - pos);
		pos = word_end;
		double width = widths.Of(word);
		const double gap_width = static_cast<double>(gap) * space;
		if (current_width + gap_width + width <= max_width) {
			current += std::string(gap, ' ') + word;
			current_width += gap_width + width;
			continue;
		}
		if (!current.empty()) {
			out.push_back(std::move(current));
		}
		current.clear();
		// A word that is too wide for a line of its own.
		while (width > max_width) {
			size_t end = 0;
			double part = 0;
			uint32_t letter;
			for (size_t next = 0; next < word.size() && NextLetter(word, next, letter); end = next) {
				const double letter_width = widths.Width(letter);
				// At least one letter per line, however narrow the line is.
				if (end > 0 && part + letter_width > max_width) {
					break;
				}
				part += letter_width;
			}
			if (end == 0 || end == word.size()) {
				break;
			}
			out.push_back(word.substr(0, end));
			word.erase(0, end);
			width -= part;
		}
		current = std::move(word);
		current_width = width;
	}
	if (!current.empty() || out.empty()) {
		out.push_back(std::move(current));
	}
	return out;
}

std::vector<std::string> WrapText(const LetterWidths &widths, const std::string &text, double max_width) {
	std::vector<std::string> out;
	for (size_t start = 0; start < text.size();) {
		const auto end = std::min(text.find('\n', start), text.size());
		for (auto &part : WrapLine(widths, text.substr(start, end - start), max_width)) {
			out.push_back(std::move(part));
		}
		start = end + 1;
	}
	return out;
}

} // namespace pdf_text
