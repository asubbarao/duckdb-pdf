// What lies on a scan besides the words that were read: the scanner's dark bed around the paper, and writing that no
// engine has read. Leptonica only.
#pragma once

#include "ocr_ops.hpp"

struct Pix;

namespace pdf_ocr {

// Makes the dark area around the paper white, such as the lid of a scanner around a card. The specks in it are
// letters to an engine, and a page can come out empty because of them. Leaves a dark band with writing on it alone.
void ClearBed(Pix *grey, int dpi);

// The picture in grey, 8 bits. Null when there is no memory. The caller frees it.
Pix *GreyPicture(const unsigned char *data, int width, int height, int bytes_per_row, ImageFormat format);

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
