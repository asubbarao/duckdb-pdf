//===--------------------------------------------------------------------===//
// text_font.hpp — the font of everything that this extension writes: Helvetica.
//
// Every viewer has Helvetica, but only with the letters of WinAnsiEncoding (cp1252). The bundled substitute has the
// same shapes and widths and also covers the rest of Latin, Greek and Cyrillic, so text with such letters is set in
// it and the letters used are embedded.
//
// Standard library only: the qpdf sources (C++17, no duckdb headers) include this.
//===--------------------------------------------------------------------===//
#pragma once

#include <cstddef>
#include <cstdint>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

namespace pdf_text {

// Reads the letter at `pos` and moves past it. Returns false when the bytes there are not valid UTF-8.
bool NextLetter(const std::string &utf8, size_t &pos, uint32_t &letter);

// Appends the UTF-8 of a letter.
void AppendLetter(std::string &utf8, uint32_t letter);

// How wide the letters of a font are, in ems (multiply by the font size to get points).
class LetterWidths {
public:
	virtual ~LetterWidths() = default;
	virtual double Width(uint32_t letter) const = 0;
	double Of(const std::string &utf8) const;
};

class TextFont : public LetterWidths {
public:
	static const TextFont &Regular();
	static const TextFont &Bold();

	bool Has(uint32_t letter) const;
	double Width(uint32_t letter) const override;

	// "Helvetica" and, for the embedded one, "PdfSans-Regular".
	const std::string &Name() const {
		return name;
	}
	const std::string &EmbeddedName() const {
		return embedded_name;
	}
	// The PostScript name of a letter, as encodings use it.
	const std::string &GlyphName(uint32_t letter) const;

	// A Type 1 font program with only these glyphs, and the lengths of its three parts.
	struct Program {
		std::string bytes;
		size_t clear_length = 0;
		size_t encrypted_length = 0;
	};
	Program Subset(std::set<std::string> glyphs) const;

private:
	explicit TextFont(const std::string &name);

	struct Glyph {
		double width;
		std::string name;
	};
	std::string name;
	std::string embedded_name;
	std::unordered_map<uint32_t, Glyph> glyphs;
	std::vector<double> common_widths; // of the first letters of Unicode, which are most of any text
	std::string clear;                 // the font program: the part that is plain text
	std::string secret;                // and the encrypted one, decrypted
};

// Checks that `text` can be printed and puts it into `out` as it is to be printed: composed (NFC), with '\n' as the
// only line end, tabs as four spaces, and spaces and hyphens that look alike as the plain ones. On failure returns a
// message naming `field` and the first letter that cannot print.
std::string PrintableText(const std::string &text, const char *field, std::string &out);

// For text that is printed on a single line: the line ends as spaces.
std::string OneLine(std::string text);

// Breaks one line at spaces, and inside a word only when the word alone is too wide. `max_width` is in ems. A line
// that fits stays as it is, and one that does not keeps its indentation and the spaces between words.
std::vector<std::string> WrapLine(const LetterWidths &widths, const std::string &line, double max_width);

// The lines of `text`, wrapped. Text that ends with a line end has no empty line after it.
std::vector<std::string> WrapText(const LetterWidths &widths, const std::string &text, double max_width);

} // namespace pdf_text
