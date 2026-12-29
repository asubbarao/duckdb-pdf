// What each revision of a document changed: the objects of the file as it was after one save, compared with those
// after the save before it. For pdf_objects(kind := 'changes'). C++17 TU, no duckdb headers; see qpdf_ops.hpp.
#include "pdf_interrupt.hpp"
#include "qpdf_internal.hpp"
#include "qpdf_ops.hpp"

#include <qpdf/Buffer.hh>
#include <qpdf/QPDF.hh>
#include <qpdf/QPDFObjectHandle.hh>
#include <qpdf/QPDFPageDocumentHelper.hh>
#include <qpdf/QPDFPageObjectHelper.hh>

#include <openssl/sha.h>

#include <map>
#include <set>

namespace pdf_qpdf {

namespace {

struct Thing {
	std::string digest;
	std::string kind;
	int page = 0; // 0 when it belongs to none or to several
	std::string name;
	std::string value;
};
// By object number; the entries of the document's properties have their name behind it.
using State = std::map<std::pair<int, std::string>, Thing>;

std::string Digest(QPDFObjectHandle object) {
	std::string bytes;
	if (object.isStream()) {
		bytes = object.getDict().unparseResolved();
		auto data = object.getRawStreamData();
		bytes.append(reinterpret_cast<const char *>(data->getBuffer()), data->getSize());
	} else {
		bytes = object.unparseResolved();
	}
	unsigned char digest[SHA256_DIGEST_LENGTH];
	SHA256(reinterpret_cast<const unsigned char *>(bytes.data()), bytes.size(), digest);
	return std::string(reinterpret_cast<char *>(digest), sizeof(digest));
}

std::string Text(QPDFObjectHandle value) {
	if (value.isString()) {
		return value.getUTF8Value();
	}
	if (value.isName()) {
		return value.getName().substr(1);
	}
	if (value.isArray()) {
		std::string all;
		for (auto &item : value.getArrayAsVector()) {
			all += (all.empty() ? "" : ", ") + Text(item);
		}
		return all;
	}
	return value.isScalar() && !value.isNull() ? value.unparse() : std::string();
}

// An entry of a form field, which it may have from the field above it.
QPDFObjectHandle FieldEntry(QPDFObjectHandle field, const char *key) {
	for (int depth = 0; field.isDictionary() && depth < 50; depth++, field = field.getKey("/Parent")) {
		if (field.hasKey(key)) {
			return field.getKey(key);
		}
	}
	return QPDFObjectHandle::newNull();
}

std::string FieldName(QPDFObjectHandle field) {
	std::string name;
	for (int depth = 0; field.isDictionary() && depth < 50; depth++, field = field.getKey("/Parent")) {
		if (field.getKey("/T").isString()) {
			name = field.getKey("/T").getUTF8Value() + (name.empty() ? "" : "." + name);
		}
	}
	return name;
}

void Describe(QPDFObjectHandle object, Thing &thing) {
	auto dict = object.isStream() ? object.getDict() : object;
	if (!dict.isDictionary()) {
		return;
	}
	const auto type = Text(dict.getKey("/Type")), subtype = Text(dict.getKey("/Subtype"));
	if (type == "Sig" || type == "DocTimeStamp" || (dict.hasKey("/ByteRange") && dict.hasKey("/Contents"))) {
		thing.kind = "signature";
		thing.value = Text(dict.getKey("/Reason"));
	} else if (subtype == "Widget" || (dict.hasKey("/FT") && dict.hasKey("/T"))) {
		thing.kind = "form field";
		thing.name = FieldName(object);
		auto value = FieldEntry(object, "/V");
		thing.value = value.isDictionary() ? std::string("(signed)") : Text(value);
	} else if (type == "Annot" || (dict.hasKey("/Rect") && !subtype.empty())) {
		thing.kind = subtype == "Link" ? "link" : "comment";
		thing.name = subtype;
		thing.value = Text(subtype == "Link" ? dict.getKey("/A").getKeyIfDict("/URI") : dict.getKey("/Contents"));
	} else if (type == "Page") {
		thing.kind = "page";
	} else if (type == "Catalog" || type == "Pages") {
		thing.kind = "document structure";
	} else if (type == "Font" || type == "FontDescriptor") {
		thing.kind = "font";
		thing.name = Text(dict.getKey(type == "Font" ? "/BaseFont" : "/FontName"));
	} else if (type == "Metadata") {
		thing.kind = "metadata";
	} else if (type == "Filespec" || type == "EmbeddedFile") {
		thing.kind = "attachment";
		thing.name = Text(dict.getKey(dict.hasKey("/UF") ? "/UF" : "/F"));
	} else if (subtype == "Image") {
		thing.kind = "image";
	} else if (subtype == "Form") {
		thing.kind = "drawing";
	} else if (Text(dict.getKey("/S")) == "JavaScript") {
		thing.kind = "script";
		thing.value = Text(dict.getKey("/JS"));
	}
}

State ReadState(QPDF &doc) {
	State state;
	std::map<int, int> page_of;
	std::set<int> page_contents;
	auto belongs = [&](QPDFObjectHandle object, int page) {
		if (object.isIndirect()) {
			auto known = page_of.emplace(object.getObjectID(), page);
			if (!known.second && known.first->second != page) {
				known.first->second = 0;
			}
		}
	};
	int number = 0;
	for (auto &helper : QPDFPageDocumentHelper(doc).getAllPages()) {
		number++;
		auto page = helper.getObjectHandle();
		belongs(page, number);
		auto contents = page.getKey("/Contents");
		for (auto &part :
		     contents.isArray() ? contents.getArrayAsVector() : std::vector<QPDFObjectHandle> {contents}) {
			belongs(part, number);
			if (part.isIndirect()) {
				page_contents.insert(part.getObjectID());
			}
		}
		if (page.getKey("/Annots").isArray()) {
			for (auto &annotation : page.getKey("/Annots").getArrayAsVector()) {
				belongs(annotation, number);
			}
		}
		auto resources = helper.getAttribute("/Resources", false);
		for (const char *group : {"/XObject", "/Font"}) {
			auto entries = resources.getKeyIfDict(group);
			for (auto &key : entries.isDictionary() ? entries.getKeys() : std::set<std::string>()) {
				belongs(entries.getKey(key), number);
			}
		}
	}
	auto properties = doc.getTrailer().getKey("/Info");
	for (auto &key : properties.isDictionary() ? properties.getKeys() : std::set<std::string>()) {
		Thing thing;
		thing.kind = "property";
		thing.name = key.substr(1);
		thing.value = thing.digest = Text(properties.getKey(key));
		state[{properties.isIndirect() ? properties.getObjectID() : 0, key}] = thing;
	}
	for (auto &object : doc.getAllObjects()) {
		pdf_interrupt::Check();
		const int id = object.getObjectID();
		if (object.isNull() || (properties.isIndirect() && id == properties.getObjectID())) {
			continue;
		}
		if (object.isStream()) {
			const auto type = Text(object.getDict().getKey("/Type"));
			if (type == "XRef" || type == "ObjStm") {
				continue; // how the file is stored, not what it holds
			}
		}
		Thing thing;
		thing.kind = page_contents.count(id) ? "page content" : "other";
		if (thing.kind == "other") {
			Describe(object, thing);
		}
		thing.digest = Digest(object);
		auto page = page_of.find(id);
		thing.page = page == page_of.end() ? 0 : page->second;
		state[{id, std::string()}] = std::move(thing);
	}
	return state;
}

} // namespace

std::vector<RevisionChange> ReadChanges(const std::string &pdf_bytes, const std::vector<int64_t> &revision_ends,
                                        const std::string &password) {
	std::vector<RevisionChange> changes;
	State before;
	bool has_before = false;
	for (size_t revision = 0; revision < revision_ends.size(); revision++) {
		const bool is_last = revision + 1 == revision_ends.size();
		const auto bytes = is_last ? pdf_bytes : pdf_bytes.substr(0, static_cast<size_t>(revision_ends[revision]));
		State after;
		try {
			QPDF doc;
			OpenQpdfBytes(doc, bytes, password);
			after = ReadState(doc);
		} catch (const DocumentError &) {
			if (is_last) {
				throw;
			}
			continue; // not a document yet; what it holds counts for the next revision
		}
		if (has_before) {
			bool is_signed = false;
			for (auto &entry : before) {
				is_signed = is_signed || entry.second.kind == "signature";
			}
			auto report = [&](const char *change, int id, const Thing *old_thing, const Thing *new_thing) {
				const Thing &thing = new_thing ? *new_thing : *old_thing;
				RevisionChange row;
				row.revision_index = static_cast<int>(revision);
				row.change = change;
				row.kind = thing.kind;
				row.page = thing.page;
				row.name = thing.name;
				row.old_value = old_thing ? old_thing->value : std::string();
				row.new_value = new_thing ? new_thing->value : std::string();
				row.object_id = id;
				row.after_signature = is_signed;
				changes.push_back(std::move(row));
			};
			for (auto &entry : after) {
				auto old = before.find(entry.first);
				if (old == before.end()) {
					report("added", entry.first.first, nullptr, &entry.second);
				} else if (old->second.digest != entry.second.digest) {
					report("changed", entry.first.first, &old->second, &entry.second);
				}
			}
			for (auto &entry : before) {
				if (!after.count(entry.first)) {
					report("removed", entry.first.first, &entry.second, nullptr);
				}
			}
		}
		before = std::move(after);
		has_before = true;
	}
	return changes;
}

} // namespace pdf_qpdf
