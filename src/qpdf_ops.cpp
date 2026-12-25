//===--------------------------------------------------------------------===//
// qpdf_ops.cpp — document operations on qpdf.
//
// See qpdf_ops.hpp for why: qpdf headers require C++17, libduckdb_static may
// be built at C++11, and mixing standards across a duckdb header is an ODR
// violation. This file therefore includes qpdf and the standard library ONLY —
// absolutely no duckdb headers, no poppler. CMakeLists.txt pins -std=c++17
// (/std:c++17 on MSVC) on it and on qpdf_forms.cpp.
//
// Threads: qpdf may be used on several threads as long as each has its own QPDF
// object. Every function here opens its own, so none of them takes a lock.
//===--------------------------------------------------------------------===//
#include "qpdf_ops.hpp"
#include "pdf_interrupt.hpp"
#include "qpdf_guard.hpp"
#include "qpdf_internal.hpp"
#include "qpdf_text.hpp"

#include <qpdf/Buffer.hh>
#include <qpdf/BufferInputSource.hh>
#include <qpdf/ClosedFileInputSource.hh>
#include <qpdf/Constants.h>
#include <qpdf/FileInputSource.hh>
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

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <intrin.h>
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
#include <set>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace pdf_qpdf {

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

// How far the stack has grown, for the difference of two calls.
static uintptr_t StackPosition() {
#ifdef _MSC_VER
	return reinterpret_cast<uintptr_t>(_AddressOfReturnAddress());
#else
	return reinterpret_cast<uintptr_t>(__builtin_frame_address(0));
#endif
}

// A source that stops being read when the query is cancelled. qpdf reads objects when it needs them, so that ends any
// long step. It also stops qpdf from exhausting the stack while it opens a document: for a damaged one it walks the
// page tree by recursion then, before CheckPageTree can look at it.
template <class SOURCE>
class GuardedSource : public SOURCE {
public:
	using SOURCE::SOURCE;
	size_t read(char *buffer, size_t length) override {
		pdf_interrupt::Check();
		if (stack_start != 0) {
			const auto position = StackPosition();
			const auto used = position < stack_start ? stack_start - position : position - stack_start;
			if (used > MAX_STACK) {
				is_too_deep = true;
				throw DocumentError(DocumentError::Reason::TOO_DEEP, this->getName());
			}
		}
		return SOURCE::read(buffer, length);
	}

	uintptr_t stack_start = 0; // while the document is opened
	bool is_too_deep = false;

private:
	static constexpr uintptr_t MAX_STACK = 256 * 1024;
};

// `path` is empty for a document in memory.
template <class SOURCE>
static void OpenQpdfSource(QPDF &doc, const std::shared_ptr<GuardedSource<SOURCE>> &source, const std::string &path,
                           const std::string &password) {
	source->stack_start = StackPosition();
	try {
		doc.processInputSource(source, password.empty() ? nullptr : password.c_str());
	} catch (const QPDFExc &e) {
		if (!source->is_too_deep) {
			throw OpenError(e, path);
		}
	}
	source->stack_start = 0;
	if (source->is_too_deep) {
		// qpdf may have taken it for damage and gone on.
		throw DocumentError(DocumentError::Reason::TOO_DEEP, path);
	}
	CheckPageTree(doc, path);
}

// Every read-only entry point opens from a byte buffer rather than a path, so
// the caller reads the file through DuckDB's filesystem and an https:// or
// s3:// document is as readable as a local one. Writers still take paths: qpdf streams the source lazily into
// the output file it owns.
void OpenQpdfBytes(QPDF &doc, const std::string &pdf_bytes, const std::string &password) {
	auto *data = reinterpret_cast<unsigned char *>(const_cast<char *>(pdf_bytes.data())); // only read
	auto source = std::make_shared<GuardedSource<BufferInputSource>>(
	    "document", new Buffer(data, pdf_bytes.size()), true /* owns the Buffer, which does not own data */);
	OpenQpdfSource(doc, source, "", password);
}

void OpenQpdfFile(QPDF &doc, const std::string &path, const std::string &password) {
	OpenQpdfSource(doc, std::make_shared<GuardedSource<FileInputSource>>(path.c_str()), path, password);
}

void OpenQpdfFileOnDemand(QPDF &doc, const std::string &path, const std::string &password) {
	auto file = std::make_shared<GuardedSource<ClosedFileInputSource>>(path.c_str());
	file->stayOpen(true);
	OpenQpdfSource(doc, file, path, password);
	file->stayOpen(false);
}

std::vector<QPDFPageObjectHelper> PagesOf(QPDF &doc, const std::string &path) {
	auto pages = QPDFPageDocumentHelper(doc).getAllPages();
	if (pages.empty()) {
		throw DocumentError(DocumentError::Reason::NO_PAGES, path);
	}
	return pages;
}

void WriteOutput(QPDFWriter &writer) {
	writer.registerProgressReporter(
	    std::make_shared<QPDFWriter::FunctionProgressReporter>([](int) { pdf_interrupt::Check(); }));
	writer.write();
	// qpdf takes some errors of a read, also that of a cancelled query, for a damaged stream
	// and goes on. Such a file must not be kept.
	pdf_interrupt::Check();
}

void WriteDocument(QPDF &doc, const std::string &output) {
	QPDFWriter writer(doc, output.c_str());
	writer.setNewlineBeforeEndstream(true);
	WriteOutput(writer);
}

void Rotate(const std::string &input, const std::string &output, int degrees, bool all_pages,
            const std::string &pages_spec, const std::string &password) {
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
		WriteOutput(writer);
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
	WriteOutput(writer);
}

void Decrypt(const std::string &input, const std::string &output, const std::string &password) {
	QPDF doc;
	OpenQpdfFile(doc, input, password);
	QPDFWriter writer(doc, output.c_str());
	writer.setNewlineBeforeEndstream(true);
	writer.setPreserveEncryption(false);
	WriteOutput(writer);
}

std::vector<Annotation> ReadAnnotations(const std::string &pdf_bytes, const std::string &password) {
	std::vector<Annotation> annotations;
	QPDF doc;
	OpenQpdfBytes(doc, pdf_bytes, password);
	QPDFPageDocumentHelper doc_pages(doc);
	auto pages = doc_pages.getAllPages();
	for (size_t page_idx = 0; page_idx < pages.size(); page_idx++) {
		pdf_interrupt::Check();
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
	QPDF doc;
	OpenQpdfBytes(doc, pdf_bytes, password);
	QPDFPageDocumentHelper doc_pages(doc);
	std::map<QPDFObjGen, int> page_numbers;
	auto pages = doc_pages.getAllPages();
	for (size_t page_idx = 0; page_idx < pages.size(); page_idx++) {
		pdf_interrupt::Check();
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
		pdf_interrupt::Check();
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
	WriteOutput(writer);
}

} // namespace pdf_qpdf
