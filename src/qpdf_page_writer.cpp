// A new PDF document, drawn page by page; see pdf_page_writer.hpp.
#include "pdf_page_writer.hpp"
#include "qpdf_internal.hpp"
#include "qpdf_text.hpp"

#include <qpdf/Pl_Buffer.hh>
#include <qpdf/Pl_Flate.hh>
#include <qpdf/QPDFPageDocumentHelper.hh>
#include <qpdf/QPDFWriter.hh>

namespace pdf_qpdf {

struct PageWriter::Document {
	QPDF doc;
	std::unique_ptr<DocumentFonts> fonts;
	QPDFObjectHandle font_resources; // of all pages
	QPDFObjectHandle resources;
	bool page_open = false;
	std::string content; // of the open page
};

PageWriter::PageWriter(double page_width, double page_height)
    : document(new Document), width(page_width), height(page_height) {
	std::lock_guard<std::recursive_mutex> qpdf_guard(QpdfMutex());
	auto &doc = document->doc;
	doc.emptyPDF();
	document->fonts = std::make_unique<DocumentFonts>(doc);
	document->font_resources = doc.makeIndirectObject(QPDFObjectHandle::newDictionary());
	document->resources = QPDFObjectHandle::newDictionary();
	document->resources.replaceKey("/Font", document->font_resources);
	document->resources = doc.makeIndirectObject(document->resources);
	SetInfo("/Producer", "DuckDB pdf extension");
}

PageWriter::~PageWriter() {
	std::lock_guard<std::recursive_mutex> qpdf_guard(QpdfMutex());
	document.reset();
}

void PageWriter::SetInfo(const std::string &key, const std::string &utf8) {
	std::lock_guard<std::recursive_mutex> qpdf_guard(QpdfMutex());
	auto trailer = document->doc.getTrailer();
	if (!trailer.getKey("/Info").isDictionary()) {
		trailer.replaceKey("/Info", document->doc.makeIndirectObject(QPDFObjectHandle::newDictionary()));
	}
	trailer.getKey("/Info").replaceKey(key, QPDFObjectHandle::newUnicodeString(utf8));
}

void PageWriter::StartPage() {
	FinishPage();
	document->page_open = true;
}

// Pages wait compressed, since a long table has many.
void PageWriter::FinishPage() {
	if (!document->page_open) {
		return;
	}
	std::lock_guard<std::recursive_mutex> qpdf_guard(QpdfMutex());
	auto &doc = document->doc;
	Pl_Buffer compressed("compressed page");
	Pl_Flate deflate("page", &compressed, Pl_Flate::a_deflate);
	deflate.writeString(document->content);
	deflate.finish();
	auto content = doc.newStream();
	content.replaceStreamData(compressed.getString(), QPDFObjectHandle::newName("/FlateDecode"),
	                          QPDFObjectHandle::newNull());
	auto page = QPDFObjectHandle::newDictionary();
	page.replaceKey("/Type", QPDFObjectHandle::newName("/Page"));
	page.replaceKey("/MediaBox", QPDFObjectHandle::newArray(QPDFObjectHandle::Rectangle(0, 0, width, height)));
	page.replaceKey("/Resources", document->resources);
	page.replaceKey("/Contents", content);
	doc.addPage(doc.makeIndirectObject(page), false);
	document->content.clear();
	document->page_open = false;
}

void PageWriter::Text(double x, double y, const std::string &utf8, double size, bool bold) {
	std::lock_guard<std::recursive_mutex> qpdf_guard(QpdfMutex());
	document->content += "BT " + document->fonts->Show(x, y, utf8, size, bold, document->font_resources) + "ET\n";
}

void PageWriter::FillRectangle(double x, double y, double w, double h, double gray) {
	document->content += "q " + Num(gray) + " g " + Num(x) + " " + Num(y) + " " + Num(w) + " " + Num(h) + " re f Q\n";
}

void PageWriter::Line(double x0, double y0, double x1, double y1) {
	document->content += Num(x0) + " " + Num(y0) + " m " + Num(x1) + " " + Num(y1) + " l\n";
}

void PageWriter::StrokeLines(double line_width, double gray) {
	document->content += Num(line_width) + " w " + Num(gray) + " G S\n";
}

void PageWriter::Save(const std::string &output) {
	FinishPage();
	std::lock_guard<std::recursive_mutex> qpdf_guard(QpdfMutex());
	document->fonts->Finish();
	QPDFWriter writer(document->doc, output.c_str());
	writer.setMinimumPDFVersion("1.5");
	writer.setObjectStreamMode(qpdf_o_generate);
	writer.setNewlineBeforeEndstream(true);
	// The same rows give the same file.
	writer.setDeterministicID(true);
	writer.write();
}

} // namespace pdf_qpdf
