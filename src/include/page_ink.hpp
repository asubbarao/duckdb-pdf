// What lies on a scan besides the words that were read: the scanner's dark bed around the paper, and writing that no
// engine has read. Leptonica only.
#pragma once

#include "ocr_ops.hpp"

#include <memory>

struct Pix;
struct Pixa;

namespace pdf_ocr {

struct LeptonicaFree {
	void operator()(Pix *picture) const;
	void operator()(Pixa *pictures) const;
};
using PixHolder = std::unique_ptr<Pix, LeptonicaFree>;

// A box in pixels of a picture; y goes down.
struct PixelRect {
	int left, top, right, bottom;

	int Width() const {
		return right - left;
	}
	int Height() const {
		return bottom - top;
	}
	// Makes it large enough for another box too.
	void Add(const PixelRect &other) {
		*this = {std::min(left, other.left), std::min(top, other.top), std::max(right, other.right),
		         std::max(bottom, other.bottom)};
	}
	// Whether the two stand on one line: they share half the height of the lower one.
	bool Beside(const PixelRect &other) const {
		return 2 * (std::min(bottom, other.bottom) - std::max(top, other.top)) >= std::min(Height(), other.Height());
	}
};

// The connected pieces of black in a picture of one bit, each with its own picture. Two pixels are
// connected along their sides, or with a `connectivity` of 8 at their corners too.
struct Pieces {
	Pieces() = default;
	Pieces(Pix *ink, int connectivity);
	PixHolder Picture(size_t i) const;

	std::vector<PixelRect> boxes;

private:
	std::unique_ptr<Pixa, LeptonicaFree> pictures;
};

// Only the boxes of the pieces, which is faster. None without a picture.
std::vector<PixelRect> PieceBoxes(Pix *ink);

// A part of a picture. Null when it has none of it, or there is no memory.
PixHolder Cut(Pix *picture, const PixelRect &box);

// The print on a grey page in black, by one threshold that fits the whole page.
PixHolder Ink(Pix *grey);

// Makes the dark area around the paper white, such as the lid of a scanner around a card. The specks in it are
// letters to an engine, and a page can come out empty because of them. Leaves a dark band with writing on it alone.
void ClearBed(Pix *grey, int dpi);

// The picture in grey, 8 bits. Null when there is no memory.
PixHolder GreyPicture(const unsigned char *data, int width, int height, int bytes_per_row, ImageFormat format);

// Whether the mark is in one of the words.
bool IsRead(const Box &mark, const std::vector<Word> &words);

// The marks on a page that are writing: each stands close beside one of its own size.
struct Writing {
	std::vector<Box> letters;   // pixels, y goes down
	size_t along = 0, down = 0; // how many have that neighbour beside them, and how many above or below
	double height = 0;          // the usual letter's
};
Writing FindWriting(Pix *grey, int dpi);

} // namespace pdf_ocr
