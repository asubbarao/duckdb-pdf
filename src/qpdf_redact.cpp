// Writes the output of pdf_redact with qpdf: pages as pictures, or without some glyphs
// (C++17 TU, no duckdb headers).
#include "content_redactor.hpp"
#include "qpdf_internal.hpp"
#include "qpdf_ops.hpp"

#include <qpdf/Buffer.hh>
#include <qpdf/Pl_Buffer.hh>
#include <qpdf/Pl_Flate.hh>
#include <qpdf/QPDF.hh>
#include <qpdf/QPDFPageDocumentHelper.hh>
#include <qpdf/QPDFPageObjectHelper.hh>
#include <qpdf/QPDFWriter.hh>

#include <algorithm>
#include <cmath>
#include <set>
#include <stdexcept>

namespace pdf_qpdf {

// Deflate raw bytes with zlib via qpdf's own pipeline (no external zlib include).
static std::string FlateDeflate(const std::string &raw) {
	Pl_Buffer collector("pdf_redact-flate");
	Pl_Flate deflate("pdf_redact-deflate", &collector, Pl_Flate::a_deflate);
	deflate.write(reinterpret_cast<const unsigned char *>(raw.data()), raw.size());
	deflate.finish();
	return collector.getString();
}

std::vector<RedactGeometry> ReadRedactGeometry(const std::string &input, const std::string &password) {
	std::lock_guard<std::recursive_mutex> guard(QpdfMutex());
	QPDF doc;
	doc.processFile(input.c_str(), password.empty() ? nullptr : password.c_str());
	QPDFPageDocumentHelper helper(doc);
	std::vector<RedactGeometry> result;
	for (auto &page : helper.getAllPages()) {
		auto crop = page.getCropBox();
		if (!crop.isArray() || crop.getArrayNItems() != 4)
			throw std::runtime_error("pdf_redact: invalid CropBox");
		RedactGeometry g;
		auto a = crop.getArrayItem(0), b = crop.getArrayItem(1), c = crop.getArrayItem(2), d = crop.getArrayItem(3);
		if (!a.isNumber() || !b.isNumber() || !c.isNumber() || !d.isNumber())
			throw std::runtime_error("pdf_redact: nonnumeric CropBox");
		g.x0 = std::min(a.getNumericValue(), c.getNumericValue());
		g.x1 = std::max(a.getNumericValue(), c.getNumericValue());
		g.y0 = std::min(b.getNumericValue(), d.getNumericValue());
		g.y1 = std::max(b.getNumericValue(), d.getNumericValue());
		if (!std::isfinite(g.x0) || !std::isfinite(g.y0) || !std::isfinite(g.x1) || !std::isfinite(g.y1) ||
		    !std::isfinite(g.x1 - g.x0) || !std::isfinite(g.y1 - g.y0) || g.x1 <= g.x0 || g.y1 <= g.y0)
			throw std::runtime_error("pdf_redact: invalid CropBox");
		auto rotate = page.getAttribute("/Rotate", false);
		if (!rotate.isNull() && !rotate.isInteger())
			throw std::runtime_error("pdf_redact: invalid page rotation");
		if (rotate.isInteger())
			g.rotation = static_cast<int>(rotate.getIntValue() % 360);
		if (g.rotation < 0)
			g.rotation += 360;
		if (g.rotation % 90 != 0)
			throw std::runtime_error("pdf_redact: unsupported page rotation");
		result.push_back(g);
	}
	return result;
}

// The original page can carry arbitrary private or metadata keys that retain the
// sensitive content.
static void KeepOnly(QPDFObjectHandle page, const std::set<std::string> &keys) {
	for (const auto &entry : page.getDictAsMap()) {
		if (keys.count(entry.first) == 0) {
			page.removeKey(entry.first);
		}
	}
}

std::vector<PageFailure> WriteRedactedPages(const std::string &input, const std::string &output,
                                            const std::vector<RebuiltPage> &pages, const std::string &password) {
	std::vector<PageFailure> failures;
	std::lock_guard<std::recursive_mutex> qpdf_guard(QpdfMutex());
	QPDF doc;
	doc.processFile(input.c_str(), password.empty() ? nullptr : password.c_str());
	QPDFPageDocumentHelper doc_pages(doc);
	auto page_helpers = doc_pages.getAllPages();
	if (page_helpers.size() != pages.size()) {
		throw std::runtime_error("pdf_redact: internal page-count mismatch (" + std::to_string(page_helpers.size()) +
		                         " document pages vs " + std::to_string(pages.size()) + " rebuilt pages)");
	}
	if (std::none_of(pages.begin(), pages.end(), [](const RebuiltPage &p) { return p.redacted; })) {
		QPDFWriter writer(doc, output.c_str());
		writer.write();
		return failures;
	}
	for (size_t i = 0; i < page_helpers.size(); ++i) {
		const RebuiltPage &rp = pages[i];
		if (!rp.redacted) {
			continue; // page without redactions is carried over verbatim
		}
		if (rp.method == RedactMethod::TEXT) {
			try {
				RedactPageContent(doc, page_helpers[i], rp.strings, rp.bars);
				KeepOnly(page_helpers[i].getObjectHandle(), {"/Type", "/Parent", "/MediaBox", "/Contents", "/Resources",
				                                             "/CropBox", "/Rotate", "/UserUnit", "/Group"});
			} catch (const std::exception &e) {
				failures.push_back({i, e.what()});
			}
			continue;
		}
		if (rp.width <= 0 || rp.height <= 0 ||
		    rp.rgb.size() != static_cast<size_t>(rp.width) * static_cast<size_t>(rp.height) * 3) {
			throw std::runtime_error("pdf_redact: malformed raster for page " + std::to_string(i + 1));
		}

		// Image XObject: DeviceRGB, 8 bpc, FlateDecode-compressed raster bytes.
		std::string compressed = FlateDeflate(rp.rgb);
		QPDFObjectHandle image = QPDFObjectHandle::newStream(&doc);
		image.replaceStreamData(compressed, QPDFObjectHandle::newName("/FlateDecode"), QPDFObjectHandle::newNull());
		QPDFObjectHandle idict = image.getDict();
		idict.replaceKey("/Type", QPDFObjectHandle::newName("/XObject"));
		idict.replaceKey("/Subtype", QPDFObjectHandle::newName("/Image"));
		idict.replaceKey("/Width", QPDFObjectHandle::newInteger(rp.width));
		idict.replaceKey("/Height", QPDFObjectHandle::newInteger(rp.height));
		idict.replaceKey("/ColorSpace", QPDFObjectHandle::newName("/DeviceRGB"));
		idict.replaceKey("/BitsPerComponent", QPDFObjectHandle::newInteger(8));
		QPDFObjectHandle image_ind = doc.makeIndirectObject(image);

		// Resources: expose the image as /Im0.
		QPDFObjectHandle xobjects = QPDFObjectHandle::newDictionary();
		xobjects.replaceKey("/Im0", image_ind);
		QPDFObjectHandle resources = QPDFObjectHandle::newDictionary();
		resources.replaceKey("/XObject", xobjects);

		// Content: scale the unit image square to the whole page and paint it.
		std::string content = "q " + Num(rp.media_w) + " 0 0 " + Num(rp.media_h) + " 0 0 cm /Im0 Do Q\n";
		QPDFObjectHandle contents = QPDFObjectHandle::newStream(&doc, content);
		QPDFObjectHandle contents_ind = doc.makeIndirectObject(contents);

		// Rewrite the page in place: image-only content, fresh MediaBox at the
		// raster's display size, no rotation (the raster is already upright), and
		// no annotations (an annotation could re-introduce extractable text).
		QPDFObjectHandle page = page_helpers[i].getObjectHandle();
		QPDFObjectHandle media_box = QPDFObjectHandle::newArray();
		media_box.appendItem(QPDFObjectHandle::newInteger(0));
		media_box.appendItem(QPDFObjectHandle::newInteger(0));
		media_box.appendItem(QPDFObjectHandle::newReal(Num(rp.media_w)));
		media_box.appendItem(QPDFObjectHandle::newReal(Num(rp.media_h)));
		page.replaceKey("/Contents", contents_ind);
		page.replaceKey("/Resources", resources);
		page.replaceKey("/MediaBox", media_box);
		KeepOnly(page, {"/Type", "/Parent", "/MediaBox", "/Contents", "/Resources"});
	}
	if (!failures.empty()) {
		return failures;
	}
	// Copy pages into a new document catalog. Retaining the original catalog can
	// keep form field values, attachments, metadata and old redacted objects alive.
	// Annotations on all pages are removed because widget parent trees can retain
	// values from redacted pages even when the affected widget is gone.
	QPDF clean;
	clean.emptyPDF();
	QPDFPageDocumentHelper clean_pages(clean);
	for (auto &page_helper : page_helpers) {
		auto page = page_helper.getObjectHandle();
		page.removeKey("/Annots");
		page.removeKey("/AA");
		page.removeKey("/Metadata");
		page.removeKey("/PieceInfo");
		page.removeKey("/StructParents");
		page.removeKey("/Thumb");
		page.removeKey("/B");
		clean_pages.addPage(page, false);
	}
	QPDFWriter writer(clean, output.c_str());
	writer.write();
	return failures;
}

} // namespace pdf_qpdf
