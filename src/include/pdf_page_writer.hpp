// A new PDF document, drawn page by page: Helvetica, gray rectangles and lines. On qpdf; see qpdf_ops.hpp for why its
// types stay out of this header.
#pragma once

#include <memory>
#include <string>

namespace pdf_qpdf {

// All methods throw std::runtime_error. Coordinates are in points, from the lower left corner of the page.
class PageWriter {
public:
	PageWriter(double page_width, double page_height);
	~PageWriter();
	PageWriter(const PageWriter &) = delete;
	PageWriter &operator=(const PageWriter &) = delete;

	// An entry of the document information, such as "/Title".
	void SetInfo(const std::string &key, const std::string &utf8);
	void StartPage();
	// Text as PrintableText() of text_font.hpp returns it.
	void Text(double x, double y, const std::string &utf8, double size, bool bold = false);
	void FillRectangle(double x, double y, double width, double height, double gray);
	// Add lines to the page's path, then draw them all.
	void Line(double x0, double y0, double x1, double y1);
	void StrokeLines(double line_width, double gray);
	void Save(const std::string &output);

private:
	void FinishPage();

	struct Document;
	std::unique_ptr<Document> document;
	double width;
	double height;
};

} // namespace pdf_qpdf
