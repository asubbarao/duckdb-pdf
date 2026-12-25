// What the glyphs of a font file stand for, for fonts whose PDF does not say.
#include "embedded_font.hpp"

#include <ft2build.h>
#include FT_FREETYPE_H

#include <algorithm>
#include <mutex>

namespace duckdb {
namespace pdf_page {

// Of the characters that share a glyph, ones that no other program could know, or that are
// kept for compatibility, are the last choice.
static bool IsPlain(FT_ULong character) {
	const bool is_private = character >= 0xE000 && character <= 0xF8FF;
	const bool is_compatible = character == 0xA0 || character == 0xAD || (character >= 0x2E80 && character <= 0x2FDF) ||
	                           (character >= 0xF900 && character <= 0xFAFF);
	return !is_private && !is_compatible;
}

std::vector<uint32_t> CharactersOfGlyphs(const std::vector<unsigned char> &font_file) {
	static std::mutex lock;
	static FT_Library library = nullptr; // kept for the life of the process
	std::lock_guard<std::mutex> guard(lock);
	std::vector<uint32_t> characters;
	if (!library && FT_Init_FreeType(&library)) {
		library = nullptr;
		return characters;
	}
	FT_Face face;
	if (FT_New_Memory_Face(library, font_file.data(), static_cast<FT_Long>(font_file.size()), 0, &face)) {
		return characters;
	}
	// Where the file has no such table, FreeType makes one from the names of the glyphs.
	if (!FT_IS_CID_KEYED(face) && face->num_glyphs > 0 && face->num_glyphs <= 0xFFFF &&
	    !FT_Select_Charmap(face, FT_ENCODING_UNICODE)) {
		characters.resize(static_cast<size_t>(face->num_glyphs), 0);
		FT_UInt glyph;
		for (FT_ULong character = FT_Get_First_Char(face, &glyph); glyph;
		     character = FT_Get_Next_Char(face, character, &glyph)) {
			if (glyph < characters.size() && character > 0x1F &&
			    (!characters[glyph] || (!IsPlain(characters[glyph]) && IsPlain(character)))) {
				characters[glyph] = static_cast<uint32_t>(character);
			}
		}
		// A table of private characters only, as symbol fonts have, says nothing.
		if (std::none_of(characters.begin(), characters.end(), [](uint32_t c) { return c && IsPlain(c); })) {
			characters.clear();
		}
	}
	FT_Done_Face(face);
	return characters;
}

} // namespace pdf_page
} // namespace duckdb
