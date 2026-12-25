// Form fields of pages that are copied into a new document.
//
// The copy of a page has its widgets, and through them their fields, with every other widget of those fields: a field
// can have widgets on several pages, and a group can hold most of the form. So the trees are cut back to the widgets
// on the copied pages, and then listed in the new document's form.
#include "qpdf_assemble.hpp"

#include <algorithm>
#include <utility>

namespace pdf_qpdf {

namespace {

std::vector<QPDFObjectHandle> Annotations(QPDFObjectHandle page) {
	auto annotations = page.getKey("/Annots");
	return annotations.isArray() ? annotations.getArrayAsVector() : std::vector<QPDFObjectHandle>();
}

std::vector<QPDFObjectHandle> Widgets(QPDFObjectHandle page) {
	std::vector<QPDFObjectHandle> widgets;
	for (auto &annotation : Annotations(page)) {
		if (annotation.isIndirect() && annotation.isDictionary() &&
		    annotation.getKey("/Subtype").isNameAndEquals("/Widget")) {
			widgets.push_back(annotation);
		}
	}
	return widgets;
}

// The widget, its field, and the groups above, topmost last.
std::vector<QPDFObjectHandle> Ancestry(QPDFObjectHandle widget) {
	std::vector<QPDFObjectHandle> chain;
	QPDFObjGen::set seen;
	for (auto node = widget; node.isDictionary() && node.isIndirect() && seen.add(node);
	     node = node.getKey("/Parent")) {
		chain.push_back(node);
	}
	return chain;
}

void ForEachField(QPDFObjectHandle field, const std::function<void(QPDFObjectHandle)> &visit) {
	std::vector<QPDFObjectHandle> pending {field};
	QPDFObjGen::set seen;
	while (!pending.empty()) {
		auto node = pending.back();
		pending.pop_back();
		if (!node.isDictionary() || !seen.add(node)) {
			continue;
		}
		visit(node);
		auto kids = node.getKey("/Kids");
		for (int i = 0; kids.isArray() && i < kids.getArrayNItems(); i++) {
			pending.push_back(kids.getArrayItem(i));
		}
	}
}

// Keeps only the children for which `keep` holds.
void Filter(QPDFObjectHandle field, const std::function<bool(QPDFObjectHandle)> &keep) {
	auto kids = field.getKey("/Kids");
	if (!kids.isArray()) {
		return;
	}
	auto kept = QPDFObjectHandle::newArray();
	for (auto &kid : kids.getArrayAsVector()) {
		if (keep(kid)) {
			kept.appendItem(kid);
		}
	}
	field.replaceKey("/Kids", kept);
}

bool IsSigned(QPDFObjectHandle field) {
	QPDFObjectHandle type = QPDFObjectHandle::newNull();
	bool has_value = false;
	for (auto &node : Ancestry(field)) {
		type = type.isNull() ? node.getKey("/FT") : type;
		has_value = has_value || node.getKey("/V").isDictionary();
	}
	return has_value && type.isNameAndEquals("/Sig");
}

// The new file is not the one that was signed. What a signature shows on the page stays, as a stamp, without the claim.
void DropSignatures(const CopiedPages &copied, const QPDFObjGen::set &signatures) {
	if (signatures.empty()) {
		return;
	}
	for (auto page : copied.pages) {
		auto kept = QPDFObjectHandle::newArray();
		for (auto &annotation : Annotations(page.copy)) {
			if (signatures.count(annotation.getObjGen())) {
				if (!annotation.getKey("/AP").getKeyIfDict("/N").isStream()) {
					continue;
				}
				for (auto key : {"/FT", "/Ff", "/T", "/TU", "/V", "/SV", "/Lock", "/Parent", "/DA", "/MK"}) {
					annotation.removeKey(key);
				}
				annotation.replaceKey("/Subtype", QPDFObjectHandle::newName("/Stamp"));
			}
			kept.appendItem(annotation);
		}
		page.copy.replaceKey("/Annots", kept);
	}
}

} // namespace

QPDFObjectHandle FormAssembler::Form() {
	auto root = out.getRoot();
	auto form = root.getKey("/AcroForm");
	if (!form.isDictionary()) {
		form = out.makeIndirectObject(QPDFObjectHandle::newDictionary());
		form.replaceKey("/Fields", QPDFObjectHandle::newArray());
		root.replaceKey("/AcroForm", form);
	}
	return form;
}

// Fields of the same name are one field with one value, so a name that is taken gets a number, as in qpdf.
void FormAssembler::AddField(QPDFObjectHandle field) {
	if (!topmost.insert(field.getObjGen()).second) {
		return;
	}
	auto name = field.getKey("/T");
	if (name.isString()) {
		const auto wanted = name.getUTF8Value();
		auto free = wanted;
		for (int suffix = 1; !names.insert(free).second; suffix++) {
			free = wanted + "+" + std::to_string(suffix);
		}
		if (free != wanted) {
			field.replaceKey("/T", QPDFObjectHandle::newUnicodeString(free));
		}
	}
	Form().getKey("/Fields").appendItem(field);
}

void FormAssembler::Add(const CopiedPages &copied) {
	auto source_form = copied.source.doc.getRoot().getKey("/AcroForm");
	auto source_fields = source_form.getKeyIfDict("/Fields");
	if (!source_fields.isArray()) {
		return;
	}

	QPDFObjGen::set alive;
	std::map<QPDFObjGen, QPDFObjectHandle> copy_of; // of the topmost fields, by original
	for (auto &page : copied.pages) {
		std::map<QPDFObjGen, QPDFObjectHandle> originals;
		for (auto &widget : Widgets(page.original)) {
			originals.emplace(widget.getObjGen(), widget);
			auto chain = Ancestry(widget);
			auto copy = Ancestry(CopyObject(out, copied.source, widget));
			for (auto &node : copy) {
				alive.add(node);
			}
			if (!chain.empty() && chain.size() == copy.size()) {
				copy_of.emplace(chain.back().getObjGen(), copy.back());
			}
		}
	}
	std::vector<QPDFObjectHandle> fields;
	for (auto &original : source_fields.getArrayAsVector()) {
		if (!original.isIndirect() || !original.isDictionary()) {
			continue;
		}
		const auto found = copy_of.find(original.getObjGen());
		if (copied.whole) {
			// Some fields have no widget, only a value.
			fields.push_back(CopyObject(out, copied.source, original));
		} else if (found != copy_of.end()) {
			fields.push_back(found->second);
		}
	}
	if (!copied.whole) {
		for (auto &field : fields) {
			ForEachField(field, [&](QPDFObjectHandle node) {
				Filter(node, [&](QPDFObjectHandle kid) { return alive.count(kid.getObjGen()); });
			});
		}
	}

	QPDFObjGen::set signatures;
	for (auto &field : fields) {
		ForEachField(field, [&](QPDFObjectHandle node) {
			if (IsSigned(node)) {
				signatures.add(node);
			}
		});
	}
	for (auto &field : fields) {
		ForEachField(field, [&](QPDFObjectHandle node) {
			Filter(node, [&](QPDFObjectHandle kid) { return signatures.count(kid.getObjGen()) == 0; });
		});
	}
	DropSignatures(copied, signatures);
	fields.erase(std::remove_if(fields.begin(), fields.end(),
	                            [&](QPDFObjectHandle field) { return signatures.count(field.getObjGen()); }),
	             fields.end());
	if (fields.empty()) {
		return;
	}
	AddDefaults(copied, fields);
	for (auto &field : fields) {
		AddField(field);
	}
}

// What the source's form says for all of its fields: fonts, the default appearance and alignment, and the order in
// which they are calculated.
void FormAssembler::AddDefaults(const CopiedPages &copied, const std::vector<QPDFObjectHandle> &fields) {
	auto source_form = copied.source.doc.getRoot().getKey("/AcroForm");
	const bool first = !out.getRoot().getKey("/AcroForm").isDictionary();
	auto form = Form();
	if (source_form.getKey("/NeedAppearances").isBool() && source_form.getKey("/NeedAppearances").getBoolValue()) {
		form.replaceKey("/NeedAppearances", QPDFObjectHandle::newBool(true));
	}

	std::map<std::string, std::string> renamed; // fonts whose name is taken
	auto resources = source_form.getKey("/DR");
	if (resources.isDictionary()) {
		auto copy = CopyValue(out, copied.source, resources);
		auto mine = form.getKey("/DR");
		if (!mine.isDictionary()) {
			form.replaceKey("/DR", copy);
		} else {
			auto fonts = mine.getKey("/Font");
			if (!fonts.isDictionary()) {
				fonts = mine.replaceKeyAndGetNew("/Font", QPDFObjectHandle::newDictionary());
			}
			for (auto &font : copy.getKey("/Font").isDictionary() ? copy.getKey("/Font").getDictAsMap()
			                                                      : std::map<std::string, QPDFObjectHandle>()) {
				auto name = font.first;
				for (int suffix = 1;
				     fonts.hasKey(name) && fonts.getKey(name).unparseResolved() != font.second.unparseResolved();
				     suffix++) {
					name = font.first + "_" + std::to_string(suffix);
				}
				fonts.replaceKey(name, font.second);
				if (name != font.first) {
					renamed[font.first] = name;
				}
			}
		}
	}

	for (auto key : {"/DA", "/Q"}) {
		auto value = source_form.getKey(key);
		if (first) {
			if (!value.isNull()) {
				form.replaceKey(key, CopyValue(out, copied.source, value));
			}
			continue;
		}
		if (value.unparseResolved() == form.getKey(key).unparseResolved() && renamed.empty()) {
			continue;
		}
		if (value.isNull() && !form.getKey(key).isNull() && std::string(key) == "/Q") {
			value = QPDFObjectHandle::newInteger(0);
		}
		for (auto field : fields) {
			if (field.getKey(key).isNull() && !value.isNull()) {
				field.replaceKey(key, CopyValue(out, copied.source, value));
			}
		}
	}
	if (!renamed.empty()) {
		for (auto &field : fields) {
			ForEachField(field, [&](QPDFObjectHandle node) {
				if (!node.getKey("/DA").isString()) {
					return;
				}
				// "/Helv 12 Tf 0 g"
				auto look = node.getKey("/DA").getStringValue();
				const auto start = look.find('/');
				const auto end = look.find_first_of(" \t\r\n", start);
				const auto font = start == std::string::npos || end == std::string::npos
				                      ? renamed.end()
				                      : renamed.find(look.substr(start, end - start));
				if (font != renamed.end()) {
					look.replace(start, end - start, font->second);
					node.replaceKey("/DA", QPDFObjectHandle::newString(look));
				}
			});
		}
	}

	auto order = source_form.getKey("/CO");
	if (order.isArray()) {
		QPDFObjGen::set listed;
		for (auto &field : fields) {
			ForEachField(field, [&](QPDFObjectHandle node) { listed.add(node); });
		}
		auto all = form.getKey("/CO");
		all = all.isArray() ? all : QPDFObjectHandle::newArray();
		for (auto &original : order.getArrayAsVector()) {
			auto field = original.isIndirect() ? CopyObject(out, copied.source, original) : original;
			if (field.isIndirect() && listed.count(field.getObjGen())) {
				all.appendItem(field);
			}
		}
		form.replaceKey("/CO", all);
	}
}

void FormAssembler::Repeat(QPDFObjectHandle page, QPDFObjectHandle repeated) {
	auto annotations = page.getKey("/Annots");
	if (!annotations.isArray()) {
		return;
	}
	std::map<QPDFObjGen, QPDFObjectHandle> copies;
	auto copy_of = [&](QPDFObjectHandle object, bool &added) {
		auto found = copies.find(object.getObjGen());
		added = found == copies.end();
		if (added) {
			found = copies.emplace(object.getObjGen(), out.makeIndirectObject(object.shallowCopy())).first;
		}
		return found->second;
	};
	auto repeated_annotations = QPDFObjectHandle::newArray();
	std::vector<QPDFObjectHandle> fields;
	for (auto &annotation : annotations.getArrayAsVector()) {
		if (!annotation.isIndirect() || !annotation.isDictionary()) {
			repeated_annotations.appendItem(annotation);
			continue;
		}
		bool added;
		auto copy = copy_of(annotation, added);
		copy.replaceKey("/P", repeated);
		copy.removeKey("/StructParent");
		repeated_annotations.appendItem(copy);
		if (!annotation.getKey("/Subtype").isNameAndEquals("/Widget")) {
			continue;
		}
		// The groups above, each with the copies of only those widgets that are on this page.
		auto chain = Ancestry(annotation);
		for (size_t i = 1; i < chain.size() && added; i++) {
			auto parent = copy_of(chain[i], added);
			if (added) {
				parent.replaceKey("/Kids", QPDFObjectHandle::newArray());
			}
			parent.getKey("/Kids").appendItem(copy);
			copy.replaceKey("/Parent", parent);
			copy = parent;
		}
		if (added && topmost.count(chain.back().getObjGen())) {
			fields.push_back(copy);
		}
	}
	// Annotations also point to each other: a comment to its popup, an answer to its question.
	for (auto &entry : copies) {
		for (auto key : {"/Popup", "/Parent", "/IRT"}) {
			const auto target = copies.find(entry.second.getKey(key).getObjGen());
			if (target != copies.end() && entry.second.getKey(key).isIndirect()) {
				entry.second.replaceKey(key, target->second);
			}
		}
	}
	repeated.replaceKey("/Annots", repeated_annotations);
	for (auto &field : fields) {
		AddField(field);
	}
}

} // namespace pdf_qpdf
