// Tags of pages that are copied into a new document.
//
// Tags are a tree over the whole document, with links both ways: an element lists the marked pieces of page content
// that belong to it, and the parent tree finds the element for a numbered piece. This copies the elements with
// something on the copied pages, and those above them, and numbers the pages again.
#include "qpdf_assemble.hpp"

#include <qpdf/QPDFNameTreeObjectHelper.hh>
#include <qpdf/QPDFNumberTreeObjectHelper.hh>

#include <cstdint>
#include <utility>

namespace pdf_qpdf {

namespace {

constexpr int DEEPEST_ELEMENT = 500;

std::vector<QPDFObjectHandle> Items(QPDFObjectHandle value) {
	if (value.isArray()) {
		return value.getArrayAsVector();
	}
	return value.isNull() ? std::vector<QPDFObjectHandle>() : std::vector<QPDFObjectHandle> {value};
}

// Pictures and forms on a page can be tagged as a whole, and a form can hold tagged pieces.
void CollectXObjects(QPDFObjectHandle resources, QPDFObjGen::set &seen, std::vector<QPDFObjectHandle> &found) {
	std::vector<QPDFObjectHandle> pending {resources};
	while (!pending.empty()) {
		auto xobjects = pending.back().getKeyIfDict("/XObject");
		pending.pop_back();
		if (!xobjects.isDictionary()) {
			continue;
		}
		for (auto &entry : xobjects.getDictAsMap()) {
			auto xobject = entry.second;
			if (xobject.isStream() && seen.add(xobject)) {
				found.push_back(xobject);
				pending.push_back(xobject.getDict().getKey("/Resources"));
			}
		}
	}
}

QPDFObjectHandle DictOf(QPDFObjectHandle object) {
	return object.isStream() ? object.getDict() : object;
}

} // namespace

void SourceTags::Read(QPDF &doc) {
	auto root = doc.getRoot().getKey("/StructTreeRoot");
	if (!root.isDictionary()) {
		return;
	}
	QPDFObjGen::set seen;
	auto add = [&](QPDFObjectHandle object, size_t parent) {
		if (object.isDictionary() && object.getKey("/S").isName() && (!object.isIndirect() || seen.add(object))) {
			elements.push_back({object, parent == SIZE_MAX ? elements.size() : parent});
		}
	};
	for (auto &child : Items(root.getKey("/K"))) {
		add(child, SIZE_MAX);
	}
	for (size_t i = 0; i < elements.size(); i++) {
		auto element = elements[i].object;
		auto page = element.getKey("/Pg");
		for (auto &child : Items(element.getKey("/K"))) {
			if (child.isInteger()) {
				on[page.getObjGen()].push_back(i);
			} else if (child.isDictionary() && child.getKey("/S").isName()) {
				add(child, i);
			} else if (child.isDictionary()) {
				auto object = child.getKey("/Obj");
				auto own_page = child.getKey("/Pg");
				on[(object.isNull() ? own_page.isNull() ? page : own_page : object).getObjGen()].push_back(i);
			}
		}
	}
	auto tree = root.getKey("/ParentTree");
	if (tree.isDictionary()) {
		for (auto &entry : QPDFNumberTreeObjectHelper(tree, doc)) {
			parent_tree.emplace(entry.first, entry.second);
		}
	}
}

struct TagAssembler::Copy {
	const CopiedPages &copied;
	QPDFObjGen::set needed;                          // the elements above something on a copied page
	QPDFObjGen::set objects;                         // annotations and XObjects of the copied pages
	std::map<QPDFObjGen, QPDFObjectHandle> elements; // by original
	std::map<std::string, std::string> roles;        // names that mean something else in the new document
	std::vector<std::pair<QPDFObjectHandle, QPDFObjectHandle>> numbered; // what has numbers, and its copy
};

void TagAssembler::Add(const CopiedPages &copied) {
	auto &source = copied.source;
	const bool tagged = !source.tags.elements.empty();
	all_tagged = all_tagged && tagged;
	if (!tagged) {
		// Numbers without a parent tree would point into that of another document.
		for (auto page : copied.pages) {
			page.copy.removeKey("/StructParents");
			for (auto &annotation : Items(page.copy.getKey("/Annots"))) {
				if (annotation.isDictionary()) {
					annotation.removeKey("/StructParent");
				}
			}
		}
		return;
	}
	Copy copy {copied, {}, {}, {}, {}, {}};
	for (auto &page : copied.pages) {
		copy.numbered.emplace_back(page.original, page.copy);
		QPDFObjGen::set kept;
		for (auto &annotation : Items(page.copy.getKey("/Annots"))) {
			kept.add(annotation);
		}
		for (auto &annotation : Items(page.original.getKey("/Annots"))) {
			if (annotation.isIndirect() && annotation.isDictionary()) {
				auto annotation_copy = CopyObject(out, source, annotation);
				if (kept.count(annotation_copy.getObjGen())) {
					copy.objects.add(annotation);
					copy.numbered.emplace_back(annotation, annotation_copy);
				}
			}
		}
		std::vector<QPDFObjectHandle> xobjects;
		CollectXObjects(page.original.getKey("/Resources"), copy.objects, xobjects);
		for (auto &xobject : xobjects) {
			copy.numbered.emplace_back(xobject, CopyObject(out, source, xobject));
		}
	}

	for (auto &object : copy.numbered) {
		const auto found = source.tags.on.find(object.first.getObjGen());
		if (found == source.tags.on.end()) {
			continue;
		}
		for (size_t position : found->second) {
			auto element = source.tags.elements[position];
			while (copy.needed.add(element.object) && element.parent != position) {
				position = element.parent;
				element = source.tags.elements[position];
			}
		}
	}

	auto source_root = source.doc.getRoot().getKey("/StructTreeRoot");
	if (!root.isInitialized()) {
		root = out.makeIndirectObject(QPDFObjectHandle::newDictionary());
		root.replaceKey("/Type", QPDFObjectHandle::newName("/StructTreeRoot"));
		root.replaceKey("/K", QPDFObjectHandle::newArray());
	}
	for (auto key : {"/RoleMap", "/ClassMap"}) {
		auto map = source_root.getKey(key);
		if (!map.isDictionary()) {
			continue;
		}
		auto merged = root.getKey(key);
		if (!merged.isDictionary()) {
			merged = root.replaceKeyAndGetNew(key, QPDFObjectHandle::newDictionary());
		}
		for (auto &entry : map.getDictAsMap()) {
			if (!merged.hasKey(entry.first)) {
				merged.replaceKey(entry.first, CopyValue(out, source, entry.second));
			} else if (entry.second.isName() && merged.getKey(entry.first).isName() &&
			           merged.getKey(entry.first).getName() != entry.second.getName()) {
				copy.roles[entry.first] = entry.second.getName();
			}
		}
	}
	auto namespaces = source_root.getKey("/Namespaces");
	if (namespaces.isArray()) {
		auto merged = root.getKey("/Namespaces");
		if (!merged.isArray()) {
			merged = root.replaceKeyAndGetNew("/Namespaces", QPDFObjectHandle::newArray());
		}
		for (auto &space : namespaces.getArrayAsVector()) {
			merged.appendItem(CopyValue(out, source, space));
		}
	}

	auto children = root.getKey("/K");
	for (auto &child : Items(source_root.getKey("/K"))) {
		auto element = CopyChild(copy, child, QPDFObjectHandle::newNull(), root, false, 0);
		if (!element.isNull()) {
			children.appendItem(element);
		}
	}
	for (auto &object : copy.numbered) {
		Renumber(copy, object.first, object.second);
	}
}

// One entry of an element's /K: an element, a piece of page content, or an annotation or picture. Null when it is
// not on a copied page.
QPDFObjectHandle TagAssembler::CopyChild(Copy &copy, QPDFObjectHandle child, QPDFObjectHandle page,
                                         QPDFObjectHandle parent, bool in_row, int depth) {
	const auto page_copy = [&](QPDFObjectHandle original) {
		const auto found = copy.copied.copy_of.find(original.getObjGen());
		return !original.isIndirect() || found == copy.copied.copy_of.end() ? QPDFObjectHandle::newNull()
		                                                                    : found->second;
	};
	const auto null = QPDFObjectHandle::newNull();
	if (child.isInteger()) {
		return page_copy(page).isNull() ? null : QPDFObjectHandle::newInteger(child.getIntValue());
	}
	if (!child.isDictionary()) {
		return null;
	}
	if (child.getKey("/S").isName()) {
		if (!child.isIndirect() || copy.needed.count(child.getObjGen())) {
			return CopyElement(copy, child, parent, depth);
		}
		// An empty cell has no content on any page, but without it the cells after it would move.
		auto type = child.getKey("/S");
		if (in_row && (type.isNameAndEquals("/TD") || type.isNameAndEquals("/TH"))) {
			auto cell = out.makeIndirectObject(QPDFObjectHandle::newDictionary());
			cell.replaceKey("/S", QPDFObjectHandle::newName(type.getName()));
			cell.replaceKey("/P", parent);
			if (!child.getKey("/A").isNull()) {
				cell.replaceKey("/A", CopyValue(out, copy.copied.source, child.getKey("/A")));
			}
			return cell;
		}
		return null;
	}
	const bool is_object = child.getKey("/Type").isNameAndEquals("/OBJR");
	auto own_page = child.getKey("/Pg");
	auto on_page = page_copy(own_page.isDictionary() ? own_page : page);
	auto result = QPDFObjectHandle::newDictionary();
	if (is_object) {
		auto object = child.getKey("/Obj");
		if (!object.isIndirect() || !copy.objects.count(object.getObjGen())) {
			return null;
		}
		result.replaceKey("/Type", QPDFObjectHandle::newName("/OBJR"));
		result.replaceKey("/Obj", CopyObject(out, copy.copied.source, object));
	} else {
		if (on_page.isNull() || !child.getKey("/MCID").isInteger()) {
			return null;
		}
		result.replaceKey("/Type", QPDFObjectHandle::newName("/MCR"));
		result.replaceKey("/MCID", QPDFObjectHandle::newInteger(child.getKey("/MCID").getIntValue()));
		auto stream = child.getKey("/Stm");
		if (stream.isStream()) {
			result.replaceKey("/Stm", CopyObject(out, copy.copied.source, stream));
		}
	}
	if (!on_page.isNull()) {
		result.replaceKey("/Pg", on_page);
	}
	return result;
}

QPDFObjectHandle TagAssembler::CopyElement(Copy &copy, QPDFObjectHandle element, QPDFObjectHandle parent, int depth) {
	if (depth > DEEPEST_ELEMENT || (element.isIndirect() && copy.elements.count(element.getObjGen()))) {
		return QPDFObjectHandle::newNull();
	}
	auto result = out.makeIndirectObject(QPDFObjectHandle::newDictionary());
	if (element.isIndirect()) {
		copy.elements.emplace(element.getObjGen(), result);
	}
	result.replaceKey("/Type", QPDFObjectHandle::newName("/StructElem"));
	result.replaceKey("/P", parent);
	const auto type = element.getKey("/S").getName();
	const auto role = copy.roles.find(type);
	result.replaceKey("/S", QPDFObjectHandle::newName(role == copy.roles.end() ? type : role->second));
	// Not /Ref and others that lead to elements elsewhere.
	for (auto key : {"/T", "/Lang", "/Alt", "/E", "/ActualText", "/A", "/C", "/R", "/NS", "/ID"}) {
		auto value = element.getKey(key);
		if (!value.isNull()) {
			result.replaceKey(key, CopyValue(out, copy.copied.source, value));
		}
	}
	if (element.getKey("/ID").isString()) {
		ids.emplace(element.getKey("/ID").getUTF8Value(), result);
	}
	auto page = element.getKey("/Pg");
	const auto on_page = copy.copied.copy_of.find(page.getObjGen());
	if (page.isIndirect() && on_page != copy.copied.copy_of.end()) {
		result.replaceKey("/Pg", on_page->second);
	}
	auto children = QPDFObjectHandle::newArray();
	for (auto &child : Items(element.getKey("/K"))) {
		auto child_copy = CopyChild(copy, child, page, result, type == "/TR", depth + 1);
		if (!child_copy.isNull()) {
			children.appendItem(child_copy);
		}
	}
	const int count = children.getArrayNItems();
	if (count > 0) {
		result.replaceKey("/K", count == 1 ? children.getArrayItem(0) : children);
	}
	return result;
}

// Gives a page, annotation or XObject the next number, and lists its elements under it.
void TagAssembler::Renumber(Copy &copy, QPDFObjectHandle original, QPDFObjectHandle copied) {
	auto element_copy = [&](QPDFObjectHandle element) {
		const auto found = copy.elements.find(element.getObjGen());
		return found == copy.elements.end() ? QPDFObjectHandle::newNull() : found->second;
	};
	for (auto key : {"/StructParents", "/StructParent"}) {
		auto number = DictOf(original).getKey(key);
		if (!number.isInteger()) {
			continue;
		}
		const auto found = copy.copied.source.tags.parent_tree.find(number.getIntValue());
		if (found == copy.copied.source.tags.parent_tree.end()) {
			DictOf(copied).removeKey(key);
			continue;
		}
		QPDFObjectHandle value;
		if (found->second.isArray()) {
			value = QPDFObjectHandle::newArray();
			for (auto &element : found->second.getArrayAsVector()) {
				value.appendItem(element_copy(element));
			}
			value = out.makeIndirectObject(value);
		} else {
			value = element_copy(found->second);
		}
		DictOf(copied).replaceKey(key, QPDFObjectHandle::newInteger(next_number));
		numbers.push_back(QPDFObjectHandle::newInteger(next_number));
		numbers.push_back(value);
		next_number++;
	}
}

void TagAssembler::Finish() {
	if (!root.isInitialized() || root.getKey("/K").getArrayNItems() == 0) {
		return;
	}
	auto parents = QPDFObjectHandle::newDictionary();
	parents.replaceKey("/Nums", QPDFObjectHandle::newArray(numbers));
	root.replaceKey("/ParentTree", out.makeIndirectObject(parents));
	root.replaceKey("/ParentTreeNextKey", QPDFObjectHandle::newInteger(next_number));
	if (!ids.empty()) {
		auto tree = QPDFNameTreeObjectHelper::newEmpty(out);
		for (auto &id : ids) {
			tree.insert(id.first, id.second);
		}
		root.replaceKey("/IDTree", tree.getObjectHandle());
	}
	auto catalog = out.getRoot();
	catalog.replaceKey("/StructTreeRoot", root);
	auto mark = QPDFObjectHandle::newDictionary();
	mark.replaceKey("/Marked", QPDFObjectHandle::newBool(all_tagged));
	catalog.replaceKey("/MarkInfo", mark);
}

} // namespace pdf_qpdf
