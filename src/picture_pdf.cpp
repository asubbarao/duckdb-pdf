#include "picture_pdf.hpp"

#include <leptonica/allheaders.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <stdexcept>

namespace pdf_ocr {
namespace {

// The EXIF orientation of a JPEG, 1 to 8; 1 when it does not say.
int JpegOrientation(const std::string &jpeg) {
	const auto byte = [&](size_t at) {
		return at < jpeg.size() ? static_cast<unsigned char>(jpeg[at]) : 0U;
	};
	for (size_t at = 2; byte(at) == 0xFF && byte(at + 1) != 0xDA && at + 4 < jpeg.size();) {
		const size_t length = byte(at + 2) * 256 + byte(at + 3);
		if (byte(at + 1) == 0xE1 && jpeg.compare(at + 4, 6, std::string("Exif\0\0", 6)) == 0) {
			const size_t start = at + 10, end = std::min(jpeg.size(), at + 2 + length);
			const bool is_little = byte(start) == 'I';
			const auto number = [&](size_t place, size_t bytes) {
				size_t value = 0;
				for (size_t i = 0; i < bytes; i++) {
					value = value * 256 + byte(place + (is_little ? bytes - 1 - i : i));
				}
				return value;
			};
			const size_t directory = start + number(start + 4, 4);
			for (size_t entry = 0; entry < number(directory, 2) && directory + 14 + entry * 12 <= end; entry++) {
				const size_t place = directory + 2 + entry * 12;
				if (number(place, 2) == 0x0112) {
					const size_t orientation = number(place + 8, 2);
					return orientation >= 1 && orientation <= 8 ? static_cast<int>(orientation) : 1;
				}
			}
			return 1;
		}
		at += 2 + std::max<size_t>(length, 2);
	}
	return 1;
}

// Takes over `pix`.
Pix *Upright(Pix *pix, int orientation) {
	// Each orientation is a mirror image or not, and then a number of quarter turns clockwise.
	static const struct {
		bool is_mirrored;
		int quarters;
	} TURNS[] = {{false, 0}, {true, 0}, {false, 2}, {true, 2}, {true, 3}, {false, 1}, {true, 1}, {false, 3}};
	const auto &turn = TURNS[orientation - 1];
	if (turn.is_mirrored) {
		pixFlipLR(pix, pix);
	}
	Pix *turned = pixRotateOrth(pix, turn.quarters);
	pixDestroy(&pix);
	return turned;
}

// Dots per inch, so that the page has the size of the paper. Cameras and screens write 72 or
// nothing; such a picture gets a page as long as A4.
int Resolution(Pix *pix) {
	constexpr double A4_INCHES = 11.69;
	const int x = pixGetXRes(pix);
	if (x >= 100 && x <= 2400 && x == pixGetYRes(pix)) {
		return x;
	}
	return std::max(1, static_cast<int>(std::lround(std::max(pixGetWidth(pix), pixGetHeight(pix)) / A4_INCHES)));
}

// One picture as a PDF of one page; null when it does not decode.
L_BYTEA *OnePage(const std::string &picture) {
	const auto *data = reinterpret_cast<const l_uint8 *>(picture.data());
	const int severity = setMsgSeverity(L_SEVERITY_NONE);
	Pix *pix = picture.empty() ? nullptr : pixReadMem(data, picture.size());
	l_int32 format = IFF_UNKNOWN;
	l_uint8 *pdf = nullptr;
	size_t size = 0;
	if (pix) {
		findFileFormatBuffer(data, &format);
		const int orientation = format == IFF_JFIF_JPEG ? JpegOrientation(picture) : 1;
		const int resolution = Resolution(pix);
		L_COMP_DATA *page = nullptr;
		if (format == IFF_JFIF_JPEG && orientation == 1) {
			page = l_generateJpegDataMem(l_binaryCopy(data, picture.size()), picture.size(), 0);
		} else {
			pix = Upright(pix, orientation);
			const int depth = pixGetDepth(pix);
			pixGenerateCIData(pix,
			                  format == IFF_JFIF_JPEG ? L_JPEG_ENCODE
			                  : depth == 1            ? L_G4_ENCODE
			                                          : L_FLATE_ENCODE,
			                  90, 0, &page);
		}
		if (page) {
			page->res = resolution;
			cidConvertToPdfData(page, nullptr, &pdf, &size); // takes over `page`
		}
	}
	pixDestroy(&pix);
	setMsgSeverity(severity);
	L_BYTEA *bytes = pdf && size > 0 ? l_byteaInitFromMem(pdf, size) : nullptr;
	lept_free(pdf);
	return bytes;
}

} // namespace

std::string PicturesToPdf(const std::vector<std::string> &pictures) {
	L_PTRA *pages = ptraCreate(static_cast<l_int32>(pictures.size()));
	size_t bad = 0;
	for (size_t i = 0; i < pictures.size() && bad == 0; i++) {
		if (L_BYTEA *page = OnePage(pictures[i])) {
			ptraAdd(pages, page);
		} else {
			bad = i + 1;
		}
	}
	l_uint8 *data = nullptr;
	size_t size = 0;
	if (bad == 0) {
		ptraConcatenatePdfToData(pages, nullptr, &data, &size);
	}
	l_int32 last = -1;
	ptraGetMaxIndex(pages, &last);
	for (l_int32 i = 0; i <= last; i++) {
		auto *page = static_cast<L_BYTEA *>(ptraRemove(pages, i, L_NO_COMPACTION));
		l_byteaDestroy(&page);
	}
	ptraDestroy(&pages, 0, 0);
	std::string pdf(data ? reinterpret_cast<const char *>(data) : "", data ? size : 0);
	lept_free(data);
	if (bad > 0) {
		throw std::runtime_error("could not decode " +
		                         (pictures.size() > 1 ? "picture " + std::to_string(bad) : std::string("the picture")) +
		                         " (expected e.g. PNG, JPEG or TIFF)");
	}
	if (pdf.empty()) {
		throw std::runtime_error("could not put the pictures into a PDF");
	}
	return pdf;
}

} // namespace pdf_ocr
