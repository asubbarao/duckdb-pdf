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

// Whether something light lies on a dark page that can be a sheet or a label. Light letters on black are smaller.
static bool HoldsPaper(Pix *grey, int dark, int dpi) {
	const PixHolder light(pixThresholdToBinary(grey, dark));
	if (light) {
		pixInvert(light.get(), light.get());
	}
	const auto pieces = PieceBoxes(light.get());
	return std::any_of(pieces.begin(), pieces.end(),
	                   [&](const PixelRect &piece) { return 2 * piece.Width() > dpi && 15 * piece.Height() > dpi; });
}

void ClearBed(Pix *grey, int dpi) {
	static constexpr int LOOK_AT = 800;   // pixels of the longer side; letters are thin then
	static constexpr int DARK = 110;      // the bed, with its light specks
	static constexpr double LEAST = 0.01; // of the page
	static constexpr double MOSTLY = 0.7; // a dark page, or a small sheet on the bed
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
	if (pixels < LEAST * columns * rows || (pixels > MOSTLY * columns * rows && !HoldsPaper(grey, DARK, dpi))) {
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

// The marks on a page that can be letters of 2 to 40 points, or words written in one stroke, in pixels. No rules, no
// pictures. Dust can be among them.
static std::vector<Box> LetterMarks(Pix *grey, double dpi) {
	static constexpr double LOOK_AT = 300; // dpi
	const double scale = std::min(1.0, LOOK_AT / dpi);
	const auto factor = static_cast<l_float32>(scale);
	const PixHolder page(scale < 1 ? pixScaleAreaMap(grey, factor, factor) : pixClone(grey));
	// The thin strokes of small print are grey.
	const PixHolder ink(page ? pixThresholdToBinary(page.get(), 150) : nullptr);
	const double point = dpi * scale / 72;
	std::vector<Box> marks;
	for (const auto &box : PieceBoxes(ink.get())) {
		const int longer = std::max(box.Width(), box.Height()), shorter = std::min(box.Width(), box.Height());
		if (longer >= 1.6 * point && shorter >= 0.4 * point && shorter <= 30 * point && longer <= 110 * point &&
		    longer <= 12 * shorter) {
			marks.push_back({box.left / scale, box.top / scale, box.right / scale, box.bottom / scale});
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

Writing FindWriting(Pix *grey, int dpi) {
	static constexpr double ALIKE = 1.8, CLOSE = 0.7;
	Writing writing;
	auto marks = LetterMarks(grey, dpi > 0 ? dpi : 300);
	std::sort(marks.begin(), marks.end(), [](const Box &a, const Box &b) { return a.x0 < b.x0; });
	std::vector<double> heights, widths;
	for (size_t i = 0; i < marks.size(); i++) {
		const Box &mark = marks[i];
		const double w = mark.x1 - mark.x0, h = mark.y1 - mark.y0, size = std::max(w, h);
		double beside = 1e9, above = 1e9;
		const auto look = [&](const Box &other) {
			const double other_size = std::max(other.x1 - other.x0, other.y1 - other.y0);
			if (other_size > ALIKE * size || ALIKE * other_size < size) {
				return;
			}
			const double gap_x = std::max(other.x0 - mark.x1, mark.x0 - other.x1),
			             gap_y = std::max(other.y0 - mark.y1, mark.y0 - other.y1);
			if (gap_y < -0.4 * h && gap_x >= -1) {
				beside = std::min(beside, gap_x);
			}
			if (gap_x < -0.4 * w && gap_y >= -1) {
				above = std::min(above, gap_y);
			}
		};
		for (size_t j = i; j-- > 0 && marks[j].x0 > mark.x0 - 3 * size;) {
			look(marks[j]);
		}
		for (size_t j = i + 1; j < marks.size() && marks[j].x0 < mark.x1 + size; j++) {
			look(marks[j]);
		}
		if (std::min(beside, above) < CLOSE * size && beside != above) {
			(beside < above ? writing.along : writing.down)++;
			writing.letters.push_back(mark);
			heights.push_back(h);
			widths.push_back(w);
		}
	}
	// On a page that lies on its side the letters are as high as they look wide.
	auto &sizes = writing.down > writing.along ? widths : heights;
	const auto middle = sizes.begin() + static_cast<std::ptrdiff_t>(sizes.size() / 2);
	if (middle != sizes.end()) {
		std::nth_element(sizes.begin(), middle, sizes.end());
		writing.height = *middle;
	}
	return writing;
}

} // namespace pdf_ocr
