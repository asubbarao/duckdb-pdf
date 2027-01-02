// pdf_text as plain text, XML and HTML.
#include "export_text.hpp"
#include "pdf_input.hpp"
#include "pdf_layout.hpp"

namespace duckdb {
namespace pdf {

// Calls `write(page, number, size)` for each of the pages that were asked for and can be read.
template <class WRITE>
static void ForEachPage(const PdfDocument &doc, const PdfOptions &opt, WRITE write) {
	const int end = opt.last_page < 0 ? doc->pages() : MinValue<int>(opt.last_page, doc->pages());
	for (int p = opt.first_page - 1; p < end; p++) {
		if (auto page = doc.Page(p)) {
			write(page, p + 1, PageDisplayDimensions(*page));
		}
	}
}

string DocToText(const PdfDocument &doc, const PdfOptions &opt) {
	PopplerDocGuard poppler_guard;
	const bool auto_layout = LayoutIsAuto(opt.layout);
	auto layout = LayoutFromString(opt.layout, false, opt.function);
	string out;
	ForEachPage(doc, opt, [&](const PdfPage &page, int, const std::pair<double, double> &size) {
		const string text = TrimPdfPageText(LayoutAwarePageText(page, auto_layout, layout, size.first, size.second));
		out += (out.empty() || text.empty() ? "" : "\n") + text;
	});
	return out;
}

// Text for XML and HTML. Neither has a way to write a control character, which a font can
// name as the meaning of a glyph, so those are left out.
static void AppendXmlEscaped(string &out, const string &s) {
	for (char c : s) {
		if (static_cast<unsigned char>(c) < 0x20 && c != '\t' && c != '\n' && c != '\r') {
			continue;
		}
		switch (c) {
		case '&':
			out += "&amp;";
			break;
		case '<':
			out += "&lt;";
			break;
		case '>':
			out += "&gt;";
			break;
		case '"':
			out += "&quot;";
			break;
		case '\'':
			out += "&apos;";
			break;
		default:
			out.push_back(c);
			break;
		}
	}
}

string FmtCoord(double v) {
	char buf[32];
	snprintf(buf, sizeof(buf), "%.2f", v);
	return string(buf);
}

string DocToXml(const PdfDocument &doc, const PdfOptions &opt) {
	PopplerDocGuard poppler_guard;
	string out = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<pdf2xml>\n";
	ForEachPage(doc, opt, [&](const PdfPage &page, int number, const std::pair<double, double> &size) {
		out += "  <page number=\"" + std::to_string(number) + "\" width=\"" + FmtCoord(size.first) + "\" height=\"" +
		       FmtCoord(size.second) + "\">\n";
		for (auto &b : MergeSpacelessBoxes(page.Words())) {
			out += "    <word xMin=\"" + FmtCoord(b.x0) + "\" yMin=\"" + FmtCoord(b.y0) + "\" xMax=\"" +
			       FmtCoord(b.x1) + "\" yMax=\"" + FmtCoord(b.y1) + "\">";
			AppendXmlEscaped(out, b.text);
			out += "</word>\n";
		}
		out += "  </page>\n";
	});
	out += "</pdf2xml>\n";
	return out;
}

string DocToHtml(const PdfDocument &doc, const PdfOptions &opt) {
	PopplerDocGuard poppler_guard;
	string out = "<!DOCTYPE html>\n<html>\n<head>\n<meta charset=\"utf-8\"/>\n"
	             "<style>.page{position:relative;border:1px solid #ccc;margin:8px auto;}"
	             ".page span{position:absolute;white-space:pre;}</style>\n</head>\n<body>\n";
	ForEachPage(doc, opt, [&](const PdfPage &page, int number, const std::pair<double, double> &size) {
		out += "<div class=\"page\" id=\"page" + std::to_string(number) + "\" style=\"width:" + FmtCoord(size.first) +
		       "px;height:" + FmtCoord(size.second) + "px;\">\n";
		for (auto &b : MergeSpacelessBoxes(page.Words())) {
			double fs = b.has_font ? b.font_size : (b.y1 - b.y0 > 0 ? b.y1 - b.y0 : 10.0);
			out += "<span style=\"left:" + FmtCoord(b.x0) + "px;top:" + FmtCoord(b.y0) +
			       "px;font-size:" + FmtCoord(fs) + "px;\">";
			AppendXmlEscaped(out, b.text);
			out += "</span>\n";
		}
		out += "</div>\n";
	});
	out += "</body>\n</html>\n";
	return out;
}

} // namespace pdf
} // namespace duckdb
