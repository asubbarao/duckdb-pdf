// A page as pixels.
#include "page_image.hpp"
#include "memory_reservation.hpp"
#include "pdf_input.hpp"

namespace duckdb {
namespace pdf {

poppler::image RenderPageImage(ClientContext &context, const string &function, poppler::page &page, int page_no,
                               int dpi) {
	PopplerDocGuard poppler_guard;
	PreparePopplerForRendering();
	const auto size = PageDisplayDimensions(page);
	const double width = std::ceil(size.first * dpi / 72.0);
	const double height = std::ceil(size.second * dpi / 72.0);
	const double bytes = width * height * 4;
	if (bytes > NumericLimits<int32_t>::Maximum()) {
		throw InvalidInputException("%s: page %d would be %.0f x %.0f pixels at %d dpi, which is too large; use a "
		                            "lower dpi",
		                            function, page_no, width, height, dpi);
	}
	// Poppler draws into one buffer and returns a copy of it.
	MemoryReservation memory(context, static_cast<idx_t>(bytes) * 2);
	poppler::page_renderer renderer;
	renderer.set_render_hint(poppler::page_renderer::antialiasing, true);
	renderer.set_render_hint(poppler::page_renderer::text_antialiasing, true);
	auto image = renderer.render_page(&page, dpi, dpi);
	pdf_interrupt::Check(); // the page is not complete then
	if (!image.is_valid() || image.width() <= 0 || image.height() <= 0) {
		throw IOException("%s: failed to render page %d", function, page_no);
	}
	return image;
}

} // namespace pdf
} // namespace duckdb
