// The encodings of Chinese, Japanese and Korean text that a PDF may name without defining.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace duckdb {
namespace pdf_page {

// What a font needs to be read, written out as the CMaps it could have carried itself. The
// texts live as long as the process.
struct FontCMaps {
	const std::string *encoding = nullptr;   // character code to glyph; null if not one of the named ones
	const std::string *to_unicode = nullptr; // character code to character; null if unknown
};

// `collection` numbers the glyphs, such as Adobe-Japan1, and `encoding` is a name such as
// 90ms-RKSJ-H or Identity-H.
FontCMaps FindFontCMaps(const std::string &collection, const std::string &encoding);

// The body of a ToUnicode table for codes of two bytes, where the character of code i is
// characters[i], or 0 if it has none.
std::string WriteToUnicode(const std::vector<uint32_t> &characters);

} // namespace pdf_page
} // namespace duckdb
