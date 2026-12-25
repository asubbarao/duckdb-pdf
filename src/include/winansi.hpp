//===--------------------------------------------------------------------===//
// winansi.hpp — the codes of WinAnsiEncoding (cp1252), which every viewer's Helvetica has.
//
// Standard library only: the qpdf sources (C++17, no duckdb headers) include this.
//===--------------------------------------------------------------------===//
#pragma once

#include <cstdint>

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

} // namespace pdf_winansi
