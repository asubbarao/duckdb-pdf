//===--------------------------------------------------------------------===//
// winansi.hpp — UTF-8 to WinAnsiEncoding (cp1252) for the standard-14 fonts.
//
// Text drawn in a standard-14 font (no embedded font program) can only use a
// single-byte encoding. WinAnsiEncoding covers Western European names and
// typographic punctuation; a character outside it is reported to the caller,
// which raises rather than printing mojibake.
//
// Standard library only: qpdf_ops.cpp (C++17, no duckdb headers) includes this.
//===--------------------------------------------------------------------===//
#pragma once

#include <cstdint>
#include <cstdio>
#include <string>

namespace pdf_winansi {

// The cp1252 byte for a Unicode code point, or 0 when cp1252 has none.
inline uint8_t Cp1252Byte(uint32_t cp) {
	if (cp < 0x80 || (cp >= 0xA0 && cp <= 0xFF)) {
		return static_cast<uint8_t>(cp);
	}
	// Code points of cp1252 bytes 0x80-0x9F; 0 marks the five bytes cp1252 leaves undefined.
	static const uint32_t HIGH[32] = {
	    0x20AC, 0,      0x201A, 0x0192, 0x201E, 0x2026, 0x2020, 0x2021, 0x02C6, 0x2030, 0x0160,
	    0x2039, 0x0152, 0,      0x017D, 0,      0,      0x2018, 0x2019, 0x201C, 0x201D, 0x2022,
	    0x2013, 0x2014, 0x02DC, 0x2122, 0x0161, 0x203A, 0x0153, 0,      0x017E, 0x0178,
	};
	for (uint32_t i = 0; i < 32; i++) {
		if (HIGH[i] == cp) {
			return static_cast<uint8_t>(0x80 + i);
		}
	}
	return 0;
}

// Encodes `s` into `out`. On failure returns a message naming `field` and the
// first character that cannot print; on success returns an empty string.
inline std::string Utf8ToWinAnsi(const std::string &s, const char *field, std::string &out) {
	out.clear();
	out.reserve(s.size());
	size_t pos = 0;
	size_t char_index = 0;
	while (pos < s.size()) {
		const auto lead = static_cast<uint8_t>(s[pos]);
		size_t len = lead < 0x80 ? 1 : (lead >> 5) == 0x6 ? 2 : (lead >> 4) == 0xE ? 3 : (lead >> 3) == 0x1E ? 4 : 0;
		char_index++;
		if (len == 0 || pos + len > s.size()) {
			return std::string(field) + " is not valid UTF-8 at byte " + std::to_string(pos) + ".";
		}
		uint32_t cp = len == 1 ? lead : lead & (0x7F >> len);
		for (size_t i = 1; i < len; i++) {
			const auto next = static_cast<uint8_t>(s[pos + i]);
			if ((next & 0xC0) != 0x80) {
				return std::string(field) + " is not valid UTF-8 at byte " + std::to_string(pos) + ".";
			}
			cp = (cp << 6) | (next & 0x3F);
		}
		const uint8_t byte = Cp1252Byte(cp);
		if (cp < 0x20 && cp != 0x09 && cp != 0x0A && cp != 0x0D) {
			// A NUL byte truncates the C string the writer hands to libharu/qpdf, so
			// everything after it is silently lost; other C0 controls have no
			// Helvetica glyph and are silently dropped or substituted on read-back.
			// Tab, LF and CR survive (tab expansion / line splitting), so they stay.
			char hex[16];
			snprintf(hex, sizeof(hex), "U+%04X", static_cast<unsigned>(cp));
			return std::string(field) + " character " + std::to_string(char_index) + " (" + hex +
			       "), is a control character that WinAnsiEncoding (cp1252) cannot print.";
		}
		if (cp == 0x7F) {
			// DEL has a cp1252 byte but no Helvetica glyph; it reads back as a bullet.
			return std::string(field) + " character " + std::to_string(char_index) +
			       " (U+007F), is a control character that WinAnsiEncoding (cp1252) cannot print.";
		}
		if (byte == 0 && cp != 0) {
			char hex[16];
			snprintf(hex, sizeof(hex), "U+%04X", static_cast<unsigned>(cp));
			return std::string(field) + " character " + std::to_string(char_index) + ", '" + s.substr(pos, len) +
			       "' (" + hex +
			       "), is not in WinAnsiEncoding (cp1252), the only encoding the built-in Helvetica font prints.";
		}
		out.push_back(static_cast<char>(byte));
		pos += len;
	}
	return std::string();
}

} // namespace pdf_winansi
