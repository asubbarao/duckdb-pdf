// Which glyphs a redaction takes off a page, and whether the result holds.
#include "redact_text.hpp"

#include <algorithm>
#include <cmath>

namespace duckdb {
namespace pdf {

using pdf_page::Area;
using pdf_page::DrawnShape;
using pdf_qpdf::RedactBar;

// A bar takes a glyph once it covers this share of it, across and up. The boxes of
// neighbouring letters and lines touch, so a bar drawn around one word covers a sliver of
// what stands beside it.
static constexpr double COVERED_WIDTH_RATIO = 0.15;
static constexpr double COVERED_HEIGHT_RATIO = 0.2;

// An underline or the box around a table cell says nothing, but many small boxes under a
// bar can be a bar code.
static constexpr size_t MAX_SIMPLE_SHAPES_UNDER_BAR = 4;

static double Shared(double a0, double a1, double b0, double b1) {
	return std::min(a1, b1) - std::max(a0, b0);
}

static bool Covers(const RedactBar &bar, const Area &glyph) {
	const double height = glyph.y1 - glyph.y0;
	const double width = std::max(glyph.x1 - glyph.x0, 0.05 * height); // accents take no room
	return Shared(bar.x, bar.x + bar.w, glyph.x0, glyph.x0 + width) > COVERED_WIDTH_RATIO * std::min(width, bar.w) &&
	       Shared(bar.y, bar.y + bar.h, glyph.y0, glyph.y1) > COVERED_HEIGHT_RATIO * std::min(height, bar.h);
}

static bool IsCovered(const std::vector<RedactBar> &bars, const Area &glyph) {
	return std::any_of(bars.begin(), bars.end(), [&](const RedactBar &bar) { return Covers(bar, glyph); });
}

static bool Touches(const RedactBar &bar, const Area &area) {
	return Shared(bar.x, bar.x + bar.w, area.x0, area.x1) >= 0.0 &&
	       Shared(bar.y, bar.y + bar.h, area.y0, area.y1) >= 0.0;
}

static bool Contains(const RedactBar &bar, const Area &area) {
	return area.x0 >= bar.x && area.x1 <= bar.x + bar.w && area.y0 >= bar.y && area.y1 <= bar.y + bar.h;
}

static std::string ObstacleUnder(const RedactBar &bar, const std::vector<DrawnShape> &shapes) {
	size_t simple = 0;
	for (const auto &shape : shapes) {
		if (!shape.is_simple && Touches(bar, shape.area)) {
			return "a picture or drawing is under the box";
		}
		simple += Contains(bar, shape.area);
	}
	return simple > MAX_SIMPLE_SHAPES_UNDER_BAR ? "a drawing is under the box" : "";
}

TextRedaction PlanTextRedaction(const pdf_page::PageDrawing &page, const std::vector<RedactBar> &bars) {
	TextRedaction plan;
	for (const auto &bar : bars) {
		plan.obstacle = ObstacleUnder(bar, page.shapes);
		if (!plan.obstacle.empty()) {
			return plan;
		}
	}
	for (const auto &string : page.strings) {
		if (!string.is_complete) {
			plan.obstacle = "the page has hidden or vertical text";
			return plan;
		}
		pdf_qpdf::RedactedString redacted;
		redacted.bytes = string.bytes;
		for (const auto &glyph : string.glyphs) {
			const bool is_removed = IsCovered(bars, glyph.area);
			redacted.glyphs.push_back({static_cast<size_t>(glyph.bytes), glyph.advance, is_removed});
			if (!is_removed) {
				plan.kept.push_back(glyph.area);
			}
		}
		plan.strings.push_back(std::move(redacted));
	}
	return plan;
}

bool TextRedactionHolds(const TextRedaction &plan, const pdf_page::PageDrawing &written,
                        const std::vector<RedactBar> &bars) {
	// Rounding moves a glyph by far less than this many points.
	constexpr double SAME_PLACE = 0.1;
	size_t next = 0;
	for (const auto &string : written.strings) {
		for (const auto &glyph : string.glyphs) {
			if (next == plan.kept.size() || IsCovered(bars, glyph.area)) {
				return false;
			}
			const auto &before = plan.kept[next++];
			if (!(std::fabs(before.x0 - glyph.area.x0) < SAME_PLACE &&
			      std::fabs(before.y0 - glyph.area.y0) < SAME_PLACE)) {
				return false;
			}
		}
		if (!string.is_complete) {
			return false;
		}
	}
	return next == plan.kept.size();
}

} // namespace pdf
} // namespace duckdb
