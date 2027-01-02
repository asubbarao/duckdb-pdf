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

// The letter-sized marks on the page, in the units of Word. Takes a grey page whose bed is cleared. With `is_fine`
// those of print below 5 points too, which dust looks like.
std::vector<Box> LetterMarks(Pix *grey, int dpi, bool is_fine = false);

// Whether the mark is in one of the words.
bool IsRead(const Box &mark, const std::vector<Word> &words);

// The share, 0 to 1, of the marks that are in none of the words. 0 when there are hardly any marks.
double UnreadShare(const std::vector<Box> &marks, const std::vector<Word> &words);

// The areas where several unread marks stand together, the one with the most first.
std::vector<Box> UnreadAreas(const std::vector<Box> &marks, const std::vector<Word> &words);

// Whether the lines of text in the picture run up and down.
bool LinesRunDown(Pix *grey);

} // namespace pdf_ocr
