// A font's dictionary and its embedded program, for the PDF/A font rules.
#pragma once

#include "pdfa_content.hpp"

#include <ft2build.h>
#include FT_FREETYPE_H
#include FT_CID_H
#include FT_TRUETYPE_TABLES_H

#include <utility>
#include <vector>

namespace pdf_pdfa {

// How a composite font turns bytes into character identifiers (CIDs).
struct CMap {
	struct Space {
		size_t bytes;
		unsigned first, last;
	};
	struct Range {
		size_t bytes;
		unsigned first, last, cid;
	};

	void Read(const std::string &text);
	// (code, CID) of each character; CID -1 when the CMap has none for it.
	std::vector<std::pair<unsigned, long>> Decode(const std::string &text) const;

	std::string name;
	std::string parent; // of usecmap
	bool identity = false;
	bool embedded = false;
	bool incomplete = false; // builds on a predefined one, whose contents are not in the file
	bool vertical = false;
	unsigned largest_cid = 0;
	std::vector<Space> spaces;
	std::vector<Range> ranges;
	std::vector<Range> fallbacks; // of notdefrange: the whole range has one CID
};

class FontChecker::Font {
public:
	static constexpr long UNKNOWN = -2;

	Font(Checker &checker, FT_Library library, QPDFObjectHandle dictionary);
	~Font();
	Font(const Font &) = delete;
	Font &operator=(const Font &) = delete;

	// The glyph for a character: 0 is .notdef, -1 is none, UNKNOWN when that cannot be told.
	long GlyphOfCode(unsigned code) const; // simple fonts
	long GlyphOfCid(long cid) const;       // composite fonts
	// In thousandths of the font size; -1 when unknown.
	double WidthInProgram(long glyph) const;
	double WidthInDictionary(unsigned code, long cid) const;
	bool InCidSet(long cid) const;

	std::string GlyphName(unsigned code) const; // simple fonts; empty when unknown
	std::string BaseEncoding() const;
	std::map<unsigned, std::string> Differences() const;

	QPDFObjectHandle dict;
	QPDFObjectHandle program; // the descendant font of a composite font, otherwise dict itself
	QPDFObjectHandle descriptor;
	QPDFObjectHandle file = QPDFObjectHandle::newNull();
	std::string subtype;
	std::string name;
	bool composite = false;
	bool symbolic = false;
	CMap cmap;
	bool has_cid_set = false; // in a font subset
	std::string cid_set;      // one bit for each CID
	bool has_to_unicode = false;
	std::map<unsigned, unsigned> to_unicode; // character code to the first UTF-16 unit of its text
	FT_Face face = nullptr;                  // null without an embedded program that can be read

	bool checked = false;         // its dictionary
	bool checked_visible = false; // what only visible text needs
	std::set<unsigned> checked_codes;

private:
	void ReadCMap(Checker &checker);
	void ReadCidWidths();
	void ReadCidGlyphs(Checker &checker);

	std::string bytes; // FreeType reads from here for as long as the face lives
	std::map<long, double> cid_widths;
	bool has_gid_map = false;
	std::string cid_to_gid;
	std::map<unsigned long, unsigned> keyed_glyphs; // CID to glyph of a CID-keyed CFF program
};

} // namespace pdf_pdfa
