// Pages of one or more documents as a new document, with the bookmarks, links, labels, names, layers and
// attachments that belong to them. Form fields and tags are in files of their own.
#include "qpdf_assemble.hpp"
#include "pdf_interrupt.hpp"
#include "qpdf_guard.hpp"
#include "qpdf_internal.hpp"
#include "qpdf_ops.hpp"
#include "staged_file.hpp"

#include <qpdf/QPDFExc.hh>
#include <qpdf/QPDFNameTreeObjectHelper.hh>
#include <qpdf/QPDFPageDocumentHelper.hh>
#include <qpdf/QPDFPageLabelDocumentHelper.hh>
#include <qpdf/QPDFWriter.hh>
#include <qpdf/QPDFXRefEntry.hh>
#include <qpdf/QUtil.hh>

#include <algorithm>
#include <stdexcept>

namespace pdf_qpdf {

namespace {

constexpr int DEEPEST_BOOKMARK = 100;

// Everything around the pages is optional: when a damaged file has it broken, the pages are still worth having.
void WhenReadable(const std::function<void()> &read) {
	try {
		read();
	} catch (const std::exception &) {
		pdf_interrupt::Check(); // a cancelled query looks like damage
	}
}

QPDFObjectHandle Null() {
	return QPDFObjectHandle::newNull();
}

std::vector<QPDFObjectHandle> Items(QPDFObjectHandle array) {
	return array.isArray() ? array.getArrayAsVector() : std::vector<QPDFObjectHandle>();
}

void AppendAll(QPDFObjectHandle dict, const char *key, QPDFObjectHandle from) {
	auto merged = QPDFObjectHandle::newArray(Items(dict.getKey(key)));
	for (auto &item : Items(from.getKeyIfDict(key))) {
		merged.appendItem(item);
	}
	if (merged.getArrayNItems() > 0) {
		dict.replaceKey(key, merged);
	}
}

// Whether pages use the same list of fonts or pictures. Only then can a page carry those of others, and finding what
// it uses itself means reading its contents.
bool SharesResources(std::vector<QPDFPageObjectHelper> &pages) {
	QPDFObjGen::set seen;
	auto is_known = [&](QPDFObjectHandle dict) {
		return dict.isIndirect() && !seen.add(dict);
	};
	for (auto &page : pages) {
		auto resources = page.getAttribute("/Resources", false);
		if (is_known(resources) || is_known(resources.getKeyIfDict("/Font")) ||
		    is_known(resources.getKeyIfDict("/XObject"))) {
			return true;
		}
	}
	return false;
}

} // namespace

QPDFObjectHandle CopyValue(QPDF &out, SourceDocument &source, QPDFObjectHandle value) {
	if (value.isScalar()) {
		value.makeDirect();
		return value;
	}
	return CopyObject(out, source, value.isIndirect() ? value : source.doc.makeIndirectObject(value));
}

QPDFObjectHandle CopyObject(QPDF &out, SourceDocument &source, QPDFObjectHandle object) {
	source.CheckCopied(out, object);
	return out.copyForeignObject(object);
}

//===--------------------------------------------------------------------===//
// SourceDocument
//===--------------------------------------------------------------------===//

SourceDocument::SourceDocument(const std::string &path, const std::string &password, bool keep_open) : path(path) {
	(keep_open ? OpenQpdfFile : OpenQpdfFileOnDemand)(doc, path, password);
	pages = PagesOf(doc, path);
	for (size_t i = 0; i < pages.size(); i++) {
		page_index.emplace(pages[i].getObjectHandle().getObjGen(), static_cast<int>(i));
	}
	for (auto &entry : doc.getXRefTable()) {
		packs_objects = packs_objects || entry.second.getType() == 2;
	}
	WhenReadable([&]() { shares_resources = SharesResources(pages); });
	auto root = doc.getRoot();
	WhenReadable([&]() {
		// PDF 1.1 kept them in a dictionary, later versions in a name tree.
		auto old_style = root.getKey("/Dests");
		if (old_style.isDictionary()) {
			for (auto &name : old_style.getKeys()) {
				destinations.emplace(name.substr(1), Resolve(old_style.getKey(name)));
			}
		}
		auto tree = root.getKey("/Names").getKeyIfDict("/Dests");
		if (tree.isDictionary()) {
			std::map<std::string, PageTarget> named;
			for (auto &entry : QPDFNameTreeObjectHelper(tree, doc)) {
				named.emplace(entry.first, Resolve(entry.second));
			}
			named.merge(destinations);
			destinations.swap(named);
		}
	});
	WhenReadable([&]() { bookmarks = ReadBookmarks(root.getKey("/Outlines").getKeyIfDict("/First"), 0); });
	WhenReadable([&]() { tags.Read(doc); });
}

void SourceDocument::CheckCopied(QPDF &out, QPDFObjectHandle object) {
	if (copied_to != out.getUniqueId()) {
		copied_to = out.getUniqueId();
		copied.clear();
	}
	CheckNesting(object, copied, path);
}

PageTarget SourceDocument::Resolve(QPDFObjectHandle destination) const {
	PageTarget target;
	if (destination.isDictionary()) {
		destination = destination.getKey("/D");
	}
	if (destination.isString() || destination.isName()) {
		const auto found =
		    destinations.find(destination.isString() ? destination.getUTF8Value() : destination.getName().substr(1));
		return found == destinations.end() ? target : found->second;
	}
	auto parts = Items(destination);
	if (parts.empty()) {
		return target;
	}
	if (parts[0].isInteger()) {
		// Meant for other files, but some writers use page numbers within the file, and viewers follow them.
		const auto number = parts[0].getIntValue();
		target.page = number >= 0 && number < static_cast<long long>(pages.size()) ? static_cast<int>(number) : -1;
	} else {
		const auto found = page_index.find(parts[0].getObjGen());
		target.page = found == page_index.end() || !parts[0].isIndirect() ? -1 : found->second;
	}
	for (size_t i = 1; i < parts.size(); i++) {
		auto part = parts[i].isScalar() ? parts[i] : Null();
		part.makeDirect();
		target.view.push_back(part);
	}
	return target;
}

PageTarget SourceDocument::ResolveJump(QPDFObjectHandle item, bool &jumps) const {
	auto destination = item.getKeyIfDict("/Dest");
	auto action = item.getKeyIfDict("/A");
	if (destination.isNull() && action.getKeyIfDict("/S").isNameAndEquals("/GoTo")) {
		destination = action.getKey("/D");
	}
	jumps = !destination.isNull();
	return Resolve(destination);
}

std::vector<Bookmark> SourceDocument::ReadBookmarks(QPDFObjectHandle first, int depth) {
	std::vector<Bookmark> result;
	for (auto item = first; item.isDictionary() && seen_bookmarks.insert(item.getObjGen()).second;
	     item = item.getKey("/Next")) {
		Bookmark bookmark;
		bookmark.item = item;
		bool jumps;
		bookmark.target = ResolveJump(item, jumps);
		bookmark.action = jumps ? Null() : item.getKey("/A");
		if (depth < DEEPEST_BOOKMARK) {
			bookmark.children = ReadBookmarks(item.getKey("/First"), depth + 1);
		}
		result.push_back(std::move(bookmark));
	}
	return result;
}

void SourceDocument::DropUnusedResources(const std::vector<int> &page_numbers) {
	if (!shares_resources) {
		return;
	}
	for (int number : page_numbers) {
		auto &page = pages[number - 1];
		if (cleaned_pages.insert(page.getObjectHandle().getObjGen()).second) {
			WhenReadable([&]() {
				const ContentMemory content_memory(page);
				page.removeUnreferencedResources();
			});
		}
	}
}

//===--------------------------------------------------------------------===//
// DocumentAssembler
//===--------------------------------------------------------------------===//

DocumentAssembler::DocumentAssembler(bool with_attachments) : with_attachments(with_attachments), form(out), tags(out) {
	out.emptyPDF();
}

void DocumentAssembler::Add(SourceDocument &source, const std::vector<int> &page_numbers) {
	sources.push_back(&source);
	CopiedPages copied {source, {}, {}};
	if (std::set<int>(page_numbers.begin(), page_numbers.end()).size() == source.pages.size()) {
		copied.whole = true;
	} else {
		source.DropUnusedResources(page_numbers);
	}
	AddLabels(source, page_numbers);
	page_count += static_cast<int>(page_numbers.size());

	std::vector<CopiedPages::Page> repeats;
	for (int number : page_numbers) {
		auto original = source.pages[number - 1].getObjectHandle();
		auto &copy = copied.copy_of[original.getObjGen()];
		if (copy.isInitialized()) {
			auto repeated = copy.shallowCopy();
			// Tags can point to one place only.
			repeated.removeKey("/StructParents");
			repeated = out.makeIndirectObject(repeated);
			out.addPage(repeated, false);
			repeats.push_back({copy, repeated});
			continue;
		}
		// The article threads that these belong to are not copied. Each piece links to the next, through all pages.
		original.removeKey("/B");
		source.CheckCopied(out, original);
		out.addPage(original, false);
		copy = out.getAllPages().back();
		copied.pages.push_back({original, copy});
	}
	FixLinks(copied);
	form.Add(copied);
	for (auto &repeat : repeats) {
		form.Repeat(repeat.original, repeat.copy);
	}
	WhenReadable([&]() { tags.Add(copied); });
	WhenReadable([&]() { AddBookmarks(copied); });
	WhenReadable([&]() { AddNames(copied); });
	WhenReadable([&]() { AddLayers(copied); });
	WhenReadable([&]() { AddProperties(copied); });
}

// A destination in the new document. The page must be one of those that were copied.
QPDFObjectHandle DocumentAssembler::Destination(const CopiedPages &copied, const PageTarget &target) {
	auto destination = QPDFObjectHandle::newArray();
	destination.appendItem(copied.copy_of.at(copied.source.pages[target.page].getObjectHandle().getObjGen()));
	for (auto &part : target.view) {
		destination.appendItem(part);
	}
	return destination;
}

static bool IsKept(const CopiedPages &copied, const PageTarget &target) {
	return target.page >= 0 &&
	       copied.copy_of.count(copied.source.pages[target.page].getObjectHandle().getObjGen()) != 0;
}

static bool AnyKept(const CopiedPages &copied, const Bookmark &bookmark) {
	auto action = bookmark.action;
	return IsKept(copied, bookmark.target) || action.isDictionary() ||
	       std::any_of(bookmark.children.begin(), bookmark.children.end(),
	                   [&](const Bookmark &child) { return AnyKept(copied, child); });
}

// Links lead to pages directly, since two documents may use the same name for different places. A link to a page that
// was left out goes with it, and so does one that led nowhere before: viewers would follow it to the first page.
void DocumentAssembler::FixLinks(const CopiedPages &copied) {
	for (auto page : copied.pages) {
		auto originals = Items(page.original.getKey("/Annots"));
		auto copies = Items(page.copy.getKey("/Annots"));
		if (originals.empty() || originals.size() != copies.size()) {
			continue;
		}
		auto kept = QPDFObjectHandle::newArray();
		for (size_t i = 0; i < originals.size(); i++) {
			auto annotation = copies[i];
			bool jumps = false;
			const auto target = copied.source.ResolveJump(originals[i], jumps);
			if (!jumps || !annotation.isDictionary()) {
				kept.appendItem(annotation);
				continue;
			}
			const bool leads_nowhere = !IsKept(copied, target);
			if (leads_nowhere && annotation.getKey("/Subtype").isNameAndEquals("/Link")) {
				continue;
			}
			if (annotation.hasKey("/Dest")) {
				annotation.replaceKey("/Dest", leads_nowhere ? Null() : Destination(copied, target));
			} else if (leads_nowhere) {
				annotation.removeKey("/A");
			} else {
				auto action = annotation.getKey("/A").shallowCopy();
				action.removeKey("/SD"); // the same place, as a tag
				action.replaceKey("/D", Destination(copied, target));
				annotation.replaceKey("/A", action);
			}
			kept.appendItem(annotation);
		}
		if (kept.getArrayNItems() > 0) {
			page.copy.replaceKey("/Annots", kept);
		} else {
			page.copy.removeKey("/Annots");
		}
	}
}

// Copies the bookmarks that lead to a copied page, and those above them. Returns how many show below `parent`.
int DocumentAssembler::CopyBookmarks(const CopiedPages &copied, const std::vector<Bookmark> &bookmarks,
                                     QPDFObjectHandle parent, int depth) {
	int shown = 0;
	for (auto &bookmark : bookmarks) {
		if (!copied.whole && !AnyKept(copied, bookmark)) {
			continue;
		}
		auto original = bookmark.item, action = bookmark.action;
		auto item = out.makeIndirectObject(QPDFObjectHandle::newDictionary());
		const int below = CopyBookmarks(copied, bookmark.children, item, depth + 1);
		if (IsKept(copied, bookmark.target)) {
			item.replaceKey("/Dest", Destination(copied, bookmark.target));
		} else if (action.isDictionary()) {
			item.replaceKey("/A", CopyValue(out, copied.source, action));
		} else if (bookmark.target.page >= 0 && below > 0) {
			// The page of a chapter heading is gone, but not all of the chapter.
			item.replaceKey("/Dest", item.getKey("/First").getKey("/Dest"));
		}
		for (auto key : {"/Title", "/C", "/F"}) {
			auto value = original.getKey(key);
			if (!value.isNull()) {
				item.replaceKey(key, CopyValue(out, copied.source, value));
			}
		}
		auto count = original.getKey("/Count");
		const bool closed = count.isInteger() && count.getIntValue() < 0;
		if (below > 0) {
			item.replaceKey("/Count", QPDFObjectHandle::newInteger(closed ? -below : below));
		}
		item.replaceKey("/Parent", parent);
		auto last = parent.getKey("/Last");
		if (last.isNull()) {
			parent.replaceKey("/First", item);
		} else {
			last.replaceKey("/Next", item);
			item.replaceKey("/Prev", last);
		}
		parent.replaceKey("/Last", item);
		shown += 1 + (closed ? 0 : below);
	}
	return shown;
}

void DocumentAssembler::AddBookmarks(const CopiedPages &copied) {
	if (!outline.isInitialized()) {
		outline = out.makeIndirectObject(QPDFObjectHandle::newDictionary());
		outline.replaceKey("/Type", QPDFObjectHandle::newName("/Outlines"));
		outline.replaceKey("/Count", QPDFObjectHandle::newInteger(0));
	}
	const int shown = CopyBookmarks(copied, copied.source.bookmarks, outline, 0);
	outline.replaceKey("/Count", QPDFObjectHandle::newInteger(outline.getKey("/Count").getIntValue() + shown));
	if (outline.hasKey("/First")) {
		out.getRoot().replaceKey("/Outlines", outline);
	}
}

void DocumentAssembler::AddLabels(SourceDocument &source, const std::vector<int> &page_numbers) {
	QPDFPageLabelDocumentHelper reader(source.doc);
	int position = page_count;
	for (int number : page_numbers) {
		bool labeled = false;
		WhenReadable([&]() {
			if (!reader.getLabelForPage(number - 1).isNull()) {
				reader.getLabelsForPageRange(number - 1, number - 1, position, labels);
				labeled = any_labels = true;
			}
		});
		if (!labeled) {
			// What viewers show for a page without a label.
			labels.push_back(QPDFObjectHandle::newInteger(position));
			labels.push_back(QPDFObjectHandle::parse("<< /S /D /St " + std::to_string(position + 1) + " >>"));
		}
		position++;
	}
}

void DocumentAssembler::AddNames(const CopiedPages &copied) {
	auto &source = copied.source;
	auto root = out.getRoot();
	auto tree = [&](const char *key) {
		auto names = root.getKey("/Names");
		if (!names.isDictionary()) {
			names = root.replaceKeyAndGetNew("/Names", out.makeIndirectObject(QPDFObjectHandle::newDictionary()));
		}
		if (!names.getKey(key).isDictionary()) {
			names.replaceKey(key, QPDFNameTreeObjectHelper::newEmpty(out).getObjectHandle());
		}
		return QPDFNameTreeObjectHelper(names.getKey(key), out);
	};

	// The first document keeps its names; links inside the others do not need theirs.
	for (auto &destination : source.destinations) {
		if (IsKept(copied, destination.second)) {
			auto names = tree("/Dests");
			if (!names.hasName(destination.first)) {
				names.insert(destination.first, Destination(copied, destination.second));
			}
		}
	}

	auto source_root = source.doc.getRoot();
	auto append_all = [&](const char *key) {
		auto original = source_root.getKey("/Names").getKeyIfDict(key);
		if (!original.isDictionary()) {
			return;
		}
		for (auto &entry : QPDFNameTreeObjectHelper(original, source.doc)) {
			auto names = tree(key);
			auto name = entry.first;
			for (int suffix = 1; names.hasName(name); suffix++) {
				name = entry.first + "+" + std::to_string(suffix);
			}
			names.insert(name, CopyValue(out, source, entry.second));
		}
	};
	append_all("/JavaScript");
	if (with_attachments) {
		append_all("/EmbeddedFiles");
		auto associated = source_root.getKey("/AF");
		if (associated.isArray()) {
			AppendAll(root, "/AF", QPDFObjectHandle::newDictionary({{"/AF", CopyValue(out, source, associated)}}));
		}
	}
}

// Without the list of layers, viewers show those that are switched off.
void DocumentAssembler::AddLayers(const CopiedPages &copied) {
	auto original = copied.source.doc.getRoot().getKey("/OCProperties");
	if (!original.isDictionary()) {
		return;
	}
	auto root = out.getRoot();
	auto added = CopyValue(out, copied.source, original);
	auto layers = root.getKey("/OCProperties");
	if (!layers.isDictionary()) {
		root.replaceKey("/OCProperties", added);
		return;
	}
	// Says which layers are off instead of which are on, so that two lists can be joined.
	auto list_hidden = [](QPDFObjectHandle properties) {
		auto config = properties.getKey("/D");
		if (!config.isDictionary()) {
			config = properties.replaceKeyAndGetNew("/D", QPDFObjectHandle::newDictionary());
		}
		if (config.getKey("/BaseState").isNameAndEquals("/OFF")) {
			std::set<QPDFObjGen> shown;
			for (auto &layer : Items(config.getKey("/ON"))) {
				shown.insert(layer.getObjGen());
			}
			auto hidden = QPDFObjectHandle::newArray();
			for (auto &layer : Items(properties.getKey("/OCGs"))) {
				if (!shown.count(layer.getObjGen())) {
					hidden.appendItem(layer);
				}
			}
			config.replaceKey("/OFF", hidden);
		}
		config.removeKey("/BaseState");
		config.removeKey("/ON");
		return config;
	};
	auto config = list_hidden(layers), added_config = list_hidden(added);
	AppendAll(layers, "/OCGs", added);
	for (auto key : {"/OFF", "/Order", "/AS", "/RBGroups", "/Locked"}) {
		AppendAll(config, key, added_config);
	}
	layers.removeKey("/Configs");
}

// What describes a document as a whole comes from the first one.
void DocumentAssembler::AddProperties(const CopiedPages &copied) {
	auto root = out.getRoot();
	if (sources.size() > 1) {
		// These make promises, such as conformance to PDF/A, that only one of the documents made.
		root.removeKey("/Metadata");
		root.removeKey("/OutputIntents");
		return;
	}
	auto &source = copied.source;
	auto info = source.doc.getTrailer().getKey("/Info");
	if (info.isDictionary()) {
		out.getTrailer().replaceKey("/Info", CopyValue(out, source, info));
	}
	auto source_root = source.doc.getRoot();
	for (auto key :
	     {"/Lang", "/ViewerPreferences", "/PageLayout", "/PageMode", "/URI", "/Metadata", "/OutputIntents"}) {
		auto value = source_root.getKey(key);
		if (!value.isNull()) {
			root.replaceKey(key, CopyValue(out, source, value));
		}
	}
	auto open = source_root.getKey("/OpenAction");
	const bool is_action = open.isDictionary() && !open.getKey("/S").isNameAndEquals("/GoTo");
	const auto target = source.Resolve(open);
	if (is_action) {
		root.replaceKey("/OpenAction", CopyValue(out, source, open));
	} else if (IsKept(copied, target)) {
		root.replaceKey("/OpenAction", Destination(copied, target));
	}
}

void DocumentAssembler::Write(const std::string &output) {
	WhenReadable([&]() { tags.Finish(); });
	if (any_labels) {
		auto tree = QPDFObjectHandle::newDictionary();
		tree.replaceKey("/Nums", QPDFObjectHandle::newArray(labels));
		out.getRoot().replaceKey("/PageLabels", tree);
	}
	QPDFWriter writer(out, output.c_str());
	writer.setNewlineBeforeEndstream(true);
	bool encrypted = false;
	for (auto *source : sources) {
		if (source->doc.isEncrypted() && !encrypted) {
			writer.copyEncryptionParameters(source->doc);
			encrypted = true;
		}
		writer.setMinimumPDFVersion(source->doc.getVersionAsPDFVersion());
		if (source->packs_objects) {
			writer.setObjectStreamMode(qpdf_o_generate);
		}
	}
	WriteOutput(writer);
}

//===--------------------------------------------------------------------===//
// Operations
//===--------------------------------------------------------------------===//

static std::vector<int> AllPages(const SourceDocument &source) {
	std::vector<int> numbers;
	for (size_t i = 1; i <= source.pages.size(); i++) {
		numbers.push_back(static_cast<int>(i));
	}
	return numbers;
}

void Merge(const std::vector<std::string> &inputs, const std::string &output, const std::string &password) {
	// The output reads streams from its sources while it is written.
	std::vector<std::unique_ptr<SourceDocument>> sources;
	DocumentAssembler merged;
	// A process may have only a few hundred files open at once.
	const bool keep_open = inputs.size() <= 100;
	for (auto &path : inputs) {
		pdf_interrupt::Check();
		sources.push_back(std::make_unique<SourceDocument>(path, password, keep_open));
		merged.Add(*sources.back(), AllPages(*sources.back()));
	}
	merged.Write(output);
}

void Pages(const std::string &input, const std::string &output, const std::string &ranges,
           const std::string &password) {
	SourceDocument source(input, password);
	DocumentAssembler subset;
	// qpdf's own CLI range grammar; throws with a descriptive message on malformed / out-of-range specs.
	subset.Add(source, QUtil::parse_numrange(ranges.c_str(), static_cast<int>(source.pages.size())));
	subset.Write(output);
}

// Each part is staged beside its destination so failed writes do not
// truncate existing files or a source reached through an alias.
static std::string WritePart(SourceDocument &source, int first, int last, const std::string &path_start, size_t number,
                             size_t count) {
	auto digits = std::to_string(number);
	pdf_interrupt::Check();
	digits.insert(0, std::to_string(count).size() - digits.size(), '0');
	const auto path = path_start + digits + ".pdf";
	std::vector<int> page_numbers;
	for (int page = first; page <= last; page++) {
		page_numbers.push_back(page);
	}
	DocumentAssembler part(false);
	part.Add(source, page_numbers);
	pdf_files::StagedFile staged(path);
	part.Write(staged.TempPath());
	staged.Commit();
	return path;
}

void Split(const std::string &input, const std::string &output_dir, const std::string &stem,
           const std::string &password, std::vector<std::pair<int, std::string>> &emitted) {
	SourceDocument source(input, password);
	const auto page_count = static_cast<int>(source.pages.size());
	for (int page = 1; page <= page_count; page++) {
		emitted.emplace_back(page, WritePart(source, page, page, output_dir + "/" + stem + "_p",
		                                     static_cast<size_t>(page), source.pages.size()));
	}
}

void SplitRanges(const std::string &input, const std::string &output_dir, const std::string &stem,
                 const std::vector<std::pair<int, int>> &ranges, const std::string &password,
                 std::vector<std::string> &emitted) {
	SourceDocument source(input, password);
	const auto page_count = static_cast<int>(source.pages.size());
	for (auto &range : ranges) {
		if (range.first < 1 || range.second > page_count || range.first > range.second) {
			throw std::runtime_error("SplitRanges: invalid page range [" + std::to_string(range.first) + "," +
			                         std::to_string(range.second) + "] for a " + std::to_string(page_count) +
			                         "-page document");
		}
		emitted.push_back(WritePart(source, range.first, range.second, output_dir + "/" + stem + "_doc",
		                            emitted.size() + 1, ranges.size()));
	}
}

} // namespace pdf_qpdf
