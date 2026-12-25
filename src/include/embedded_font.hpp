// What the glyphs of a font file stand for, for fonts whose PDF does not say.
#pragma once

#include <cstdint>
#include <vector>

namespace duckdb {
namespace pdf_page {

// The character of each glyph, 0 where the font does not tell: from its character map, or from
// the names of its glyphs. Empty if the font has neither, or numbers its glyphs as one of
// Adobe's collections.
std::vector<uint32_t> CharactersOfGlyphs(const std::vector<unsigned char> &font_file);

} // namespace pdf_page
} // namespace duckdb
