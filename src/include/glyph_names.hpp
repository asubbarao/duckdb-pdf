// Characters for glyph names that Poppler does not know.
//
// TeX fonts carry no character map, only glyph names, and the names of its mathematical
// signs are TeX's own. Poppler then falls back to the glyph's position in the font, which
// turns a prime into "0", a norm into "k" and a large bracket into a control character.
#pragma once

#include <string>

namespace duckdb {
namespace pdf_page {

// The character a glyph name stands for, or 0.
char32_t CharacterFromGlyphName(const std::string &name);

// Puts struck-through signs together: TeX draws "not equal" as a slash, then "=".
std::string JoinNegations(std::string text);

} // namespace pdf_page
} // namespace duckdb
