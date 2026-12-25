// Encodes pixels as a PNG in memory.
#include "png_writer.hpp"

#include <csetjmp>
#include <cstdint>
#include <png.h>
#include <stdexcept>

namespace pdf_png {

static void AppendTo(png_structp png, png_bytep data, png_size_t size) {
	auto &out = *static_cast<std::string *>(png_get_io_ptr(png));
	try {
		out.append(reinterpret_cast<const char *>(data), size);
	} catch (...) {
		// An exception must not pass through the C frames of libpng.
		png_error(png, "out of memory");
	}
}

static void Flush(png_structp) {
}

static void Ignore(png_structp, png_const_charp) {
}

struct Encoder {
	png_structp png = nullptr;
	png_infop info = nullptr;
	~Encoder() {
		png_destroy_write_struct(&png, &info);
	}
};

// Only plain data here: png_error jumps back to the setjmp and skips destructors.
static bool Write(Encoder &encoder, std::string &out, const Pixels &pixels) {
	if (setjmp(png_jmpbuf(encoder.png))) {
		return false;
	}
	const bool is_gray = pixels.format == Format::GRAY_1 || pixels.format == Format::GRAY_8;
	png_set_write_fn(encoder.png, &out, AppendTo, Flush);
	// libpng refuses more than a million pixels a side unless told otherwise.
	png_set_user_limits(encoder.png, PNG_UINT_31_MAX, PNG_UINT_31_MAX);
	png_set_IHDR(encoder.png, encoder.info, static_cast<png_uint_32>(pixels.width),
	             static_cast<png_uint_32>(pixels.height), pixels.format == Format::GRAY_1 ? 1 : 8,
	             is_gray ? PNG_COLOR_TYPE_GRAY : PNG_COLOR_TYPE_RGB, PNG_INTERLACE_NONE, PNG_COMPRESSION_TYPE_DEFAULT,
	             PNG_FILTER_TYPE_DEFAULT);
	if (pixels.dpi > 0) {
		const auto dots_per_meter = static_cast<png_uint_32>(pixels.dpi / 0.0254);
		png_set_pHYs(encoder.png, encoder.info, dots_per_meter, dots_per_meter, PNG_RESOLUTION_METER);
	}
	png_write_info(encoder.png, encoder.info);
	if (pixels.format == Format::BGRX) {
		png_set_bgr(encoder.png);
		png_set_filler(encoder.png, 0, PNG_FILLER_AFTER);
	}
	const auto *data = reinterpret_cast<png_const_bytep>(pixels.data);
	for (int y = 0; y < pixels.height; y++) {
		png_write_row(encoder.png, data + static_cast<size_t>(y) * pixels.bytes_per_row);
	}
	png_write_end(encoder.png, encoder.info);
	return true;
}

std::string Encode(const Pixels &pixels) {
	std::string out;
	Encoder encoder;
	encoder.png = png_create_write_struct(PNG_LIBPNG_VER_STRING, nullptr, nullptr, Ignore);
	encoder.info = encoder.png ? png_create_info_struct(encoder.png) : nullptr;
	if (!encoder.info || !Write(encoder, out, pixels)) {
		throw std::runtime_error("could not encode the PNG");
	}
	return out;
}

} // namespace pdf_png
