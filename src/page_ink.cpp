// See page_ink.hpp.
#include "page_ink.hpp"

#include <leptonica/allheaders.h>

#include <algorithm>
#include <cmath>

namespace pdf_ocr {
namespace {

// Whether letters stand in light on this dark piece of the page.
bool HoldsLightLetters(Pix *grey, Pix *piece, int left, int top, double scale, int dpi) {
	static constexpr int FEW = 6;
	const int width = static_cast<int>(pixGetWidth(piece) / scale),
	          height = static_cast<int>(pixGetHeight(piece) / scale);
	BOX *box = boxCreate(static_cast<int>(left / scale), static_cast<int>(top / scale), width, height);
	Pix *part = pixClipRectangle(grey, box, nullptr);
	boxDestroy(&box);
	Pix *light = part ? pixThresholdToBinary(part, 150) : nullptr;
	pixDestroy(&part);
	if (light) {
		pixInvert(light, light);
	}
	Boxa *marks = light ? pixConnCompBB(light, 8) : nullptr;
	int letters = 0;
	for (int i = 0; marks && i < boxaGetCount(marks); i++) {
		l_int32 x = 0, y = 0, w = 0, h = 0;
		boxaGetBoxGeometry(marks, i, &x, &y, &w, &h);
		l_uint32 is_dark = 0;
		pixGetPixel(piece, static_cast<int>((x + w / 2) * scale), static_cast<int>((y + h / 2) * scale), &is_dark);
		letters += is_dark && 20 * h > dpi && 2 * h < dpi && 2 * w < dpi && 50 * w > dpi;
	}
	boxaDestroy(&marks);
	pixDestroy(&light);
	return letters >= FEW;
}

} // namespace

void ClearBed(Pix *grey, int dpi) {
	static constexpr int LOOK_AT = 400;     // pixels of the longer side; specks and letters are gone then
	static constexpr int DARK = 110;        // the bed, with its light specks
	static constexpr double LEAST = 0.01;   // of the page
	static constexpr double NO_PAPER = 0.7; // light writing on a dark page
	const int width = pixGetWidth(grey), height = pixGetHeight(grey);
	const float scale = static_cast<float>(LOOK_AT) / static_cast<float>(std::max(width, height));
	if (scale >= 0.5f) {
		return;
	}
	Pix *small_page = pixScaleAreaMap(grey, scale, scale);
	Pix *dark = small_page ? pixThresholdToBinary(small_page, DARK) : nullptr;
	pixDestroy(&small_page);
	if (!dark) {
		return;
	}
	const int columns = pixGetWidth(dark), rows = pixGetHeight(dark);
	Pix *bed = pixOpenBrick(nullptr, dark, 3, 3);
	pixDestroy(&dark);
	l_int32 pixels = 0;
	pixCountPixels(bed, &pixels, nullptr);
	if (pixels < LEAST * columns * rows || pixels > NO_PAPER * columns * rows) {
		pixDestroy(&bed);
		return;
	}
	Pixa *pieces = nullptr;
	Boxa *boxes = pixConnComp(bed, &pieces, 4);
	for (int i = 0; boxes && pieces && i < boxaGetCount(boxes); i++) {
		l_int32 x = 0, y = 0, w = 0, h = 0;
		boxaGetBoxGeometry(boxes, i, &x, &y, &w, &h);
		const bool is_at_edge = x <= 1 || y <= 1 || x + w >= columns - 1 || y + h >= rows - 1;
		Pix *piece = pixaGetPix(pieces, i, L_CLONE);
		pixCountPixels(piece, &pixels, nullptr);
		if (is_at_edge && pixels >= LEAST * columns * rows && !HoldsLightLetters(grey, piece, x, y, scale, dpi)) {
			Pix *wide = pixAddBorder(piece, 2, 0);
			pixDilateBrick(wide, wide, 3, 3);
			const l_uint32 *mask = pixGetData(wide);
			const int words = pixGetWpl(wide), line_words = pixGetWpl(grey);
			l_uint32 *data = pixGetData(grey);
			const int first = std::max(0, static_cast<int>((y - 1) / scale)),
			          last = std::min(height, static_cast<int>((y + h + 1) / scale) + 1);
			const int from = std::max(0, static_cast<int>((x - 1) / scale)),
			          to = std::min(width, static_cast<int>((x + w + 1) / scale) + 1);
			for (int row = first; row < last; row++) {
				const int mask_row = std::min(h + 3, std::max(0, static_cast<int>(row * scale) - y + 2));
				const l_uint32 *mask_line = mask + static_cast<size_t>(mask_row) * words;
				l_uint32 *line = data + static_cast<size_t>(row) * line_words;
				for (int column = from; column < to; column++) {
					const int mask_column = std::min(w + 3, std::max(0, static_cast<int>(column * scale) - x + 2));
					if (GET_DATA_BIT(mask_line, mask_column)) {
						SET_DATA_BYTE(line, column, 255);
					}
				}
			}
			pixDestroy(&wide);
		}
		pixDestroy(&piece);
	}
	boxaDestroy(&boxes);
	pixaDestroy(&pieces);
	pixDestroy(&bed);
}

double UnreadShare(const unsigned char *data, int width, int height, int bytes_per_row, ImageFormat format, int dpi,
                   const std::vector<Word> &words) {
	static constexpr int LOOK_AT = 150;  // dpi
	static constexpr int FEW_MARKS = 15; // a page number, dust
	dpi = dpi > 0 ? dpi : 300;
	Pix *grey = pixCreate(width, height, 8);
	if (!grey) {
		return 0;
	}
	const int step = format == ImageFormat::RGB24 ? 3 : 4;
	for (int y = 0; y < height; y++) {
		const unsigned char *from = data + static_cast<size_t>(y) * bytes_per_row;
		l_uint32 *to = pixGetData(grey) + static_cast<size_t>(y) * pixGetWpl(grey);
		for (int x = 0; x < width; x++, from += step) {
			SET_DATA_BYTE(to, x, (from[0] + 2 * from[1] + from[2]) / 4);
		}
	}
	ClearBed(grey, dpi);
	// The marks are looked at in the size that they have at 150 dpi, or as they are.
	const float scale = std::min(1.0f, static_cast<float>(LOOK_AT) / static_cast<float>(dpi));
	Pix *page = scale < 1.0f ? pixScaleAreaMap(grey, scale, scale) : pixClone(grey);
	pixDestroy(&grey);
	Pix *ink = nullptr;
	if (page) {
		pixOtsuAdaptiveThreshold(page, pixGetWidth(page), pixGetHeight(page), 0, 0, 0.1f, nullptr, &ink);
	}
	pixDestroy(&page);
	Boxa *boxes = ink ? pixConnCompBB(ink, 8) : nullptr;
	pixDestroy(&ink);
	const double points = 72.0 / (dpi * scale), page_height = height * scale;
	double marks = 0, unread = 0;
	for (int i = 0; boxes && i < boxaGetCount(boxes); i++) {
		l_int32 x = 0, y = 0, w = 0, h = 0;
		boxaGetBoxGeometry(boxes, i, &x, &y, &w, &h);
		const double wide = w * points, high = h * points, longer = std::max(wide, high),
		             shorter = std::min(wide, high);
		// Letters of 5 to 40 points, and words written in one stroke. No dust, no rules, no pictures.
		if (longer < 3.5 || shorter < 1.5 || shorter > 30 || longer > 110 || longer > 12 * shorter) {
			continue;
		}
		const double middle_x = (x + 0.5 * w) * points, middle_y = (page_height - y - 0.5 * h) * points;
		marks++;
		unread += std::none_of(words.begin(), words.end(), [&](const Word &word) {
			const double room = 0.3 * std::min(word.x1 - word.x0, word.y1 - word.y0) + 1;
			return middle_x > word.x0 - room && middle_x < word.x1 + room && middle_y > word.y0 - room &&
			       middle_y < word.y1 + room;
		});
	}
	boxaDestroy(&boxes);
	return marks < FEW_MARKS ? 0 : unread / marks;
}

} // namespace pdf_ocr
