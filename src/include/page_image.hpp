// A page as pixels.
#pragma once

#include "pdf_common.hpp"

namespace duckdb {
namespace pdf {

// Renders a page (1-based `page_no`, for errors) with smooth edges, as every function that
// shows a page to the user or paints on it does. Throws when it cannot, also when the page
// would have more pixels than Poppler can hold: it would then return a picture of one pixel.
poppler::image RenderPageImage(ClientContext &context, const string &function, poppler::page &page, int page_no,
                               int dpi);

} // namespace pdf
} // namespace duckdb
