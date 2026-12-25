// Watermarks and Bates numbers, drawn on top of every page.
#include "qpdf_internal.hpp"
#include "qpdf_ops.hpp"
#include "qpdf_text.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <stdexcept>

namespace pdf_qpdf {

namespace {

// The page as a viewer shows it: cropped, turned and in points, with the origin in its lower left corner.
struct PageView {
	double width;
	double height;
	std::string transform; // from there to the page's own coordinates
};

PageView ViewOf(QPDFPageObjectHelper &page) {
	auto box_of = [&](const char *key, QPDFObjectHandle::Rectangle fallback) {
		auto box = page.getAttribute(key, false);
		if (!box.isRectangle()) {
			return fallback;
		}
		auto rect = box.getArrayAsRectangle(); // sorts the corners
		return rect.urx > rect.llx && rect.ury > rect.lly ? rect : fallback;
	};
	const auto media = box_of("/MediaBox", {0, 0, 612, 792});
	const auto crop = box_of("/CropBox", media);
	QPDFObjectHandle::Rectangle visible {std::max(crop.llx, media.llx), std::max(crop.lly, media.lly),
	                                     std::min(crop.urx, media.urx), std::min(crop.ury, media.ury)};
	if (visible.urx <= visible.llx || visible.ury <= visible.lly) {
		visible = media;
	}
	auto unit_entry = page.getObjectHandle().getKey("/UserUnit");
	const double unit = unit_entry.isNumber() && unit_entry.getNumericValue() > 0 ? unit_entry.getNumericValue() : 1;
	const double scale = 1 / unit;
	auto rotate = page.getAttribute("/Rotate", false);
	const int turn = rotate.isInteger() ? static_cast<int>(((rotate.getIntValue() % 360) + 360) % 360) : 0;

	PageView view;
	view.width = (visible.urx - visible.llx) * unit;
	view.height = (visible.ury - visible.lly) * unit;
	double a = scale, b = 0, c = 0, d = scale, x = visible.llx, y = visible.lly;
	if (turn == 90) {
		a = 0, b = scale, c = -scale, d = 0, x = visible.urx;
	} else if (turn == 180) {
		a = -scale, d = -scale, x = visible.urx, y = visible.ury;
	} else if (turn == 270) {
		a = 0, b = -scale, c = scale, d = 0, y = visible.ury;
	}
	if (turn == 90 || turn == 270) {
		std::swap(view.width, view.height);
	}
	for (double value : {a, b, c, d, x, y}) {
		view.transform += Num(value) + " ";
	}
	view.transform += "cm\n";
	return view;
}

// Stamps are not part of what the document says, and screen readers skip them.
std::string AsArtifact(const char *subtype, const std::string &drawing) {
	return std::string("/Artifact <</Type /Pagination /Subtype /") + subtype + ">> BDC\nq\n" + drawing + "Q\nEMC\n";
}

std::string OneLine(std::string text) {
	std::replace(text.begin(), text.end(), '\n', ' ');
	return text;
}

double WidthOf(const std::string &text) {
	return pdf_text::TextFont::Regular().Of(text);
}

} // namespace

void Watermark(const std::string &input, const std::string &output, const std::string &text, double opacity,
               const std::string &password) {
	std::lock_guard<std::recursive_mutex> qpdf_guard(QpdfMutex());
	const auto label = OneLine(Printable(text, "watermark text"));
	QPDF doc;
	OpenQpdfFile(doc, input, password);
	DocumentFonts fonts(doc);
	auto transparent = QPDFObjectHandle::newDictionary();
	transparent.replaceKey("/Type", QPDFObjectHandle::newName("/ExtGState"));
	transparent.replaceKey("/ca", QPDFObjectHandle::newReal(opacity, 3));
	transparent.replaceKey("/CA", QPDFObjectHandle::newReal(opacity, 3));
	transparent = doc.makeIndirectObject(transparent);

	const double cos45 = 0.70710678;
	const double cap_height = 0.72;
	const double length = std::max(WidthOf(label), 0.1); // in ems
	size_t number = 0;
	for (auto &page : PagesOf(doc, input)) {
		number++;
		const auto view = ViewOf(page);
		// Rising at 45 degrees through the center. The text spans most of the page's diagonal, but short text does
		// not grow without limit, and long text stays on the page.
		const double diagonal = std::sqrt(view.width * view.width + view.height * view.height);
		const double shorter = std::min(view.width, view.height);
		const double size =
		    std::min({0.14 * diagonal, 0.8 * diagonal / length, 0.94 * shorter / cos45 / (length + cap_height)});
		if (size < 4 && shorter >= 200) {
			throw std::runtime_error("the watermark text is too long to be readable on page " + std::to_string(number));
		}
		const double along = length * size / 2;
		const double across = cap_height * size / 2;
		const double x = view.width / 2 + (across - along) * cos45;
		const double y = view.height / 2 - (across + along) * cos45;

		auto font_resources = OwnResources(page, "/Font");
		const auto state = AddResource(OwnResources(page, "/ExtGState"), "/Transparent", transparent);
		const auto turn = Num(cos45) + " " + Num(cos45) + " " + Num(-cos45) + " " + Num(cos45) + " ";
		DrawOnTop(doc, page,
		          AsArtifact("Watermark",
		                     view.transform + state + " gs 0.5 g\nBT\n" + turn + Num(x) + " " + Num(y) + " Tm " +
		                         fonts.Show(label, size, false, font_resources) + "ET\n" +
		                         // Text extractors cannot put a slanted line together again, so an invisible
		                         // horizontal copy keeps the text searchable, as in the text layer of a scan.
		                         "BT\n3 Tr " +
		                         fonts.Show(6, 6, label, std::min(8.0, std::max(1.0, (view.width - 12) / length)),
		                                    false, font_resources) +
		                         "ET\n"));
	}
	fonts.Finish();
	WriteDocument(doc, output);
}

void Bates(const std::string &input, const std::string &output, const std::string &prefix, long long start_number,
           const std::string &password) {
	std::lock_guard<std::recursive_mutex> qpdf_guard(QpdfMutex());
	const auto printed_prefix = OneLine(Printable(prefix, "Bates prefix"));
	QPDF doc;
	OpenQpdfFile(doc, input, password);
	DocumentFonts fonts(doc);
	auto pages = PagesOf(doc, input);
	if (start_number > std::numeric_limits<long long>::max() - static_cast<long long>(pages.size())) {
		throw std::runtime_error("start is too large to number every page");
	}
	long long number = start_number;
	for (auto &page : pages) {
		const auto view = ViewOf(page);
		auto digits = std::to_string(number < 0 ? 0 - static_cast<unsigned long long>(number)
		                                        : static_cast<unsigned long long>(number));
		digits.insert(0, digits.size() < 6 ? 6 - digits.size() : 0, '0');
		const auto label = printed_prefix + (number < 0 ? "-" : "") + digits;
		// In the lower right corner, half an inch from the edges; closer to them and smaller on a page without room.
		const double margin = std::min({36.0, view.width / 10, view.height / 10});
		const double length = WidthOf(label);
		const double size = std::min({10.0, (view.width - 2 * margin) / length, view.height - 2 * margin});
		DrawOnTop(doc, page,
		          AsArtifact("BatesN", view.transform + "0 g\nBT\n" +
		                                   fonts.Show(view.width - margin - length * size, margin, label, size, false,
		                                              OwnResources(page, "/Font")) +
		                                   "ET\n"));
		number++;
	}
	fonts.Finish();
	WriteDocument(doc, output);
}

} // namespace pdf_qpdf
