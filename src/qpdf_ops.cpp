//===--------------------------------------------------------------------===//
// qpdf_ops.cpp — document operations on qpdf.
//
// See qpdf_ops.hpp for why: qpdf headers require C++17, libduckdb_static may
// be built at C++11, and mixing standards across a duckdb header is an ODR
// violation. This file therefore includes qpdf and the standard library ONLY —
// absolutely no duckdb headers, no poppler. CMakeLists.txt pins -std=c++17
// (/std:c++17 on MSVC) on it and on qpdf_forms.cpp.
//
// Locking: qpdf documents its C++ API as safe for concurrent use on distinct
// QPDF objects, but we stay conservative and consistent with this codebase —
// every whole operation runs under one dedicated global lock. This is
// deliberately NOT PopplerMutex: qpdf and poppler share no state, so the two
// libraries may run concurrently with each other, just not with themselves.
//===--------------------------------------------------------------------===//
#include "qpdf_ops.hpp"
#include "qpdf_internal.hpp"
#include "qpdf_text.hpp"

#include <qpdf/Buffer.hh>
#include <qpdf/Constants.h>
#include <qpdf/Pl_Buffer.hh>
#include <qpdf/Pl_Flate.hh>
#include <qpdf/Pl_String.hh>
#include <qpdf/QPDF.hh>
#include <qpdf/QPDFAcroFormDocumentHelper.hh>
#include <qpdf/QPDFAnnotationObjectHelper.hh>
#include <qpdf/QPDFFormFieldObjectHelper.hh>
#include <qpdf/QPDFLogger.hh>
#include <qpdf/QPDFObjGen.hh>
#include <qpdf/QPDFObjectHandle.hh>
#include <qpdf/QPDFPageDocumentHelper.hh>
#include <qpdf/QPDFPageObjectHelper.hh>
#include <qpdf/QPDFOutlineDocumentHelper.hh>
#include <qpdf/QPDFWriter.hh>
#include <qpdf/QPDFXRefEntry.hh>
#include <qpdf/QUtil.hh>

