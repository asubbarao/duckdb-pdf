// Takes glyphs out of a page's content streams. For qpdf sources only (C++17).
#pragma once

#include "qpdf_ops.hpp"

#include <vector>

class QPDF;
class QPDFPageObjectHelper;

namespace pdf_qpdf {

// Rewrites a page and the forms it draws without the removed glyphs, and paints the bars
// over it. `strings` must be every string the page draws, in order. Throws, before the
// page is changed, when the content does not match them or cannot be followed.
void RedactPageContent(QPDF &doc, QPDFPageObjectHelper &page, const std::vector<RedactedString> &strings,
                       const std::vector<RedactBar> &bars);

} // namespace pdf_qpdf
