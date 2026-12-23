// pdf_text as plain text, XML and HTML.
#include "export_text.hpp"
#include "pdf_input.hpp"
#include "pdf_layout.hpp"

namespace duckdb {
namespace pdf {

string DocToText(poppler::document &doc, const string &layout_str) {
	std::lock_guard<std::recursive_mutex> poppler_guard(PopplerMutex());
	const bool auto_layout = LayoutIsAuto(layout_str);
	auto layout = LayoutFromString(layout_str, false);
	string out;
	int n = doc.pages();
	for (int p = 0; p < n; p++) {
		unique_ptr<poppler::page> page(doc.create_page(p));
		if (!page) {
			continue;
		}
		auto dimensions = PageDisplayDimensions(*page);
		string page_text =
		    TrimPdfPageText(LayoutAwarePageText(*page, auto_layout, layout, dimensions.first, dimensions.second));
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

// BLOB overloads: pure in-memory open (no disk). Same validation as LoadRenderDoc.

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

string DocToXml(poppler::document &doc) {
	std::lock_guard<std::recursive_mutex> poppler_guard(PopplerMutex());
	string out = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<pdf2xml>\n";
	int n = doc.pages();
	for (int p = 0; p < n; p++) {
		unique_ptr<poppler::page> page(doc.create_page(p));
		if (!page) {
			continue;
		}
		auto rect = page->page_rect();
		out += "  <page number=\"" + std::to_string(p + 1) + "\" width=\"" + FmtCoord(rect.width()) + "\" height=\"" +
		       FmtCoord(rect.height()) + "\">\n";
		for (auto &b : MergeSpacelessBoxes(page->text_list(poppler::page::text_list_include_font))) {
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

string DocToHtml(poppler::document &doc) {
	std::lock_guard<std::recursive_mutex> poppler_guard(PopplerMutex());
	string out = "<!DOCTYPE html>\n<html>\n<head>\n<meta charset=\"utf-8\"/>\n"
	             "<style>.page{position:relative;border:1px solid #ccc;margin:8px auto;}"
	             ".page span{position:absolute;white-space:pre;}</style>\n</head>\n<body>\n";
	int n = doc.pages();
	for (int p = 0; p < n; p++) {
		unique_ptr<poppler::page> page(doc.create_page(p));
		if (!page) {
			continue;
		}
		auto rect = page->page_rect();
		out += "<div class=\"page\" id=\"page" + std::to_string(p + 1) + "\" style=\"width:" + FmtCoord(rect.width()) +
		       "px;height:" + FmtCoord(rect.height()) + "px;\">\n";
		for (auto &b : MergeSpacelessBoxes(page->text_list(poppler::page::text_list_include_font))) {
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
