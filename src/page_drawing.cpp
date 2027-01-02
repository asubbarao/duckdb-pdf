// What a page draws and where, through Poppler's private API (C++20 TU).
//
// MUST NOT include duckdb.hpp, for the reason given in poppler_private_ops.cpp.

#include "page_drawing.hpp"
#include "box_geometry.hpp"
#include "poppler_compat.hpp"

#include "GfxFont.h"
#include "GfxState.h"
#include "Object.h"
#include "OutputDev.h"
#include "PDFDoc.h"
#include "Stream.h"
#include "goo/GooString.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <initializer_list>
#include <limits>
#include <optional>
#include <string>
#include <utility>

namespace duckdb {
namespace pdf_page {

namespace {

// Letters reach about this far above and below the line they stand on, in font sizes.
// What a font declares can be twice as much, or nothing.
constexpr double GLYPH_ASCENT = 0.75;
constexpr double GLYPH_DESCENT = 0.22;

using Matrix6 = std::array<double, 6>;

std::pair<double, double> Apply(const Matrix6 &m, double x, double y) {
	return {m[0] * x + m[2] * y + m[4], m[1] * x + m[3] * y + m[5]};
}

std::optional<Matrix6> Inverse(const Matrix6 &m) {
	const double determinant = m[0] * m[3] - m[1] * m[2];
	if (!std::isfinite(determinant) || std::fabs(determinant) < 1e-12) {
		return std::nullopt;
	}
	return Matrix6 {m[3] / determinant,
	                -m[1] / determinant,
	                -m[2] / determinant,
	                m[0] / determinant,
	                (m[2] * m[5] - m[3] * m[4]) / determinant,
	                (m[1] * m[4] - m[0] * m[5]) / determinant};
}

// The result and the last parameter of a function that changed both.
template <class RESULT, class MATRIX>
struct SoftMaskSignature {
	using Result = RESULT;
	using Matrix = MATRIX;
};
template <class RESULT, class MATRIX>
SoftMaskSignature<RESULT, MATRIX> SignatureOf(RESULT (OutputDev::*)(GfxState *, Object *, Stream *, int, int, bool,
                                                                    bool, MATRIX));
using SoftMask = decltype(SignatureOf(&OutputDev::setSoftMaskFromImageMask));
using SoftMaskResult = SoftMask::Result;
using SoftMaskMatrix = SoftMask::Matrix;

class DrawingOutput : public OutputDev {
public:
	bool upsideDown() override {
		return true;
	}
	bool useDrawChar() override {
		return true;
	}
	bool interpretType3Chars() override {
		return false;
	}

	void startPage(int, GfxState *state, XRef *) override {
		const auto &ctm = state->getCTM();
		to_page = Inverse({ctm[0], ctm[1], ctm[2], ctm[3], ctm[4], ctm[5]});
	}

	// One of each pair overrides what this version of Poppler calls; see poppler_compat.hpp.
	void beginString(GfxState *, const GooString *text) {
		StartString(TextOf(text));
	}
	void beginString(GfxState *, const std::string &text) {
		StartString(text);
	}
	void StartString(std::string bytes) {
		drawing.strings.emplace_back();
		drawing.strings.back().bytes = std::move(bytes);
		glyph_bytes = 0;
		is_horizontal = true;
	}
	void drawChar(GfxState *state, double x, double y, double dx, double dy, double, double, CharCode, int bytes,
	              const Unicode *characters, int length) override {
		if (drawing.strings.empty()) {
			return;
		}
		drawing.has_visible_text |= (state->getRender() & 3) != 3;
		DrawnGlyph glyph;
		glyph.bytes = bytes;
		glyph.has_character = length > 0 && characters[0] >= 0x20;
		glyph_bytes += static_cast<size_t>(bytes);
		// Back from the user space to the text space the TJ numbers move in.
		const auto &m = state->getTextMat();
		const auto to_text = Inverse({m[0], m[1], m[2], m[3], 0.0, 0.0});
		const double unit = state->getFontSize() * state->getHorizScaling();
		if (!to_text || !(std::fabs(unit) > 1e-9) || static_cast<int>(state->getFont()->getWMode()) != 0) {
			is_horizontal = false;
			return;
		}
		glyph.advance = -1000.0 * Apply(*to_text, dx, dy).first / unit;
		double up_x, up_y, down_x, down_y;
		state->textTransformDelta(0.0, GLYPH_ASCENT * state->getFontSize(), &up_x, &up_y);
		state->textTransformDelta(0.0, -GLYPH_DESCENT * state->getFontSize(), &down_x, &down_y);
		glyph.area = AreaOf(*state, {{x + up_x, y + up_y},
		                             {x + down_x, y + down_y},
		                             {x + dx + up_x, y + dy + up_y},
		                             {x + dx + down_x, y + dy + down_y}});
		drawing.strings.back().glyphs.push_back(glyph);
	}
	void endString(GfxState *) override {
		auto &string = drawing.strings.back();
		string.is_complete = is_horizontal && glyph_bytes == string.bytes.size();
	}

