// See page_ink.hpp.
#include "page_ink.hpp"

#include <leptonica/allheaders.h>

#include <algorithm>
#include <cmath>

namespace pdf_ocr {

void LeptonicaFree::operator()(Pix *picture) const {
	pixDestroy(&picture);
}

void LeptonicaFree::operator()(Pixa *pictures) const {
	pixaDestroy(&pictures);
}

// Frees `boxa`, which may be null.
static std::vector<PixelRect> TakeBoxes(Boxa *boxa) {
	std::vector<PixelRect> boxes;
	for (int i = 0; boxa && i < boxaGetCount(boxa); i++) {
		l_int32 x = 0, y = 0, w = 0, h = 0;
		boxaGetBoxGeometry(boxa, i, &x, &y, &w, &h);
		boxes.push_back({x, y, x + w, y + h});
	}
	boxaDestroy(&boxa);
	return boxes;
}

Pieces::Pieces(Pix *ink, int connectivity) {
	Pixa *pixa = nullptr;
	boxes = TakeBoxes(ink ? pixConnComp(ink, &pixa, connectivity) : nullptr);
	pictures.reset(pixa);
}

PixHolder Pieces::Picture(size_t i) const {
	return PixHolder(pixaGetPix(pictures.get(), static_cast<l_int32>(i), L_CLONE));
}

std::vector<PixelRect> PieceBoxes(Pix *ink) {
	return TakeBoxes(ink ? pixConnCompBB(ink, 8) : nullptr);
}

PixHolder Cut(Pix *picture, const PixelRect &box) {
	BOX *area = boxCreate(box.left, box.top, box.Width(), box.Height());
	PixHolder part(area ? pixClipRectangle(picture, area, nullptr) : nullptr);
	boxDestroy(&area);
	return part;
}

PixHolder Ink(Pix *grey) {
	Pix *ink = nullptr;
	pixOtsuAdaptiveThreshold(grey, pixGetWidth(grey), pixGetHeight(grey), 0, 0, 0.1f, nullptr, &ink);
	return PixHolder(ink);
}

// Whether letters stand in light on this dark piece of the page.
static bool HoldsLightLetters(Pix *grey, Pix *piece, int left, int top, double scale, int dpi) {
	static constexpr int FEW = 6;
	const int x = static_cast<int>(left / scale), y = static_cast<int>(top / scale);
	const PixHolder part = Cut(grey, {x, y, x + static_cast<int>(pixGetWidth(piece) / scale),
	                                  y + static_cast<int>(pixGetHeight(piece) / scale)});
	const PixHolder light(part ? pixThresholdToBinary(part.get(), 150) : nullptr);
	if (light) {
		pixInvert(light.get(), light.get());
	}
	int letters = 0;
	for (const auto &mark : PieceBoxes(light.get())) {
		const int w = mark.Width(), h = mark.Height();
		l_uint32 is_dark = 0;
		pixGetPixel(piece, static_cast<int>((mark.left + w / 2) * scale), static_cast<int>((mark.top + h / 2) * scale),
		            &is_dark);
		letters += is_dark && 15 * h > dpi && 2 * h < dpi && 2 * w < dpi && 50 * w > dpi;
	}
	return letters >= FEW;
}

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
	PixHolder small_page(pixScaleAreaMap(grey, scale, scale));
	const PixHolder dark(small_page ? pixThresholdToBinary(small_page.get(), DARK) : nullptr);
	small_page.reset();
	if (!dark) {
		return;
	}
	const int columns = pixGetWidth(dark.get()), rows = pixGetHeight(dark.get());
	// Light specks belong to the bed. A label in it does not.
	static constexpr int SPECK = 6, STROKE = 7;
	pixInvert(dark.get(), dark.get());
	const PixHolder light(pixSelectBySize(dark.get(), SPECK, SPECK, 8, L_SELECT_IF_EITHER, L_SELECT_IF_GT, nullptr));
	if (!light) {
		return;
	}
	pixInvert(light.get(), light.get());
	const PixHolder bed(pixOpenBrick(nullptr, light.get(), STROKE, STROKE));
	l_int32 pixels = 0;
	pixCountPixels(bed.get(), &pixels, nullptr);
	if (pixels < LEAST * columns * rows || pixels > NO_PAPER * columns * rows) {
		return;
	}
	const Pieces pieces(bed.get(), 4);
	for (size_t i = 0; i < pieces.boxes.size(); i++) {
		const auto &box = pieces.boxes[i];
		const int x = box.left, y = box.top, w = box.Width(), h = box.Height();
		const bool is_at_edge = x <= 1 || y <= 1 || x + w >= columns - 1 || y + h >= rows - 1;
		const PixHolder piece = pieces.Picture(i);
		pixCountPixels(piece.get(), &pixels, nullptr);
		if (!is_at_edge || pixels < LEAST * columns * rows || HoldsLightLetters(grey, piece.get(), x, y, scale, dpi)) {
			continue;
		}
		const PixHolder wide(pixAddBorder(piece.get(), 2, 0));
		const l_uint32 *mask = pixGetData(wide.get());
		const int words = pixGetWpl(wide.get()), line_words = pixGetWpl(grey);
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
	}
}

