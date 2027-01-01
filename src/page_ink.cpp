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
		letters += is_dark && 15 * h > dpi && 2 * h < dpi && 2 * w < dpi && 50 * w > dpi;
	}
	boxaDestroy(&marks);
	pixDestroy(&light);
	return letters >= FEW;
}

} // namespace

void ClearBed(Pix *grey, int dpi) {
	static constexpr int LOOK_AT = 800;     // pixels of the longer side; letters are thin then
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
	// Light specks belong to the bed. A label in it does not.
	static constexpr int SPECK = 6, STROKE = 7;
	pixInvert(dark, dark);
	Pix *light = pixSelectBySize(dark, SPECK, SPECK, 8, L_SELECT_IF_EITHER, L_SELECT_IF_GT, nullptr);
	pixDestroy(&dark);
	if (!light) {
		return;
	}
	pixInvert(light, light);
	Pix *bed = pixOpenBrick(nullptr, light, STROKE, STROKE);
	pixDestroy(&light);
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

Pix *GreyPicture(const unsigned char *data, int width, int height, int bytes_per_row, ImageFormat format) {
	Pix *grey = pixCreate(width, height, 8);
	const int step = format == ImageFormat::RGB24 ? 3 : 4;
	for (int y = 0; grey && y < height; y++) {
		const unsigned char *from = data + static_cast<size_t>(y) * bytes_per_row;
		l_uint32 *to = pixGetData(grey) + static_cast<size_t>(y) * pixGetWpl(grey);
		for (int x = 0; x < width; x++, from += step) {
			SET_DATA_BYTE(to, x, (from[0] + 2 * from[1] + from[2]) / 4);
		}
	}
	return grey;
}

std::vector<Box> LetterMarks(Pix *grey, int dpi, bool is_fine) {
	const int look_at = is_fine ? 300 : 150; // dpi
	const double shortest = is_fine ? 1.6 : 3.5, thinnest = is_fine ? 0.4 : 1.5;
	dpi = dpi > 0 ? dpi : 300;
	const float scale = std::min(1.0f, static_cast<float>(look_at) / static_cast<float>(dpi));
	Pix *page = scale < 1.0f ? pixScaleAreaMap(grey, scale, scale) : pixClone(grey);
	Pix *ink = nullptr;
	if (page && is_fine) {
		ink = pixThresholdToBinary(page, 150); // the thin strokes of small print are grey
	} else if (page) {
		pixOtsuAdaptiveThreshold(page, pixGetWidth(page), pixGetHeight(page), 0, 0, 0.1f, nullptr, &ink);
	}
	pixDestroy(&page);
	Boxa *boxes = ink ? pixConnCompBB(ink, 8) : nullptr;
	pixDestroy(&ink);
	const double points = 72.0 / (dpi * scale), page_height = pixGetHeight(grey) * scale;
	std::vector<Box> marks;
	for (int i = 0; boxes && i < boxaGetCount(boxes); i++) {
		l_int32 x = 0, y = 0, w = 0, h = 0;
		boxaGetBoxGeometry(boxes, i, &x, &y, &w, &h);
		const double wide = w * points, high = h * points, longer = std::max(wide, high),
		             shorter = std::min(wide, high);
		// Letters of 5 to 40 points, and words written in one stroke. No dust, no rules, no pictures.
		if (longer >= shortest && shorter >= thinnest && shorter <= 30 && longer <= 110 && longer <= 12 * shorter) {
			marks.push_back({x * points, (page_height - y - h) * points, (x + w) * points, (page_height - y) * points});
		}
	}
	boxaDestroy(&boxes);
	return marks;
}

bool IsRead(const Box &mark, const std::vector<Word> &words) {
	const double x = 0.5 * (mark.x0 + mark.x1), y = 0.5 * (mark.y0 + mark.y1);
	return std::any_of(words.begin(), words.end(), [&](const Word &word) {
		const double room = 0.3 * std::min(word.x1 - word.x0, word.y1 - word.y0) + 1;
		return x > word.x0 - room && x < word.x1 + room && y > word.y0 - room && y < word.y1 + room;
	});
}

double UnreadShare(const std::vector<Box> &marks, const std::vector<Word> &words) {
	static constexpr size_t FEW_MARKS = 15; // a page number, dust
	if (marks.size() < FEW_MARKS) {
		return 0;
	}
	const auto unread =
	    std::count_if(marks.begin(), marks.end(), [&](const Box &mark) { return !IsRead(mark, words); });
	return static_cast<double>(unread) / static_cast<double>(marks.size());
}

std::vector<Box> UnreadAreas(const std::vector<Box> &marks, const std::vector<Word> &words) {
	static constexpr double NEAR_X = 20, NEAR_Y = 14; // points from one mark to the next
	static constexpr size_t FEWEST_MARKS = 10, MOST_MARKS = 4000;
	std::vector<Box> unread;
	for (const auto &mark : marks) {
		if (unread.size() < MOST_MARKS && !IsRead(mark, words)) {
			unread.push_back(mark);
		}
	}
	std::sort(unread.begin(), unread.end(), [](const Box &a, const Box &b) { return a.x0 < b.x0; });
	std::vector<size_t> group(unread.size());
	for (size_t i = 0; i < group.size(); i++) {
		group[i] = i;
	}
	const auto root = [&](size_t i) {
		while (group[i] != i) {
			i = group[i] = group[group[i]];
		}
		return i;
	};
	for (size_t i = 0; i < unread.size(); i++) {
		for (size_t j = i + 1; j < unread.size() && unread[j].x0 < unread[i].x1 + NEAR_X; j++) {
			if (unread[j].y0 < unread[i].y1 + NEAR_Y && unread[i].y0 < unread[j].y1 + NEAR_Y) {
				group[root(j)] = root(i);
			}
		}
	}
	struct Area {
		Box box;
		size_t marks;
	};
	std::vector<Area> areas(unread.size(), Area {{1e9, 1e9, -1e9, -1e9}, 0});
	for (size_t i = 0; i < unread.size(); i++) {
		auto &area = areas[root(i)];
		area.marks++;
		area.box = {std::min(area.box.x0, unread[i].x0), std::min(area.box.y0, unread[i].y0),
		            std::max(area.box.x1, unread[i].x1), std::max(area.box.y1, unread[i].y1)};
	}
	areas.erase(std::remove_if(areas.begin(), areas.end(), [](const Area &area) { return area.marks < FEWEST_MARKS; }),
	            areas.end());
	std::sort(areas.begin(), areas.end(), [](const Area &a, const Area &b) { return a.marks > b.marks; });
	std::vector<Box> boxes;
	for (const auto &area : areas) {
		const double x = 0.5 * (area.box.x0 + area.box.x1), y = 0.5 * (area.box.y0 + area.box.y1);
		if (std::none_of(boxes.begin(), boxes.end(), [&](const Box &other) {
			    return x > other.x0 && x < other.x1 && y > other.y0 && y < other.y1;
		    })) {
			boxes.push_back(area.box);
		}
	}
	return boxes;
}

bool LinesRunDown(Pix *grey) {
	// Across its lines the ink of a text comes and goes. Along them it does not.
	static constexpr double CLEARLY = 1.5;
	Pix *ink = pixThresholdToBinary(grey, 150);
	if (!ink) {
		return false;
	}
	const auto changes = [](Numa *sums) {
		double total = 0, all = 0;
		for (int i = 1; sums && i < numaGetCount(sums); i++) {
			l_float32 before = 0, here = 0;
			numaGetFValue(sums, i - 1, &before);
			numaGetFValue(sums, i, &here);
			total += std::fabs(here - before);
			all += here;
		}
		numaDestroy(&sums);
		return all > 0 ? total / all : 0.0;
	};
	const double down = changes(pixCountPixelsByRow(ink, nullptr)), across = changes(pixCountPixelsByColumn(ink));
	pixDestroy(&ink);
	return across > CLEARLY * down;
}

} // namespace pdf_ocr