	void stroke(GfxState *state) override {
		AddPath(*state);
	}
	void fill(GfxState *state) override {
		AddPath(*state);
	}
	void eoFill(GfxState *state) override {
		AddPath(*state);
	}
	void drawImageMask(GfxState *state, Object *, Stream *, int width, int height, bool, bool, bool) override {
		AddImage(*state, width, height);
	}
	SoftMaskResult setSoftMaskFromImageMask(GfxState *state, Object *, Stream *, int width, int height, bool, bool,
	                                        SoftMaskMatrix) override {
		AddImage(*state, width, height);
		return SoftMaskResult();
	}
	void drawImage(GfxState *state, Object *, Stream *, int width, int height, GfxImageColorMap *, bool, const int *,
	               bool) override {
		AddImage(*state, width, height);
	}
	void drawMaskedImage(GfxState *state, Object *, Stream *, int width, int height, GfxImageColorMap *, bool, Stream *,
	                     int, int, bool, bool) override {
		AddImage(*state, width, height);
	}
	void drawSoftMaskedImage(GfxState *state, Object *, Stream *, int width, int height, GfxImageColorMap *, bool,
	                         Stream *, int, int, GfxImageColorMap *, bool) override {
		AddImage(*state, width, height);
	}

	PageDrawing drawing;

private:
	std::optional<Matrix6> to_page; // from the coordinates Poppler displays the page in
	size_t glyph_bytes = 0;
	bool is_horizontal = true;

	void Extend(Area &area, const GfxState &state, double x, double y) const {
		double display_x, display_y;
		state.transform(x, y, &display_x, &display_y);
		const auto point = to_page ? Apply(*to_page, display_x, display_y) : std::make_pair(display_x, display_y);
		GrowBox(area, Area {point.first, point.second, point.first, point.second});
	}
	static Area Nothing() {
		constexpr double beyond_any_page = std::numeric_limits<double>::max();
		return {beyond_any_page, beyond_any_page, -beyond_any_page, -beyond_any_page};
	}
	Area AreaOf(const GfxState &state, std::initializer_list<std::pair<double, double>> points) const {
		Area area = Nothing();
		for (const auto &point : points) {
			Extend(area, state, point.first, point.second);
		}
		return area;
	}
	// A picture fills the unit square of its own space, which the matrix lays on the page.
	void AddImage(const GfxState &state, int width, int height) {
		const auto &m = state.getCTM();
		const double wide = std::hypot(m[0], m[1]), high = std::hypot(m[2], m[3]);
		const double density = wide > 0 && high > 0 ? std::max(width / wide, height / high) : 0.0;
		drawing.shapes.push_back({AreaOf(state, {{0, 0}, {0, 1}, {1, 0}, {1, 1}}), false, 72.0 * density});
	}
	void AddPath(const GfxState &state) {
		const GfxPath *path = state.getPath();
		DrawnShape shape;
		shape.area = Nothing();
		shape.is_simple = path->getNumSubpaths() == 1 && path->getSubpath(0)->getNumPoints() <= 5;
		for (int i = 0; i < path->getNumSubpaths(); i++) {
			const GfxSubpath *part = path->getSubpath(i);
			for (int j = 0; j < part->getNumPoints(); j++) {
				Extend(shape.area, state, part->getX(j), part->getY(j));
				shape.is_simple = shape.is_simple && !part->getCurve(j);
			}
		}
		if (path->getNumSubpaths() > 0) {
			drawing.shapes.push_back(shape);
		}
	}
};

// The page as it is shown, with its annotations. The icons of notes and attached files are the viewer's, not the
// page's.
PageDrawing DrawAsShown(PDFDoc &doc, int page) {
	DrawingOutput output;
	doc.displayPageSlice(&output, page + 1, 72, 72, /*rotate=*/0, /*useMediaBox=*/false, /*crop=*/true,
	                     /*printing=*/false, -1, -1, -1, -1, nullptr, nullptr, [](Annot *annotation, void *) {
		                     const auto type = annotation->getType();
		                     return type != Annot::typeText && type != Annot::typeFileAttachment;
	                     });
	return std::move(output.drawing);
}

} // namespace

bool ShowsMoreThanText(PDFDoc &doc, int page) {
	// Lines and boxes frame text. This many of them draw something.
	constexpr size_t MAX_FRAMES = 100;
	const PageDrawing drawing = DrawAsShown(doc, page);
	const auto &shapes = drawing.shapes;
	const auto &strings = drawing.strings;
	return shapes.size() > MAX_FRAMES ||
	       std::any_of(shapes.begin(), shapes.end(), [](const DrawnShape &shape) { return !shape.is_simple; }) ||
	       std::any_of(strings.begin(), strings.end(), [](const DrawnString &string) {
		       return std::any_of(string.glyphs.begin(), string.glyphs.end(),
		                          [](const DrawnGlyph &glyph) { return !glyph.has_character; });
	       });
}

double ScanDotsPerInch(PDFDoc &doc, int page) {
	const PageDrawing drawing = DrawAsShown(doc, page);
	double dots_per_inch = 0.0;
	for (const auto &shape : drawing.shapes) {
		if (!shape.is_simple && shape.dots_per_inch <= 0) {
			return 0.0; // a drawing has no dots
		}
		dots_per_inch = std::max(dots_per_inch, shape.dots_per_inch);
	}
	return drawing.has_visible_text ? 0.0 : dots_per_inch;
}

std::vector<PageDrawing> ReadPageDrawings(const std::string &pdf_bytes, const std::string &password,
                                          const std::vector<int> &pages) {
	PDFDoc doc(DocumentStream<PDFDoc>(pdf_bytes), OptionalPassword(password), OptionalPassword(password));
	std::vector<PageDrawing> drawings;
	for (const int page : pages) {
		DrawingOutput output;
		if (doc.isOk()) {
			doc.displayPageSlice(
			    &output, page + 1, 72, 72, /*rotate=*/0, /*useMediaBox=*/true, /*crop=*/false, /*printing=*/false, -1,
			    -1, -1, -1, nullptr, nullptr, [](Annot *, void *) { return false; }, nullptr);
		}
		drawings.push_back(std::move(output.drawing));
	}
	return drawings;
}

} // namespace pdf_page
} // namespace duckdb
