// pdf_text as plain text, XML and HTML.
#include "export_text.hpp"
#include "pdf_input.hpp"
#include "pdf_layout.hpp"

namespace duckdb {
namespace pdf {

// The end, exclusive and 0-based, of the pages that were asked for.
static int EndPage(const PdfDocument &doc, const PdfOptions &opt) {
	return opt.last_page < 0 ? doc->pages() : MinValue<int>(opt.last_page, doc->pages());
}

string DocToText(const PdfDocument &doc, const PdfOptions &opt) {
	std::lock_guard<std::recursive_mutex> poppler_guard(PopplerMutex());
	const bool auto_layout = LayoutIsAuto(opt.layout);
	auto layout = LayoutFromString(opt.layout, false, opt.function);
	string out;
	const int end = EndPage(doc, opt);
	for (int p = opt.first_page - 1; p < end; p++) {
		auto page = doc.Page(p);
		if (!page) {
			continue;
		}
		auto dimensions = PageDisplayDimensions(*page);
		string page_text =
		    TrimPdfPageText(LayoutAwarePageText(page, auto_layout, layout, dimensions.first, dimensions.second));
		if (page_text.empty()) {
			continue;
		}
		if (!out.empty()) {
			out.push_back('\n');
		}
		out += page_text;
	}
	return out;
}

// Escape the five predefined XML entities. Also used for HTML (a strict superset
// for text/attribute contexts of the characters we emit).
static void AppendXmlEscaped(string &out, const string &s) {
	for (char c : s) {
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
	std::lock_guard<std::recursive_mutex> poppler_guard(PopplerMutex());
	string out = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<pdf2xml>\n";
	const int end = EndPage(doc, opt);
	for (int p = opt.first_page - 1; p < end; p++) {
		auto page = doc.Page(p);
		if (!page) {
			continue;
		}
		auto size = PageDisplayDimensions(*page);
		out += "  <page number=\"" + std::to_string(p + 1) + "\" width=\"" + FmtCoord(size.first) + "\" height=\"" +
		       FmtCoord(size.second) + "\">\n";
		for (auto &b : MergeSpacelessBoxes(page.Words())) {
			out += "    <word xMin=\"" + FmtCoord(b.x0) + "\" yMin=\"" + FmtCoord(b.y0) + "\" xMax=\"" +
			       FmtCoord(b.x1) + "\" yMax=\"" + FmtCoord(b.y1) + "\">";
			AppendXmlEscaped(out, b.text);
			out += "</word>\n";
		}
		out += "  </page>\n";
	}
	out += "</pdf2xml>\n";
	return out;
}

string DocToHtml(const PdfDocument &doc, const PdfOptions &opt) {
	std::lock_guard<std::recursive_mutex> poppler_guard(PopplerMutex());
	string out = "<!DOCTYPE html>\n<html>\n<head>\n<meta charset=\"utf-8\"/>\n"
	             "<style>.page{position:relative;border:1px solid #ccc;margin:8px auto;}"
	             ".page span{position:absolute;white-space:pre;}</style>\n</head>\n<body>\n";
	const int end = EndPage(doc, opt);
	for (int p = opt.first_page - 1; p < end; p++) {
		auto page = doc.Page(p);
		if (!page) {
			continue;
		}
		auto size = PageDisplayDimensions(*page);
		out += "<div class=\"page\" id=\"page" + std::to_string(p + 1) + "\" style=\"width:" + FmtCoord(size.first) +
		       "px;height:" + FmtCoord(size.second) + "px;\">\n";
		for (auto &b : MergeSpacelessBoxes(page.Words())) {
			double fs = b.has_font ? b.font_size : (b.y1 - b.y0 > 0 ? b.y1 - b.y0 : 10.0);
			out += "<span style=\"left:" + FmtCoord(b.x0) + "px;top:" + FmtCoord(b.y0) +
			       "px;font-size:" + FmtCoord(fs) + "px;\">";
			AppendXmlEscaped(out, b.text);
			out += "</span>\n";
		}
		out += "</div>\n";
	}
	out += "</body>\n</html>\n";
	return out;
}

} // namespace pdf
} // namespace duckdb