PixHolder GreyPicture(const unsigned char *data, int width, int height, int bytes_per_row, ImageFormat format) {
	PixHolder grey(pixCreate(width, height, 8));
	const int step = format == ImageFormat::RGB24 ? 3 : 4;
	for (int y = 0; grey && y < height; y++) {
		const unsigned char *from = data + static_cast<size_t>(y) * bytes_per_row;
		l_uint32 *to = pixGetData(grey.get()) + static_cast<size_t>(y) * pixGetWpl(grey.get());
		for (int x = 0; x < width; x++, from += step) {
			SET_DATA_BYTE(to, x, (from[0] + 2 * from[1] + from[2]) / 4);
		}
	}
	return grey;
}

std::vector<Box> LetterMarks(Pix *grey, int dpi, bool is_fine) {
	const int look_at = is_fine ? 300 : 150; // dpi
	const double shortest = is_fine ? 1.6 : 3.5, thinnest = is_fine ? 0.4 : 1.5;
	const float scale = std::min(1.0f, static_cast<float>(look_at) / static_cast<float>(dpi));
	const PixHolder page(scale < 1.0f ? pixScaleAreaMap(grey, scale, scale) : pixClone(grey));
	PixHolder ink;
	if (page) {
		// The thin strokes of small print are grey.
		ink = is_fine ? PixHolder(pixThresholdToBinary(page.get(), 150)) : Ink(page.get());
	}
	const double points = 72.0 / (dpi * scale), page_height = pixGetHeight(grey) * scale;
	std::vector<Box> marks;
	for (const auto &box : PieceBoxes(ink.get())) {
		const double wide = box.Width() * points, high = box.Height() * points, longer = std::max(wide, high),
		             shorter = std::min(wide, high);
		// Letters of 5 to 40 points, and words written in one stroke. No dust, no rules, no pictures.
		if (longer >= shortest && shorter >= thinnest && shorter <= 30 && longer <= 110 && longer <= 12 * shorter) {
			marks.push_back({box.left * points, (page_height - box.bottom) * points, box.right * points,
			                 (page_height - box.top) * points});
		}
	}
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
		area.box.Add(unread[i]);
	}
	areas.erase(std::remove_if(areas.begin(), areas.end(), [](const Area &area) { return area.marks < FEWEST_MARKS; }),
	            areas.end());
	std::sort(areas.begin(), areas.end(), [](const Area &a, const Area &b) { return a.marks > b.marks; });
	std::vector<Box> boxes;
	for (const auto &area : areas) {
		if (std::none_of(boxes.begin(), boxes.end(), [&](const Box &other) { return other.HoldsMiddleOf(area.box); })) {
			boxes.push_back(area.box);
		}
	}
	return boxes;
}

bool LinesRunDown(Pix *grey) {
	// Across its lines the ink of a text comes and goes. Along them it does not.
	static constexpr double CLEARLY = 1.5;
	const PixHolder ink(pixThresholdToBinary(grey, 150));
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
	const double down = changes(pixCountPixelsByRow(ink.get(), nullptr)),
	             across = changes(pixCountPixelsByColumn(ink.get()));
	return across > CLEARLY * down;
}

} // namespace pdf_ocr