// zlib — DEFLATE + CRC32 for the minimal PNG encoder used by ReadImages to wrap
// fully-decoded raster samples. libqpdf already links zlib, and <zlib.h> is on
// the vcpkg/homebrew include path; this is a plain C API touching neither duckdb
// nor poppler, so it is safe in this TU.
#include <zlib.h>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <fcntl.h>
#include <io.h>
#include <sys/stat.h>
#else
#include <unistd.h>
#endif

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace pdf_qpdf {

std::recursive_mutex &QpdfMutex() {
	static std::recursive_mutex m;
	return m;
}

static DocumentError OpenError(const QPDFExc &e, const std::string &path) {
	const bool is_locked = e.getErrorCode() == qpdf_e_password;
	return DocumentError(is_locked ? DocumentError::Reason::WRONG_PASSWORD : DocumentError::Reason::UNREADABLE, path);
}

void DiscardQpdfMessages() {
	auto logger = QPDFLogger::defaultLogger();
	logger->setInfo(logger->discard());
	logger->setWarn(logger->discard());
	logger->setError(logger->discard());
}

// Every read-only entry point opens from a byte buffer rather than a path, so
// the caller reads the file through DuckDB's filesystem and an https:// or
// s3:// document is as readable as a local one. Writers still take paths: qpdf streams the source lazily into
// the output file it owns.
void OpenQpdfBytes(QPDF &doc, const std::string &pdf_bytes, const std::string &password) {
	try {
		doc.processMemoryFile("document", pdf_bytes.data(), pdf_bytes.size(),
		                      password.empty() ? nullptr : password.c_str());
	} catch (const QPDFExc &e) {
		throw OpenError(e, "");
	}
}

void OpenQpdfFile(QPDF &doc, const std::string &path, const std::string &password) {
	try {
		doc.processFile(path.c_str(), password.empty() ? nullptr : password.c_str());
	} catch (const QPDFExc &e) {
		throw OpenError(e, path);
	}
}

std::vector<QPDFPageObjectHelper> PagesOf(QPDF &doc, const std::string &path) {
	auto pages = QPDFPageDocumentHelper(doc).getAllPages();
	if (pages.empty()) {
		throw DocumentError(DocumentError::Reason::NO_PAGES, path);
	}
	return pages;
}

void WriteDocument(QPDF &doc, const std::string &output) {
	QPDFWriter writer(doc, output.c_str());
	writer.setNewlineBeforeEndstream(true);
	writer.write();
}

void Rotate(const std::string &input, const std::string &output, int degrees, bool all_pages,
            const std::string &pages_spec, const std::string &password) {
	std::lock_guard<std::recursive_mutex> qpdf_guard(QpdfMutex());
	QPDF doc;
	OpenQpdfFile(doc, input, password);
	auto pages = PagesOf(doc, input);
	auto page_count = static_cast<int>(pages.size());
	std::vector<int> selected;
	if (all_pages) {
		for (int page_no = 1; page_no <= page_count; page_no++) {
			selected.push_back(page_no);
		}
	} else {
		// qpdf's own CLI range grammar; throws with a descriptive message
		// on malformed / out-of-range specs.
		selected = QUtil::parse_numrange(pages_spec.c_str(), page_count);
	}
	for (int page_no : selected) {
		pages[page_no - 1].rotatePage(degrees, true /* relative to existing rotation */);
	}
	WriteDocument(doc, output);
}

// Streams that Flate packs better with a predictor, which qpdf would undo and not apply again.
static void KeepPredictedStreams(QPDF &doc) {
	for (auto &object : doc.getAllObjects()) {
		if (!object.isStream()) {
			continue;
		}
		auto parameters = object.getDict().getKey("/DecodeParms");
		if (parameters.isArray() && parameters.getArrayNItems() > 0) {
			parameters = parameters.getArrayItem(parameters.getArrayNItems() - 1);
		}
		auto predictor = parameters.getKeyIfDict("/Predictor");
		if (predictor.isInteger() && predictor.getIntValue() > 1) {
			object.setFilterOnWrite(false);
		}
	}
}

static std::ifstream::pos_type FileSize(const std::string &path) {
	return std::ifstream(path, std::ios::binary | std::ios::ate).tellg();
}

void Compress(const std::string &input, const std::string &output, const std::string &password) {
	std::lock_guard<std::recursive_mutex> qpdf_guard(QpdfMutex());
	QPDF doc;
	OpenQpdfFile(doc, input, password);
	PagesOf(doc, input);
	KeepPredictedStreams(doc);
	// The level is global in qpdf; the lock above keeps it to this function.
	struct BestCompression {
		BestCompression() {
			Pl_Flate::setCompressionLevel(9);
		}
		~BestCompression() {
			Pl_Flate::setCompressionLevel(-1);
		}
	} best_compression;
	auto write = [&](bool linearize) {
		QPDFWriter writer(doc, output.c_str());
		writer.setNewlineBeforeEndstream(true);
		writer.setObjectStreamMode(qpdf_o_generate);
		writer.setCompressStreams(true);
		writer.setRecompressFlate(true);
		writer.setLinearization(linearize);
		writer.write();
	};
	// Fast web view repeats the table of objects, which a small file of many objects does not make up for. qpdf also
	// cannot order the objects of some damaged files for it.
	bool written = false;
	try {
		write(true);
		written = FileSize(output) < FileSize(input);
	} catch (const QPDFExc &) {
	}
	if (!written) {
		write(false);
	}
}

void AddTextLayers(const std::string &input, const std::string &output, const std::vector<TextLayer> &layers,
                   const std::string &password) {
	std::lock_guard<std::recursive_mutex> qpdf_guard(QpdfMutex());
	QPDF doc;
	OpenQpdfFile(doc, input, password);
	auto pages = PagesOf(doc, input);
	if (pages.size() != layers.size()) {
		throw std::runtime_error("internal page-count mismatch (" + std::to_string(pages.size()) +
		                         " document pages vs " + std::to_string(layers.size()) + " OCR layers)");
	}
	std::vector<std::unique_ptr<QPDF>> layer_docs;
	layer_docs.reserve(layers.size());
	for (size_t i = 0; i < pages.size(); i++) {
		if (layers[i].path.empty()) {
			continue;
		}
		auto layer_doc = std::make_unique<QPDF>();
		layer_doc->processFile(layers[i].path.c_str());
		QPDFPageDocumentHelper layer_pages(*layer_doc);
		auto rendered_pages = layer_pages.getAllPages();
		if (rendered_pages.size() != 1) {
			throw std::runtime_error("Tesseract returned a text layer with an unexpected page count");
		}
		QPDFPageObjectHelper layer_page = rendered_pages[0];
		// As a page's /Rotate this undoes the turn, and the form takes it over as its matrix.
		const int turn_back = (360 - layers[i].rotation) % 360;
		if (turn_back != 0) {
			layer_page.rotatePage(turn_back, false);
		}
		auto form = layer_page.getFormXObjectForPage(turn_back != 0);
		if (!form.isIndirect())
			form = layer_doc->makeIndirectObject(form);
		// Keep the OCR resources isolated in a form XObject: merging font names
		// into the original page can silently replace the page's own fonts.
		auto existing = pages[i].getAttribute("/Resources", false);
		auto resources = QPDFObjectHandle::newDictionary();
		if (existing.isDictionary())
			for (const auto &entry : existing.getDictAsMap())
				resources.replaceKey(entry.first, entry.second);
		auto old_xobjects = resources.getKey("/XObject");
		auto xobjects = QPDFObjectHandle::newDictionary();
		if (old_xobjects.isDictionary())
			for (const auto &entry : old_xobjects.getDictAsMap())
				xobjects.replaceKey(entry.first, entry.second);
		resources.replaceKey("/XObject", xobjects);
		int suffix = 0;
		auto name = resources.getUniqueResourceName("/PdfOCR", suffix);
		xobjects.replaceKey(name, doc.copyForeignObject(form));
		pages[i].getObjectHandle().replaceKey("/Resources", resources);
		auto crop = pages[i].getCropBox().getArrayAsRectangle();
		std::string placement = pages[i].placeFormXObject(form, name, crop, true, true, true);
		DrawOnTop(doc, pages[i], placement);
		layer_docs.push_back(std::move(layer_doc));
	}
	WriteDocument(doc, output);
}

void Encrypt(const std::string &input, const std::string &output, const std::string &user_password,
             const std::string &owner_password) {
	std::lock_guard<std::recursive_mutex> qpdf_guard(QpdfMutex());
	QPDF doc;
	try {
		OpenQpdfFile(doc, input, "");
	} catch (const DocumentError &e) {
		if (e.reason == DocumentError::Reason::WRONG_PASSWORD) {
			throw std::runtime_error("'" + input + "' is encrypted already; decrypt it first");
		}
		throw;
	}
	PagesOf(doc, input);
	QPDFWriter writer(doc, output.c_str());
	writer.setNewlineBeforeEndstream(true);
	writer.setR6EncryptionParameters(user_password.c_str(), owner_password.c_str(), true /* accessibility */,
	                                 true /* extract */, true /* assemble */, true /* annotate_and_form */,
	                                 true /* form_filling */, true /* modify_other */, qpdf_r3p_full,
	                                 true /* encrypt metadata */);
	writer.write();
}

void Decrypt(const std::string &input, const std::string &output, const std::string &password) {
	std::lock_guard<std::recursive_mutex> qpdf_guard(QpdfMutex());
	QPDF doc;
	OpenQpdfFile(doc, input, password);
	QPDFWriter writer(doc, output.c_str());
	writer.setNewlineBeforeEndstream(true);
	writer.setPreserveEncryption(false);
	writer.write();
}

std::vector<Annotation> ReadAnnotations(const std::string &pdf_bytes, const std::string &password) {
	std::lock_guard<std::recursive_mutex> qpdf_guard(QpdfMutex());
	std::vector<Annotation> annotations;
	QPDF doc;
	OpenQpdfBytes(doc, pdf_bytes, password);
	QPDFPageDocumentHelper doc_pages(doc);
	auto pages = doc_pages.getAllPages();
	for (size_t page_idx = 0; page_idx < pages.size(); page_idx++) {
		for (auto &annot : pages[page_idx].getAnnotations()) {
			Annotation out;
			out.page = static_cast<int>(page_idx + 1);
			out.subtype = annot.getSubtype();
			auto dict = annot.getObjectHandle();
			auto contents = dict.getKey("/Contents");
			if (contents.isString()) {
				out.has_contents = true;
				out.contents = contents.getUTF8Value();
			}
			auto action = dict.getKey("/A");
			if (action.isDictionary() && action.getKey("/S").isNameAndEquals("/URI") &&
			    action.getKey("/URI").isString()) {
				out.has_uri = true;
				out.uri = action.getKey("/URI").getUTF8Value();
			}
			auto rect = annot.getRect();
			out.rect_x0 = rect.llx;
			out.rect_y0 = rect.lly;
			out.rect_x1 = rect.urx;
			out.rect_y1 = rect.ury;
			annotations.push_back(std::move(out));
		}
	}
	return annotations;
}

namespace {

static void CollectOutlinePages(QPDFOutlineObjectHelper &item, const std::map<QPDFObjGen, int> &page_numbers,
                                std::vector<int> &pages) {
	auto dest_page = item.getDestPage();
	int page_number = 0;
	if (!dest_page.isNull()) {
		auto page_it = page_numbers.find(dest_page.getObjGen());
		if (page_it != page_numbers.end()) {
			page_number = page_it->second;
		}
	}
	pages.push_back(page_number);
	for (auto &child : item.getKids()) {
		CollectOutlinePages(child, page_numbers, pages);
	}
}

} // namespace

std::vector<int> ReadOutlinePages(const std::string &pdf_bytes, const std::string &password) {
	std::lock_guard<std::recursive_mutex> qpdf_guard(QpdfMutex());
	QPDF doc;
	OpenQpdfBytes(doc, pdf_bytes, password);
	QPDFPageDocumentHelper doc_pages(doc);
	std::map<QPDFObjGen, int> page_numbers;
	auto pages = doc_pages.getAllPages();
	for (size_t page_idx = 0; page_idx < pages.size(); page_idx++) {
		page_numbers[pages[page_idx].getObjectHandle().getObjGen()] = static_cast<int>(page_idx + 1);
	}

	std::vector<int> outline_pages;
	QPDFOutlineDocumentHelper outlines(doc);
	for (auto &item : outlines.getTopLevelOutlines()) {
		CollectOutlinePages(item, page_numbers, outline_pages);
	}
	return outline_pages;
}

namespace {

constexpr int STRUCTURE_DEPTH_CAP = 256;

bool IsStandardStructureRole(const std::string &role) {
	static const std::set<std::string> standard_roles = {
	    "Document",  "Part",    "Art",       "Sect",     "Div",   "BlockQuote", "Caption", "TOC", "TOCI",    "Index",
	    "NonStruct", "Private", "P",         "H",        "H1",    "H2",         "H3",      "H4",  "H5",      "H6",
	    "L",         "LI",      "Lbl",       "LBody",    "Table", "TR",         "TH",      "TD",  "THead",   "TBody",
	    "TFoot",     "Span",    "Link",      "Annot",    "Ruby",  "RB",         "RT",      "RP",  "Warichu", "WT",
	    "WP",        "Figure",  "Formula",   "Form",     "Aside", "Title",      "FENote",  "Sub", "Em",      "Strong",
	    "Quote",     "Note",    "Reference", "BibEntry", "Code",  "Label"};
	return standard_roles.find(role) != standard_roles.end();
}

std::string StructureRole(QPDFObjectHandle role_map, const std::string &tag) {
	std::string role = tag;
	std::set<std::string> seen;
	while (!IsStandardStructureRole(role) && seen.insert(role).second) {
		QPDFObjectHandle mapped;
		try {
			mapped = role_map.getKey("/" + role);
		} catch (const std::exception &) {
			break;
		}
		if (!mapped.isName()) {
			break;
		}
		std::string next = mapped.getName();
		if (!next.empty() && next[0] == '/') {
			next.erase(0, 1);
		}
		if (next == role) {
			break;
		}
		role = next;
	}
	return role;
}

int StructurePage(QPDF &doc, const std::map<QPDFObjGen, int> &page_numbers, QPDFObjectHandle page) {
	if (page.isNull()) {
		return 0;
	}
	auto page_it = page_numbers.find(page.getObjGen());
	if (page_it != page_numbers.end()) {
		return page_it->second;
	}
	try {
		return doc.findPage(page) + 1;
	} catch (const std::exception &) {
		return 0;
	}
}

struct StructureChild {
	QPDFObjectHandle object;
	int inherited_page = 0;
};

// Flatten nested /K arrays while keeping structure children separate from
// direct marked-content entries. The cap bounds malformed array cycles too.
void CollectStructureChildren(const QPDFObjectHandle &key, int inherited_page, std::vector<StructureChild> &children,
                              std::vector<int> &mcids) {
	struct Pending {
		QPDFObjectHandle object;
		int page;
		int depth;
	};
	std::vector<Pending> pending;
	pending.push_back({key, inherited_page, 0});
	QPDFObjGen::set seen_arrays;
	int steps = 0;
	while (!pending.empty() && steps++ < STRUCTURE_DEPTH_CAP * 4096) {
		auto item = std::move(pending.back());
		pending.pop_back();
		if (item.depth > STRUCTURE_DEPTH_CAP || item.object.isNull()) {
			continue;
		}
		if (item.object.isArray()) {
			if (!seen_arrays.add(item.object.getObjGen())) {
				continue;
			}
			int n = item.object.getArrayNItems();
			for (int i = n - 1; i >= 0; i--) {
				pending.push_back({item.object.getArrayItem(i), item.page, item.depth + 1});
			}
			continue;
		}
		if (item.object.isInteger()) {
			mcids.push_back(item.object.getIntValueAsInt());
			continue;
		}
		if (!item.object.isDictionary()) {
			continue;
		}
		auto type = item.object.getKey("/Type");
		if (item.object.getKey("/S").isName()) {
			children.push_back({item.object, item.page});
		} else if (!(type.isName() && type.isNameAndEquals("/OBJR"))) {
			auto mcid = item.object.getKey("/MCID");
			if (mcid.isInteger()) {
				mcids.push_back(mcid.getIntValueAsInt());
			}
		}
	}
}

} // namespace

std::vector<StructureElement> ReadStructure(const std::string &pdf_bytes, const std::string &password) {
	std::lock_guard<std::recursive_mutex> qpdf_guard(QpdfMutex());
	QPDF doc;
	OpenQpdfBytes(doc, pdf_bytes, password);
	std::vector<StructureElement> rows;
	QPDFObjectHandle structure_root = doc.getRoot().getKey("/StructTreeRoot");
	if (!structure_root.isDictionary()) {
		return rows;
	}
	QPDFObjectHandle role_map = structure_root.getKey("/RoleMap");
	QPDFPageDocumentHelper doc_pages(doc);
	std::map<QPDFObjGen, int> page_numbers;
	auto pages = doc_pages.getAllPages();
	for (size_t page_idx = 0; page_idx < pages.size(); page_idx++) {
		page_numbers[pages[page_idx].getObjectHandle().getObjGen()] = static_cast<int>(page_idx + 1);
	}

	std::vector<StructureChild> root_children;
	std::vector<int> ignored_mcids;
	CollectStructureChildren(structure_root.getKey("/K"), 0, root_children, ignored_mcids);
	struct Pending {
		QPDFObjectHandle object;
		int depth;
		int parent_ord;
		int inherited_page;
	};
	std::vector<Pending> pending;
	for (auto it = root_children.rbegin(); it != root_children.rend(); ++it) {
		pending.push_back({it->object, 0, 0, it->inherited_page});
	}
	QPDFObjGen::set visited;
	int steps = 0;
	while (!pending.empty() && steps++ < STRUCTURE_DEPTH_CAP * 4096) {
		auto item = std::move(pending.back());
		pending.pop_back();
		if (item.depth > STRUCTURE_DEPTH_CAP || !item.object.isDictionary()) {
			continue;
		}
		if (!visited.add(item.object.getObjGen())) {
			continue;
		}
		auto s = item.object.getKey("/S");
		if (!s.isName()) {
			continue;
		}
		StructureElement row;
		row.depth = item.depth;
		row.parent_ord = item.parent_ord;
		std::string raw_tag = s.getName();
		row.tag = !raw_tag.empty() && raw_tag[0] == '/' ? raw_tag.substr(1) : raw_tag;
		row.role = StructureRole(role_map, row.tag);
		row.page = item.inherited_page;
		auto page = item.object.getKey("/Pg");
		if (!page.isNull()) {
			int page_number = StructurePage(doc, page_numbers, page);
			if (page_number > 0) {
				row.page = page_number;
			}
		}
		for (auto field : {std::make_pair("/Alt", &row.has_alt), std::make_pair("/ActualText", &row.has_actual_text),
		                   std::make_pair("/Lang", &row.has_lang)}) {
			auto value = item.object.getKey(field.first);
			if (!value.isString()) {
				continue;
			}
			std::string text = value.getUTF8Value();
			if (field.second == &row.has_alt) {
				row.alt = std::move(text);
			} else if (field.second == &row.has_actual_text) {
				row.actual_text = std::move(text);
			} else {
				row.lang = std::move(text);
			}
			*field.second = true;
		}
		std::vector<StructureChild> children;
		CollectStructureChildren(item.object.getKey("/K"), row.page, children, row.mcids);
		int ord = static_cast<int>(rows.size()) + 1;
		row.ord = ord;
		rows.push_back(std::move(row));
		if (item.depth >= STRUCTURE_DEPTH_CAP) {
			continue;
		}
		for (auto it = children.rbegin(); it != children.rend(); ++it) {
			pending.push_back({it->object, item.depth + 1, ord, it->inherited_page});
		}
	}
	return rows;
}

//===--------------------------------------------------------------------===//
// pdf_objects(kind := 'images') — extract embedded raster image XObjects (the stored JPEG/bitmap,
// not a page render). Walk each page's image resources via
// QPDFPageObjectHelper::getImages(); per image, inspect the filter chain and
// either pass the encoded bytes through (DCT->jpeg, JPX->jp2, CCITT->ccitt) or
// fully decode and re-wrap the raw samples as PNG (Flate/RunLength/LZW/none),
// falling back to 'raw' for colorspaces/bit depths we cannot losslessly wrap.
//===--------------------------------------------------------------------===//
namespace {

// A stream filter name with the leading slash stripped ('FlateDecode'). PDF
// permits inline-image abbreviations; XObjects use full names, but we normalize
// the handful of abbreviations defensively.
std::string NormalizeFilterName(const std::string &raw) {
	std::string n = (!raw.empty() && raw[0] == '/') ? raw.substr(1) : raw;
	if (n == "DCT") {
		return "DCTDecode";
	}
	if (n == "CCF") {
		return "CCITTFaxDecode";
	}
	if (n == "Fl") {
		return "FlateDecode";
	}
	if (n == "LZW") {
		return "LZWDecode";
	}
	if (n == "RL") {
		return "RunLengthDecode";
	}
	if (n == "AHx") {
		return "ASCIIHexDecode";
	}
	if (n == "A85") {
		return "ASCII85Decode";
	}
	return n;
}

std::vector<std::string> StreamFilterNames(QPDFObjectHandle dict) {
	std::vector<std::string> names;
	if (!dict.isDictionary()) {
		return names;
	}
	auto filter = dict.getKey("/Filter");
	auto add = [&](QPDFObjectHandle item) {
		if (item.isName()) {
			names.push_back(NormalizeFilterName(item.getName()));
		}
	};
	if (filter.isName()) {
		add(filter);
	} else if (filter.isArray()) {
		int n = filter.getArrayNItems();
		for (int i = 0; i < n; i++) {
			add(filter.getArrayItem(i));
		}
	}
	return names;
}

// Raw PDF colorspace name: a name directly ('DeviceRGB') or the leading name of
// a colorspace array ('ICCBased', 'Indexed', 'DeviceN', ...). Empty if absent.
std::string ColorSpaceName(QPDFObjectHandle dict) {
	if (!dict.isDictionary()) {
		return std::string();
	}
	auto cs = dict.getKey("/ColorSpace");
	if (cs.isName()) {
		std::string s = cs.getName();
		return (!s.empty() && s[0] == '/') ? s.substr(1) : s;
	}
	if (cs.isArray() && cs.getArrayNItems() >= 1) {
		auto first = cs.getArrayItem(0);
		if (first.isName()) {
			std::string s = first.getName();
			return (!s.empty() && s[0] == '/') ? s.substr(1) : s;
		}
	}
	return std::string();
}

int DictIntOrDefault(QPDFObjectHandle dict, const char *key, int def) {
	if (!dict.isDictionary()) {
		return def;
	}
	auto v = dict.getKey(key);
	if (v.isInteger()) {
		return static_cast<int>(v.getIntValue());
	}
	return def;
}

std::string BufferToString(const std::shared_ptr<Buffer> &buf) {
	if (!buf || buf->getSize() == 0) {
		return std::string();
	}
	return std::string(reinterpret_cast<const char *>(buf->getBuffer()), buf->getSize());
}

// Pipe stream data at a given decode level with no re-encoding (encode_flags=0),
// so generalized/non-lossy filters are undone while lossy terminal filters
// (DCT/JPX) and undecodable ones (CCITT) are left intact.
std::string PipeStreamAtLevel(QPDFObjectHandle stream, qpdf_stream_decode_level_e level) {
	Pl_Buffer pl("image");
	bool attempted = false;
	stream.pipeStreamData(&pl, &attempted, 0 /* encode_flags: no recompress */, level, true /* suppress warnings */,
	                      false);
	pl.finish();
	return BufferToString(pl.getBufferSharedPointer());
}

void PngPut32(std::string &s, uint32_t v) {
	s.push_back(static_cast<char>((v >> 24) & 0xff));
	s.push_back(static_cast<char>((v >> 16) & 0xff));
	s.push_back(static_cast<char>((v >> 8) & 0xff));
	s.push_back(static_cast<char>(v & 0xff));
}

void PngAppendChunk(std::string &out, const char *type, const std::string &data) {
	PngPut32(out, static_cast<uint32_t>(data.size()));
	size_t crc_start = out.size();
	out.append(type, 4);
	out.append(data);
	uLong crc = crc32(0L, Z_NULL, 0);
	crc = crc32(crc, reinterpret_cast<const Bytef *>(out.data() + crc_start), static_cast<uInt>(4 + data.size()));
	PngPut32(out, static_cast<uint32_t>(crc));
}

// Minimal PNG encoder: IHDR + a single zlib-deflated IDAT (per-row filter byte 0)
// + IEND. color_type 0 (grayscale) or 2 (truecolor RGB); bit_depth 1 or 8.
// Returns empty on any inconsistency so the caller can fall back to 'raw'.
std::string EncodePng(int width, int height, int channels, int bit_depth, int color_type, const std::string &samples) {
	if (width <= 0 || height <= 0) {
		return std::string();
	}
	size_t row_bytes = (static_cast<size_t>(width) * channels * bit_depth + 7) / 8;
	if (samples.size() < row_bytes * static_cast<size_t>(height)) {
		return std::string(); // decoded data too short for the declared geometry
	}
	std::string raw;
	raw.reserve((row_bytes + 1) * static_cast<size_t>(height));
	for (int y = 0; y < height; y++) {
		raw.push_back(0); // PNG filter type: None
		raw.append(samples.data() + static_cast<size_t>(y) * row_bytes, row_bytes);
	}
	uLongf bound = compressBound(static_cast<uLong>(raw.size()));
	std::string idat;
	idat.resize(bound);
	int rc = compress2(reinterpret_cast<Bytef *>(&idat[0]), &bound, reinterpret_cast<const Bytef *>(raw.data()),
	                   static_cast<uLong>(raw.size()), Z_DEFAULT_COMPRESSION);
	if (rc != Z_OK) {
		return std::string();
	}
	idat.resize(bound);

	std::string out;
	static const unsigned char kSig[8] = {0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a};
	out.append(reinterpret_cast<const char *>(kSig), 8);
	std::string ihdr;
	PngPut32(ihdr, static_cast<uint32_t>(width));
	PngPut32(ihdr, static_cast<uint32_t>(height));
	ihdr.push_back(static_cast<char>(bit_depth));
	ihdr.push_back(static_cast<char>(color_type));
	ihdr.push_back(0); // compression method: deflate
	ihdr.push_back(0); // filter method: adaptive (only type 0 used)
	ihdr.push_back(0); // interlace: none
	PngAppendChunk(out, "IHDR", ihdr);
	PngAppendChunk(out, "IDAT", idat);
	PngAppendChunk(out, "IEND", std::string());
	return out;
}

bool IsGrayColorSpace(const std::string &cs) {
	return cs == "DeviceGray" || cs == "CalGray" || cs == "G";
}

bool IsRgbColorSpace(const std::string &cs) {
	return cs == "DeviceRGB" || cs == "CalRGB" || cs == "RGB";
}

} // namespace

// Escape a byte string for use inside a PDF literal string `( ... )`: backslash,
// parentheses get a `\` prefix; any non-printable / non-ASCII byte becomes a
// `\ddd` octal escape so the content stream stays well-formed for any input.
std::string EscapePdfLiteral(const std::string &s) {
	std::string out;
	out.reserve(s.size() + 8);
	for (unsigned char ch : s) {
		if (ch == '\\' || ch == '(' || ch == ')') {
			out.push_back('\\');
			out.push_back(static_cast<char>(ch));
		} else if (ch < 32 || ch > 126) {
			char buf[5];
			std::snprintf(buf, sizeof(buf), "\\%03o", ch);
			out += buf;
		} else {
			out.push_back(static_cast<char>(ch));
		}
	}
	return out;
}

// Format a coordinate/scalar for a content stream with a fixed, compact
// precision (content streams are ASCII; %g-style exponents are illegal).
std::string Num(double v) {
	char buf[64];
	std::snprintf(buf, sizeof(buf), "%.4f", v);
	std::string text(buf);
	if (text.find('.') != std::string::npos) {
		text.erase(text.find_last_not_of('0') + 1);
		if (text.back() == '.') {
			text.pop_back();
		}
	}
	return text == "-0" ? "0" : text;
}

std::vector<EmbeddedImage> ReadImages(const std::string &pdf_bytes, const std::string &password) {
	std::lock_guard<std::recursive_mutex> qpdf_guard(QpdfMutex());
	std::vector<EmbeddedImage> images;
	QPDF doc;
	OpenQpdfBytes(doc, pdf_bytes, password);
	QPDFPageDocumentHelper doc_pages(doc);
	auto pages = doc_pages.getAllPages();
	for (size_t page_idx = 0; page_idx < pages.size(); page_idx++) {
		int image_index = 0;
		// std::map: iterated in resource-name order, so image_index is stable.
		for (auto &entry : QPDFPageObjectHelper(pages[page_idx]).getImages()) {
			const std::string &res_name = entry.first;
			QPDFObjectHandle stream = entry.second;
			if (!stream.isStream()) {
				continue;
			}
			auto dict = stream.getDict();
			EmbeddedImage img;
			img.page = static_cast<int>(page_idx + 1);
			img.image_index = ++image_index;
			// getImages() keys carry the leading slash ('/Im0'); strip it.
			img.name = (!res_name.empty() && res_name[0] == '/') ? res_name.substr(1) : res_name;
			img.width = DictIntOrDefault(dict, "/Width", 0);
			img.height = DictIntOrDefault(dict, "/Height", 0);
			bool image_mask =
			    dict.isDictionary() && dict.getKey("/ImageMask").isBool() && dict.getKey("/ImageMask").getBoolValue();
			img.bits_per_component = DictIntOrDefault(dict, "/BitsPerComponent", image_mask ? 1 : 8);
			img.colorspace = ColorSpaceName(dict);

			auto filters = StreamFilterNames(dict);
			std::string terminal = filters.empty() ? std::string() : filters.back();

			try {
				if (terminal == "DCTDecode" || terminal == "JPXDecode" || terminal == "CCITTFaxDecode") {
					// Lossy / undecodable terminal filter: pass the encoded bytes
					// through. A lone terminal filter is exact via getRawStreamData;
					// a chain undoes the earlier generalized filters at the
					// specialized level, which never touches DCT/JPX/CCITT.
					if (filters.size() <= 1) {
						img.data = BufferToString(stream.getRawStreamData());
					} else {
						img.data = PipeStreamAtLevel(stream, qpdf_dl_specialized);
					}
					img.format = (terminal == "DCTDecode") ? "jpeg" : (terminal == "JPXDecode") ? "jp2" : "ccitt";
				} else {
					// Generalized/non-lossy (Flate/RunLength/LZW/ASCII/none): fully
					// decode to raw samples, then wrap as PNG when we can do so
					// losslessly; otherwise surface the decoded samples as 'raw'.
					std::string decoded = BufferToString(stream.getStreamData(qpdf_dl_all));
					std::string png;
					if (!image_mask && IsGrayColorSpace(img.colorspace) &&
					    (img.bits_per_component == 1 || img.bits_per_component == 8)) {
						png = EncodePng(img.width, img.height, 1, img.bits_per_component, 0 /* grayscale */, decoded);
					} else if (!image_mask && IsRgbColorSpace(img.colorspace) && img.bits_per_component == 8) {
						png = EncodePng(img.width, img.height, 3, 8, 2 /* truecolor */, decoded);
					}
					if (!png.empty()) {
						img.format = "png";
						img.data = std::move(png);
					} else {
						img.format = "raw";
						img.data = std::move(decoded);
					}
				}
			} catch (...) {
				// Best-effort per image: a stream whose data cannot be extracted
				// (unknown filter chain, corrupt stream) contributes no row rather
				// than aborting the whole document.
				continue;
			}
			images.push_back(std::move(img));
		}
	}
	return images;
}

//===--------------------------------------------------------------------===//
// Structure / encryption / JSON / repair
//===--------------------------------------------------------------------===//

static const char *EncryptionMethodName(QPDF::encryption_method_e m) {
	switch (m) {
	case QPDF::e_none:
		return "none";
	case QPDF::e_rc4:
		return "rc4";
	case QPDF::e_aes:
		return "aes";
	case QPDF::e_aesv3:
		return "aesv3";
	case QPDF::e_unknown:
	default:
		return "unknown";
	}
}

DocumentStats InspectDocument(const std::string &pdf_bytes, const std::string &password) {
	std::lock_guard<std::recursive_mutex> qpdf_guard(QpdfMutex());
	QPDF doc;
	OpenQpdfBytes(doc, pdf_bytes, password);

	DocumentStats s;
	s.is_linearized = doc.isLinearized();
	if (s.is_linearized) {
		s.linearized_ok = doc.checkLinearization();
	}
	s.page_count = static_cast<int>(QPDFPageDocumentHelper(doc).getAllPages().size());
	s.object_count = static_cast<int64_t>(doc.getObjectCount());

	auto xref = doc.getXRefTable();
	s.xref_total = static_cast<int64_t>(xref.size());
	for (auto const &kv : xref) {
		switch (kv.second.getType()) {
		case 0:
			s.xref_free++;
			break;
		case 1:
			s.xref_uncompressed++;
			break;
		case 2:
			s.xref_compressed++;
			break;
		default:
			break;
		}
	}

	int R = 0, P = 0, V = 0;
	QPDF::encryption_method_e stream_m = QPDF::e_none, string_m = QPDF::e_none, file_m = QPDF::e_none;
	s.is_encrypted = doc.isEncrypted(R, P, V, stream_m, string_m, file_m);
	if (s.is_encrypted) {
		s.enc_R = R;
		s.enc_P = P;
		s.enc_V = V;
		s.stream_method = EncryptionMethodName(stream_m);
		s.string_method = EncryptionMethodName(string_m);
		s.file_method = EncryptionMethodName(file_m);
		s.owner_password_matched = doc.ownerPasswordMatched();
		s.user_password_matched = doc.userPasswordMatched();
		s.allow_accessibility = doc.allowAccessibility();
		s.allow_extract = doc.allowExtractAll();
		s.allow_print_low = doc.allowPrintLowRes();
		s.allow_print_high = doc.allowPrintHighRes();
		s.allow_modify_assembly = doc.allowModifyAssembly();
		s.allow_modify_form = doc.allowModifyForm();
		s.allow_modify_annotation = doc.allowModifyAnnotation();
		s.allow_modify_other = doc.allowModifyOther();
		s.allow_modify_all = doc.allowModifyAll();
	} else {
		s.stream_method = "none";
		s.string_method = "none";
		s.file_method = "none";
	}

	// Drain any open-time warnings so they don't leak to stderr and so the
	// caller can surface a count.
	auto warnings = doc.getWarnings();
	s.warning_count = static_cast<int64_t>(warnings.size());
	return s;
}

std::string WriteJson(const std::string &pdf_bytes, const std::string &password, int json_version) {
	std::lock_guard<std::recursive_mutex> qpdf_guard(QpdfMutex());
	if (json_version < 1) {
		throw std::runtime_error("json_version must be >= 1");
	}
	QPDF doc;
	OpenQpdfBytes(doc, pdf_bytes, password);
	std::string out;
	Pl_String pipe("json", nullptr, out);
	// Structure-only: do not inline stream bytes (images/fonts) into the JSON.
	std::set<std::string> wanted; // empty => all objects
	doc.writeJSON(json_version, &pipe, qpdf_dl_none, qpdf_sj_none, /*file_prefix=*/"", wanted);
	pipe.finish();
	return out;
}

void Repair(const std::string &input, const std::string &output, const std::string &password) {
	std::lock_guard<std::recursive_mutex> qpdf_guard(QpdfMutex());
	QPDF doc;
	OpenQpdfFile(doc, input, password);
	PagesOf(doc, input);
	// qpdf has rebuilt a damaged table of objects while it opened the file. References to objects that do not exist
	// become null, and everything is written anew. The content of the pages stays as it is: rewriting its tokens can
	// change content that viewers still understand.
	doc.fixDanglingReferences(/*force=*/true);
	QPDFWriter writer(doc, output.c_str());
	writer.setNewlineBeforeEndstream(true);
	writer.setPreserveEncryption(false);
	writer.write();
}

} // namespace pdf_qpdf
