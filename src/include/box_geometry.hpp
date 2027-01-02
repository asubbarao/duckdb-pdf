// What the page code does with boxes: anything that has the edges x0, y0, x1 and y1.
//
// Standard types only, so that the sources that see Poppler's private headers can use it too.
#pragma once

#include <algorithm>

namespace duckdb {

template <class BOX, class OTHER>
void SetBox(BOX &box, const OTHER &other) {
	box.x0 = other.x0;
	box.y0 = other.y0;
	box.x1 = other.x1;
	box.y1 = other.y1;
}

// Makes a box reach around another one as well.
template <class BOX, class OTHER>
void GrowBox(BOX &box, const OTHER &other) {
	box.x0 = std::min(box.x0, other.x0);
	box.y0 = std::min(box.y0, other.y0);
	box.x1 = std::max(box.x1, other.x1);
	box.y1 = std::max(box.y1, other.y1);
}

// Lays a box as it lies when the page is turned until text with this many quarter turns is
// upright. With a `size` of at least the page's width and height all positions stay positive.
template <class BOX>
void TurnUpright(int rotation, BOX &box, double size = 0.0) {
	const double left = box.x0, top = box.y0, right = box.x1, bottom = box.y1;
	if (rotation == 1) {
		box.x0 = top, box.y0 = size - right, box.x1 = bottom, box.y1 = size - left;
	} else if (rotation == 2) {
		box.x0 = size - right, box.y0 = size - bottom, box.x1 = size - left, box.y1 = size - top;
	} else if (rotation == 3) {
		box.x0 = size - bottom, box.y0 = left, box.x1 = size - top, box.y1 = right;
	}
}

// Where a word starts and ends along the direction its line is read: upright text runs left
// to right, a quarter turn top to bottom (1) or bottom to top (3), and upside-down text right
// to left. The words of a turned line all share one x, so only this sorts them as they are read.
struct ReadingExtent {
	double start;
	double end;

	template <class WORD>
	explicit ReadingExtent(const WORD &word) {
		switch (word.rotation & 3) {
		case 1:
			start = word.y0, end = word.y1;
			break;
		case 2:
			start = -word.x1, end = -word.x0;
			break;
		case 3:
			start = -word.y1, end = -word.y0;
			break;
		default:
			start = word.x0, end = word.x1;
			break;
		}
	}
};

// Sets how far a box reaches across its line: `up` above the baseline and `down` below it, for
// text of any rotation.
template <class BOX>
void SetHeightAroundBaseline(BOX &box, int rotation, double baseline, double up, double down) {
	switch (rotation & 3) {
	case 0:
		box.y0 = baseline - up;
		box.y1 = baseline + down;
		break;
	case 1:
		box.x0 = baseline - down;
		box.x1 = baseline + up;
		break;
	case 2:
		box.y0 = baseline - down;
		box.y1 = baseline + up;
		break;
	default:
		box.x0 = baseline - up;
		box.x1 = baseline + down;
		break;
	}
}

} // namespace duckdb
