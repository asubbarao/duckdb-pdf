// What a document holds, read with qpdf: annotations, the pages of bookmarks, tags, statistics and JSON. No duckdb or
// poppler headers here; see qpdf_ops.hpp.
#include "qpdf_ops.hpp"
#include "pdf_interrupt.hpp"
#include "qpdf_internal.hpp"

#include <qpdf/Constants.h>
#include <qpdf/Pipeline.hh>
#include <qpdf/QPDF.hh>
#include <qpdf/QPDFAnnotationObjectHelper.hh>
#include <qpdf/QPDFObjGen.hh>
#include <qpdf/QPDFObjectHandle.hh>
#include <qpdf/QPDFOutlineDocumentHelper.hh>
#include <qpdf/QPDFPageDocumentHelper.hh>
#include <qpdf/QPDFPageObjectHelper.hh>
#include <qpdf/QPDFXRefEntry.hh>

#include <map>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace pdf_qpdf {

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

namespace {

// Collects the JSON, and ends when the query is cancelled.
class JsonSink : public Pipeline {
public:
	JsonSink() : Pipeline("json", nullptr) {
	}
	void write(unsigned char const *data, size_t length) override {
		if (++writes % 1024 == 0) {
			pdf_interrupt::Check();
		}
		text.append(reinterpret_cast<const char *>(data), length);
	}
	void finish() override {
	}
	std::string text;

private:
	size_t writes = 0;
};

} // namespace

std::string WriteJson(const std::string &pdf_bytes, const std::string &password, int json_version) {
	if (json_version < 1) {
		throw std::runtime_error("json_version must be >= 1");
	}
	QPDF doc;
	OpenQpdfBytes(doc, pdf_bytes, password);
	JsonSink sink;
	// Structure-only: do not inline stream bytes (images/fonts) into the JSON.
	std::set<std::string> wanted; // empty => all objects
	doc.writeJSON(json_version, &sink, qpdf_dl_none, qpdf_sj_none, /*file_prefix=*/"", wanted);
	return std::move(sink.text);
}

} // namespace pdf_qpdf
