// What lies on a scan besides the words that were read: the scanner's dark bed around the paper, and writing that no
// engine has read. Leptonica only.
#pragma once

#include "ocr_ops.hpp"

struct Pix;

namespace pdf_ocr {

// Makes the dark area around the paper white, such as the lid of a scanner around a card. The specks in it are
// letters to an engine, and a page can come out empty because of them. Leaves a dark band with writing on it alone.
void ClearBed(Pix *grey, int dpi);

// The share, 0 to 1, of the letter-sized marks on the page that are in none of the words. 0 when there are hardly any.
double UnreadShare(const unsigned char *data, int width, int height, int bytes_per_row, ImageFormat format, int dpi,
                   const std::vector<Word> &words);

} // namespace pdf_ocr
