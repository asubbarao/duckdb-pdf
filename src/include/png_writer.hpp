// Encodes pixels as a PNG in memory.
#pragma once

#include <cstddef>
#include <string>

namespace pdf_png {

enum class Format {
	GRAY_1, // eight pixels a byte
	GRAY_8,
	RGB,
	BGRX // as Poppler renders a page; the fourth byte is ignored
};

struct Pixels {
	const char *data = nullptr;
	int width = 0;
	int height = 0;
	size_t bytes_per_row = 0;
	Format format = Format::RGB;
	int dpi = 0; // 0: not stated in the file
};

// Throws std::runtime_error.
std::string Encode(const Pixels &pixels);

} // namespace pdf_png
