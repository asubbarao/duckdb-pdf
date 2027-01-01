// Pictures as the pages of a PDF. Plain std types; leptonica stays in picture_pdf.cpp.
#pragma once

#include <string>
#include <vector>

namespace pdf_ocr {

// A PDF with one page for each encoded picture (JPEG, PNG, TIFF and what else leptonica reads),
// which fills it. A JPEG goes in as it is, without a loss. A photo that says by EXIF that the
// camera was turned is set upright. Throws std::runtime_error when one does not decode; `index` of
// that picture, from 1, is in the message when there are several.
std::string PicturesToPdf(const std::vector<std::string> &pictures);

} // namespace pdf_ocr
