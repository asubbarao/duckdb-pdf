// What a redaction leaves of a document besides the pages' contents (C++17 TU, no duckdb headers).
//
// The words under a box can be in many other places: the value of a form field, the comment on a marked passage, the
// title of a bookmark, a tag for screen readers, the list of pictures that all pages share. Everything here goes by
// lists of what may stay. Objects that must go are also replaced by null, so that no forgotten reference to one can
// carry it into the output.
#include "qpdf_redact_rest.hpp"
#include "pdf_interrupt.hpp"
#include "qpdf_internal.hpp"

#include <qpdf/Pl_QPDFTokenizer.hh>
#include <qpdf/Pl_String.hh>
#include <qpdf/QPDFNameTreeObjectHelper.hh>
#include <qpdf/QPDFNumberTreeObjectHelper.hh>
#include <qpdf/QPDFPageDocumentHelper.hh>

#include <algorithm>
#include <cmath>
#include <utility>

namespace pdf_qpdf {

void KeepOnly(QPDFObjectHandle dict, const std::set<std::string> &keys) {
	for (const auto &key : dict.getKeys()) {
		if (keys.count(key) == 0) {
			dict.removeKey(key);
		}
	}
}

namespace {

std::vector<QPDFObjectHandle> Items(QPDFObjectHandle value) {
	if (value.isArray()) {
		return value.getArrayAsVector();
	}
	return value.isNull() ? std::vector<QPDFObjectHandle>() : std::vector<QPDFObjectHandle> {value};
}

bool IsOneOf(QPDFObjectHandle name, const std::set<std::string> &names) {
	return name.isName() && names.count(name.getName()) != 0;
}

void Erase(QPDF &doc, QPDFObjectHandle object) {
	if (object.isIndirect()) {
		doc.replaceObject(object.getObjGen(), QPDFObjectHandle::newNull());
	}
}

//===--------------------------------------------------------------------===//
// Annotations (links, comments, widgets of form fields) and form fields
//===--------------------------------------------------------------------===//

// The area of an annotation: its rectangle and, for links and marked text, the passages. False when it has none.
bool AreaOf(QPDFObjectHandle annotation, QPDFObjectHandle::Rectangle &area) {
	auto rect = annotation.getKey("/Rect");
	if (!rect.isRectangle()) {
		return false;
	}
	area = rect.getArrayAsRectangle(); // with its corners in order
	const auto corners = Items(annotation.getKey("/QuadPoints"));
	for (size_t i = 0; i + 1 < corners.size(); i += 2) {
		if (!corners[i].isNumber() || !corners[i + 1].isNumber()) {
			return false;
		}
		const double x = corners[i].getNumericValue(), y = corners[i + 1].getNumericValue();
		area.llx = std::min(area.llx, x);
		area.urx = std::max(area.urx, x);
		area.lly = std::min(area.lly, y);
		area.ury = std::max(area.ury, y);
	}
	return true;
}

bool Touches(const std::vector<RedactBar> &bars, const QPDFObjectHandle::Rectangle &area) {
	return std::any_of(bars.begin(), bars.end(), [&](const RedactBar &bar) {
		return bar.x < area.urx && bar.x + bar.w > area.llx && bar.y < area.ury && bar.y + bar.h > area.lly;
	});
}

bool IsWidget(QPDFObjectHandle annotation) {
	return annotation.getKey("/Subtype").isNameAndEquals("/Widget");
}

// Whether viewers do not show it, so that no one would notice what it holds.
bool IsHidden(QPDFObjectHandle annotation, const QPDFObjectHandle::Rectangle &area) {
	// Replies to a comment are marked as hidden, and read in the thread of the comment.
	if (annotation.hasKey("/IRT")) {
		return false;
	}
	constexpr long long HIDDEN = 2, NO_VIEW = 32;
	auto flags = annotation.getKey("/F");
	return (flags.isInteger() && (flags.getIntValue() & (HIDDEN | NO_VIEW)) != 0) || area.urx <= area.llx ||
	       area.ury <= area.lly;
}

std::string LinkOf(QPDFObjectHandle annotation) {
	auto uri = annotation.getKey("/A").getKeyIfDict("/URI");
	return uri.isString() ? uri.getStringValue() : std::string();
}

// The names from the topmost group down to `node`, joined with dots.
std::string FullName(QPDFObjectHandle node) {
	std::string name;
	for (auto &part : Ancestry(node)) {
		if (part.getKey("/T").isString()) {
			name = part.getKey("/T").getUTF8Value() + (name.empty() ? "" : "." + name);
		}
	}
	return name;
}

// The highest node that says something about the value of this widget. All below it can show that value.
QPDFObjectHandle ValueOwner(QPDFObjectHandle widget) {
	auto owner = widget;
	for (auto &node : Ancestry(widget)) {
		for (auto key : {"/FT", "/V", "/DV"}) {
			if (node.hasKey(key)) {
				owner = node;
			}
		}
	}
	return owner;
}

class AnnotationFilter {
public:
	AnnotationFilter(SourceDocument &source, const std::vector<RebuiltPage> &pages) : source(source), pages(pages) {
	}

	// Leaves the annotations that may stay, and the form with only their fields.
	void Run() {
		on_page.resize(pages.size());
		for (size_t i = 0; i < pages.size(); i++) {
			ReadPage(i);
		}
		TakeWholeFields();
		TakeFollowers();
		for (size_t i = 0; i < pages.size(); i++) {
			WritePage(i);
		}
		WriteForm();
	}

	// The annotations that stay.
	QPDFObjGen::set kept;

private:
	struct Annotation {
		QPDFObjectHandle object;
		bool stays = true;
	};
	SourceDocument &source;
	const std::vector<RebuiltPage> &pages;
	std::vector<std::vector<Annotation>> on_page;
	std::vector<QPDFObjectHandle> secret_fields; // those that show their value on a redacted place
	QPDFObjGen::set gone;

	void ReadPage(size_t number) {
		pdf_interrupt::Check();
		const auto &page = pages[number];
		// Media and attached files hold more than anyone can check here.
		static const std::set<std::string> UNCHECKED = {"/FileAttachment", "/RichMedia", "/Screen",
		                                                "/Movie",          "/Sound",     "/3D"};
		std::set<std::string> removed_links;
		auto &annotations = on_page[number];
		for (auto &object : Items(source.pages[number].getObjectHandle().getKey("/Annots"))) {
			if (!object.isDictionary()) {
				continue;
			}
			Annotation annotation {object};
			const bool is_popup = object.getKey("/Subtype").isNameAndEquals("/Popup");
			QPDFObjectHandle::Rectangle area;
			const bool has_area = AreaOf(object, area);
			const bool is_secret = page.redacted && !is_popup &&
			                       (page.method == RedactMethod::IMAGE || !has_area || Touches(page.bars, area));
			if (is_secret && IsWidget(object)) {
				secret_fields.push_back(ValueOwner(object));
			}
			if (is_secret && !LinkOf(object).empty()) {
				removed_links.insert(LinkOf(object));
			}
			annotation.stays = !is_secret && !IsOneOf(object.getKey("/Subtype"), UNCHECKED) &&
			                   (is_popup || (has_area && !IsHidden(object, area))) &&
			                   (object.isIndirect() || !IsWidget(object));
			annotations.push_back(annotation);
		}
		// A link over two lines is often two links.
		for (auto &annotation : annotations) {
			annotation.stays = annotation.stays && removed_links.count(LinkOf(annotation.object)) == 0;
		}
	}

	// A field has one value, whatever number of widgets show it, and so have fields of the same name.
	void TakeWholeFields() {
		QPDFObjGen::set owners;
		std::set<std::string> names;
		for (auto &field : secret_fields) {
			owners.add(field);
			names.insert(FullName(field));
		}
		names.erase("");
		auto is_secret = [&](QPDFObjectHandle widget) {
			auto name = FullName(widget);
			for (auto &node : Ancestry(widget)) {
				if (owners.count(node.getObjGen())) {
					return true;
				}
			}
			for (auto end = name.size(); end != std::string::npos && end > 0; end = name.rfind('.', end - 1)) {
				if (names.count(name.substr(0, end))) {
					return true;
				}
			}
			return false;
		};
		for (auto &annotations : on_page) {
			for (auto &annotation : annotations) {
				if (IsWidget(annotation.object) && annotation.stays && is_secret(annotation.object)) {
					annotation.stays = false;
				}
			}
		}
	}

	// Windows and answers go with the comment that they belong to.
	void TakeFollowers() {
		for (bool changed = true; changed;) {
			changed = false;
			for (auto &annotations : on_page) {
				QPDFObjGen::set staying;
				for (auto &annotation : annotations) {
					if (annotation.stays && annotation.object.isIndirect()) {
						staying.add(annotation.object);
					}
				}
				for (auto &annotation : annotations) {
					const bool is_popup = annotation.object.getKey("/Subtype").isNameAndEquals("/Popup");
					for (auto key : {"/Parent", "/IRT"}) {
						const bool follows = std::string(key) == "/IRT" ? annotation.object.hasKey(key) : is_popup;
						if (annotation.stays && follows && !staying.count(annotation.object.getKey(key).getObjGen())) {
							annotation.stays = false;
							changed = true;
						}
					}
				}
			}
		}
		// An annotation can be on the lists of two pages.
		for (auto &annotations : on_page) {
			for (auto &annotation : annotations) {
				if (!annotation.stays && annotation.object.isIndirect()) {
					gone.add(annotation.object);
				}
			}
		}
	}

	// Links lead to pages directly, since the names of places are often taken from headings.
	QPDFObjectHandle Destination(const PageTarget &target) {
		auto destination = QPDFObjectHandle::newArray();
		destination.appendItem(source.pages[target.page].getObjectHandle());
		if (pages[target.page].redacted && pages[target.page].method == RedactMethod::IMAGE) {
			destination.appendItem(QPDFObjectHandle::newName("/Fit")); // its corner may have moved
			return destination;
		}
		for (auto &part : target.view) {
			destination.appendItem(part);
		}
		return destination;
	}

	// Leaves only what the annotation says and shows itself. False when nothing remains of a link.
	bool Clean(QPDFObjectHandle annotation) {
		bool jumps = false;
		const auto target = source.ResolveJump(annotation, jumps);
		auto action = annotation.getKey("/A");
		for (auto key : {"/A", "/PA", "/AA", "/Dest", "/AF", "/PieceInfo", "/Metadata"}) {
			annotation.removeKey(key);
		}
		if (jumps && target.page >= 0) {
			annotation.replaceKey("/Dest", Destination(target));
			if (IsWidget(annotation)) { // these have no /Dest
				auto jump = QPDFObjectHandle::parse("<< /S /GoTo >>");
				jump.replaceKey("/D", annotation.getKey("/Dest"));
				annotation.removeKey("/Dest");
				annotation.replaceKey("/A", jump);
			}
		} else if (!jumps && IsOneOf(action.getKeyIfDict("/S"), {"/URI", "/GoToR", "/Named"})) {
			action = action.shallowCopy();
			KeepOnly(action, {"/S", "/URI", "/IsMap", "/F", "/D", "/N", "/NewWindow"});
			annotation.replaceKey("/A", action);
		} else if (annotation.getKey("/Subtype").isNameAndEquals("/Link")) {
			return false;
		}
		auto popup = annotation.getKey("/Popup");
		if (!popup.isNull() && !kept.count(popup.getObjGen())) {
			annotation.removeKey("/Popup");
		}
		return !IsWidget(annotation) || !IsSigned(annotation) || BecomesStamp(annotation);
	}

	void WritePage(size_t number) {
		auto page = source.pages[number].getObjectHandle();
		for (auto &annotation : on_page[number]) {
			annotation.stays = annotation.stays && !gone.count(annotation.object.getObjGen());
			if (annotation.stays && annotation.object.isIndirect()) {
				kept.add(annotation.object);
			}
		}
		auto list = QPDFObjectHandle::newArray();
		for (auto &annotation : on_page[number]) {
			if (annotation.stays && Clean(annotation.object)) {
				if (annotation.object.hasKey("/P")) {
					annotation.object.replaceKey("/P", page);
				}
				list.appendItem(annotation.object);
			} else {
				kept.erase(annotation.object.getObjGen());
				gone.add(annotation.object);
			}
		}
		if (list.getArrayNItems() > 0) {
			page.replaceKey("/Annots", list);
		} else {
			page.removeKey("/Annots");
		}
	}

	void WriteForm() {
		// The fields of the widgets that stay, and the groups above them.
		QPDFObjGen::set alive;
		for (auto &annotations : on_page) {
			for (auto &annotation : annotations) {
				if (kept.count(annotation.object.getObjGen()) && IsWidget(annotation.object)) {
					for (auto &node : Ancestry(annotation.object)) {
						alive.add(node);
					}
				}
			}
		}
		auto root = source.doc.getRoot();
		auto form = root.getKey("/AcroForm");
		const auto roots = Items(form.getKeyIfDict("/Fields"));
		std::vector<QPDFObjectHandle> nodes = secret_fields;
		for (auto &field : roots) {
			ForEachField(field, [&](QPDFObjectHandle node) { nodes.push_back(node); });
		}
		auto only_alive = [&](const std::vector<QPDFObjectHandle> &fields) {
			auto result = QPDFObjectHandle::newArray();
			for (auto &field : fields) {
				if (field.isIndirect() && alive.count(field.getObjGen())) {
					result.appendItem(field);
				}
			}
			return result;
		};
		for (auto &node : nodes) {
			if (!node.isDictionary()) {
				continue;
			}
			if (!alive.count(node.getObjGen())) {
				// A signature that became a stamp is no field any more, but still on its page.
				if (!kept.count(node.getObjGen())) {
					gone.add(node);
				}
				continue;
			}
			for (auto key : {"/AA", "/AF", "/PieceInfo", "/Metadata"}) {
				node.removeKey(key);
			}
			if (node.getKey("/Kids").isArray()) {
				node.replaceKey("/Kids", only_alive(node.getKey("/Kids").getArrayAsVector()));
			}
		}
		auto fields = only_alive(roots);
		root.removeKey("/AcroForm");
		if (fields.getArrayNItems() > 0) {
			auto clean = QPDFObjectHandle::newDictionary();
			clean.replaceKey("/Fields", fields);
			for (auto key : {"/DA", "/Q", "/NeedAppearances"}) {
				if (form.hasKey(key)) {
					clean.replaceKey(key, form.getKey(key));
				}
			}
			clean.replaceKey("/DR", FormFonts(form.getKey("/DR")));
			root.replaceKey("/AcroForm", source.doc.makeIndirectObject(clean));
		}
		for (auto &annotations : on_page) {
			for (auto &annotation : annotations) {
				if (gone.count(annotation.object.getObjGen())) {
					Erase(source.doc, annotation.object);
				}
			}
		}
		for (auto &node : nodes) {
			if (gone.count(node.getObjGen())) {
				Erase(source.doc, node);
			}
		}
	}

	static QPDFObjectHandle FormFonts(QPDFObjectHandle resources) {
		auto fonts = QPDFObjectHandle::newDictionary();
		auto original = resources.getKeyIfDict("/Font");
		if (original.isDictionary()) {
			for (auto &font : original.getDictAsMap()) {
				// The letters of a Type 3 font are drawings of any kind.
				if (font.second.isDictionary() && !font.second.getKey("/Subtype").isNameAndEquals("/Type3")) {
					fonts.replaceKey(font.first, font.second);
				}
			}
		}
		auto result = QPDFObjectHandle::newDictionary();
		result.replaceKey("/Font", fonts);
		auto encodings = resources.getKeyIfDict("/Encoding");
		if (encodings.isDictionary()) {
			result.replaceKey("/Encoding", encodings);
		}
		return result;
	}
};

//===--------------------------------------------------------------------===//
// Resources: pages often share one list of their pictures and forms
//===--------------------------------------------------------------------===//

class NameCollector : public QPDFObjectHandle::TokenFilter {
public:
	void handleToken(QPDFTokenizer::Token const &token) override {
		if (token.getType() == QPDFTokenizer::tt_name) {
			names.insert(token.getValue());
		}
	}
	std::set<std::string> names;
};

// Goes through everything that is drawn, and leaves in each list of resources only what is used from there.
class ResourceFilter {
public:
	explicit ResourceFilter(SourceDocument &source) : source(source) {
	}

	void Run() {
		for (auto &helper : source.pages) {
			auto page = helper.getObjectHandle();
			const auto resources = ResourcesOf(page);
			Read(Items(page.getKey("/Contents")), resources);
			for (auto &annotation : Items(page.getKey("/Annots"))) {
				std::vector<QPDFObjectHandle> looks = {annotation.getKey("/AP")};
				for (size_t i = 0; i < looks.size(); i++) { // one for each state, or a dictionary of them
					if (looks[i].isStream()) {
						Draw(looks[i], resources);
					} else if (looks[i].isDictionary() && looks.size() < 1000) {
						for (auto &look : looks[i].getDictAsMap()) {
							looks.push_back(look.second);
						}
					}
				}
			}
			while (!pending.empty()) {
				pdf_interrupt::Check();
				auto next = pending.back();
				pending.pop_back();
				auto own = ResourcesOf(next.first.getDict());
				Read({next.first}, own.isDictionary() ? own : next.second);
			}
		}
		for (auto &entry : lists) {
			Trim(entry.second.resources, entry.second.used);
		}
	}

	// The forms and pictures that are drawn anywhere.
	QPDFObjGen::set drawn;

private:
	struct List {
		QPDFObjectHandle resources;
		std::set<std::string> used;
	};
	SourceDocument &source;
	std::map<QPDFObjGen, List> lists;
	std::vector<std::pair<QPDFObjectHandle, QPDFObjectHandle>> pending; // streams, and the resources around them
	std::set<std::pair<QPDFObjGen, QPDFObjGen>> seen;

	// The list of a page, form or font, as an object of its own, by which it is known to all who use it.
	QPDFObjectHandle ResourcesOf(QPDFObjectHandle dict) {
		auto resources = dict.getKey("/Resources");
		if (resources.isDictionary() && !resources.isIndirect()) {
			resources = dict.replaceKeyAndGetNew("/Resources", source.doc.makeIndirectObject(resources));
		}
		return resources;
	}

	static std::string Content(const std::vector<QPDFObjectHandle> &streams) {
		std::string content;
		for (auto stream : streams) {
			if (stream.isStream()) {
				Pl_String collector("content", nullptr, content);
				try {
					// Of a damaged stream, viewers draw what comes before the damage.
					stream.pipeStreamData(&collector, 0, qpdf_dl_specialized, true);
				} catch (const std::exception &) {
					pdf_interrupt::Check();
				}
				content += '\n';
			}
		}
		return content;
	}

	void Draw(QPDFObjectHandle stream, QPDFObjectHandle resources) {
		if (!stream.isStream()) {
			return;
		}
		auto dict = stream.getDict();
		for (auto key : {"/PieceInfo", "/Metadata", "/AF", "/OPI", "/Alternates"}) {
			dict.removeKey(key);
		}
		drawn.add(stream);
		if (dict.getKey("/Subtype").isNameAndEquals("/Image")) {
			return;
		}
		// A form without a list of its own uses that of the page.
		const auto around = dict.getKey("/Resources").isDictionary() ? QPDFObjGen() : resources.getObjGen();
		if (seen.insert({stream.getObjGen(), around}).second) {
			pending.emplace_back(stream, resources);
		}
	}

	void DrawFont(QPDFObjectHandle font, QPDFObjectHandle resources) {
		if (font.getKeyIfDict("/Subtype").isNameAndEquals("/Type3")) {
			auto own = ResourcesOf(font);
			auto glyphs = font.getKey("/CharProcs");
			if (glyphs.isDictionary()) {
				for (auto &glyph : glyphs.getDictAsMap()) {
					Draw(glyph.second, own.isDictionary() ? own : resources);
				}
			}
		}
	}

	void Read(const std::vector<QPDFObjectHandle> &streams, QPDFObjectHandle resources) {
		if (!resources.isDictionary()) {
			return;
		}
		NameCollector collector;
		Pl_QPDFTokenizer tokenizer("names", &collector);
		tokenizer.writeString(Content(streams));
		tokenizer.finish();
		auto &list = lists[resources.getObjGen()];
		list.resources = resources;
		list.used.insert(collector.names.begin(), collector.names.end());

		auto used = [&](const char *category) {
			std::vector<QPDFObjectHandle> found;
			auto entries = resources.getKey(category);
			for (auto &name : collector.names) {
				if (entries.isDictionary() && entries.hasKey(name)) {
					found.push_back(entries.getKey(name));
				}
			}
			return found;
		};
		for (auto category : {"/XObject", "/Pattern"}) {
			for (auto &object : used(category)) {
				Draw(object, resources);
			}
		}
		for (auto &font : used("/Font")) {
			DrawFont(font, resources);
		}
		for (auto &state : used("/ExtGState")) {
			Draw(state.getKeyIfDict("/SMask").getKeyIfDict("/G"), resources);
			const auto font = Items(state.getKeyIfDict("/Font"));
			if (!font.empty()) {
				DrawFont(font[0], resources);
			}
		}
	}

	static void Trim(QPDFObjectHandle resources, const std::set<std::string> &used) {
		// The last three hold numbers, and names of colors.
		KeepOnly(resources,
		         {"/XObject", "/ExtGState", "/Pattern", "/Properties", "/Font", "/ColorSpace", "/Shading", "/ProcSet"});
		for (auto category : {"/XObject", "/ExtGState", "/Pattern", "/Properties", "/Font"}) {
			auto entries = resources.getKey(category);
			if (!entries.isDictionary()) {
				resources.removeKey(category);
				continue;
			}
			entries = entries.shallowCopy();
			KeepOnly(entries, used);
			resources.replaceKey(category, entries);
		}
	}
};

//===--------------------------------------------------------------------===//
// Tags: the tree of headings, paragraphs and tables that screen readers use
//===--------------------------------------------------------------------===//

// Keeps the elements that have content which stays. Those with content on a redacted page, and all above them, lose
// what is written in them.
void FilterTags(SourceDocument &source, const std::vector<RebuiltPage> &pages, const QPDFObjGen::set &annotations,
                const QPDFObjGen::set &drawn) {
	auto &doc = source.doc;
	auto &elements = source.tags.elements;
	auto root = doc.getRoot().getKey("/StructTreeRoot");
	if (elements.empty() || !root.isIndirect()) {
		throw std::runtime_error("no tags");
	}
	enum class Place { UNKNOWN, UNTOUCHED, TEXT, IMAGE };
	std::map<QPDFObjGen, Place> places;
	for (size_t i = 0; i < pages.size(); i++) {
		places[source.pages[i].getObjectHandle().getObjGen()] = !pages[i].redacted ? Place::UNTOUCHED
		                                                        : pages[i].method == RedactMethod::TEXT ? Place::TEXT
		                                                                                                : Place::IMAGE;
	}
	auto place_of = [&](QPDFObjectHandle page) {
		const auto found = places.find(page.getObjGen());
		return found == places.end() ? Place::UNKNOWN : found->second;
	};

	// Whether a piece of content, which is not an element itself, stays in this element.
	auto stays_in = [&](QPDFObjectHandle element, QPDFObjectHandle piece, Place &place) {
		auto page = element.getKey("/Pg");
		bool exists = piece.isInteger();
		if (piece.isDictionary()) {
			page = piece.hasKey("/Pg") ? piece.getKey("/Pg") : page;
			auto object = piece.hasKey("/Obj") ? piece.getKey("/Obj") : piece.getKey("/Stm");
			exists = object.isNull() || annotations.count(object.getObjGen()) || drawn.count(object.getObjGen());
		}
		place = place_of(page);
		return exists && (place == Place::UNTOUCHED || place == Place::TEXT);
	};
	auto is_element = [](QPDFObjectHandle child) {
		return child.isDictionary() && child.getKey("/S").isName();
	};

	// All three also hold for the elements above.
	std::vector<bool> is_touched(elements.size()), has_content(elements.size()), has_lost(elements.size());
	// Children stand after their parents in the list.
	for (size_t i = elements.size(); i-- > 0;) {
		auto element = elements[i].object;
		if (!element.isIndirect()) {
			throw std::runtime_error("damaged tags");
		}
		for (auto &child : Items(element.getKey("/K"))) {
			if (!is_element(child)) {
				Place place;
				const bool stays = stays_in(element, child, place);
				is_touched[i] = is_touched[i] || !stays || place != Place::UNTOUCHED;
				has_content[i] = has_content[i] || stays;
				has_lost[i] = has_lost[i] || !stays;
			}
		}
		const auto above = elements[i].parent;
		is_touched[above] = is_touched[above] || is_touched[i];
		has_content[above] = has_content[above] || has_content[i];
		has_lost[above] = has_lost[above] || has_lost[i];
	}
	QPDFObjGen::set kept;
	for (size_t i = 0; i < elements.size(); i++) {
		// An element that was always empty can be a cell, whose neighbors count on it.
		const auto above = elements[i].parent;
		const bool stays =
		    has_content[i] || (!has_lost[i] && above != i && kept.count(elements[above].object.getObjGen()));
		if (stays) {
			kept.add(elements[i].object);
			is_touched[i] = is_touched[i] || (!has_content[i] && is_touched[above]);
		}
	}
	for (size_t i = 0; i < elements.size(); i++) {
		auto element = elements[i].object;
		if (!kept.count(element.getObjGen())) {
			continue;
		}
		// An element belongs to the first one that lists it.
		element.replaceKey("/P", elements[i].parent == i ? root : elements[elements[i].parent].object);
		auto content = QPDFObjectHandle::newArray();
		for (auto &child : Items(element.getKey("/K"))) {
			Place place;
			if (is_element(child) ? kept.count(child.getObjGen()) != 0 : stays_in(element, child, place)) {
				content.appendItem(child);
				if (child.isDictionary() && !is_element(child)) {
					KeepOnly(child, {"/Type", "/Pg", "/MCID", "/Obj", "/Stm"});
				}
			}
		}
		element.replaceKey("/K", content);
		if (is_touched[i]) {
			KeepOnly(element, {"/Type", "/S", "/P", "/Pg", "/K", "/Lang", "/NS", "/R"});
		} else {
			KeepOnly(element, {"/Type", "/S", "/P", "/Pg", "/K", "/Lang", "/NS", "/R", "/ID", "/A", "/Alt",
			                   "/ActualText", "/E", "/T"});
		}
	}

	auto topmost = QPDFObjectHandle::newArray();
	auto names = QPDFNameTreeObjectHelper::newEmpty(doc);
	bool has_names = false;
	for (size_t i = 0; i < elements.size(); i++) {
		auto element = elements[i].object;
		if (!kept.count(element.getObjGen())) {
			Erase(doc, element);
			continue;
		}
		if (elements[i].parent == i) {
			topmost.appendItem(element);
		}
		if (element.getKey("/ID").isString()) {
			names.insert(element.getKey("/ID").getUTF8Value(), element);
			has_names = true;
		}
	}
	if (topmost.getArrayNItems() == 0) {
		throw std::runtime_error("no tags left");
	}
	auto numbers = QPDFNumberTreeObjectHelper::newEmpty(doc);
	for (auto &entry : source.tags.parent_tree) {
		if (!entry.second.isArray()) {
			if (kept.count(entry.second.getObjGen())) {
				numbers.insert(entry.first, entry.second);
			}
			continue;
		}
		auto of_page = QPDFObjectHandle::newArray();
		bool any = false;
		for (auto &element : entry.second.getArrayAsVector()) {
			const bool stays = kept.count(element.getObjGen());
			of_page.appendItem(stays ? element : QPDFObjectHandle::newNull());
			any = any || stays;
		}
		if (any) {
			numbers.insert(entry.first, doc.makeIndirectObject(of_page));
		}
	}
	for (auto &name_space : Items(root.getKey("/Namespaces"))) {
		if (name_space.isDictionary()) {
			KeepOnly(name_space, {"/Type", "/NS", "/RoleMapNS"});
		}
	}
	KeepOnly(root, {"/Type", "/ParentTreeNextKey", "/RoleMap", "/Namespaces"});
	root.replaceKey("/K", topmost);
	root.replaceKey("/ParentTree", numbers.getObjectHandle());
	if (has_names) {
		root.replaceKey("/IDTree", names.getObjectHandle());
	}
	doc.getRoot().replaceKey("/MarkInfo", QPDFObjectHandle::parse("<< /Marked true >>"));
}

//===--------------------------------------------------------------------===//
// The document
//===--------------------------------------------------------------------===//

// Without the list of layers, viewers show those that are switched off. Their names say something, their states do not.
void FilterLayers(QPDFObjectHandle layers) {
	KeepOnly(layers, {"/OCGs", "/D"});
	int number = 0;
	for (auto &layer : Items(layers.getKey("/OCGs"))) {
		if (layer.isDictionary()) {
			KeepOnly(layer, {"/Type", "/Intent", "/Usage"});
			layer.replaceKey("/Name", QPDFObjectHandle::newString("Layer " + std::to_string(++number)));
			auto usage = layer.getKey("/Usage");
			if (usage.isDictionary()) {
				KeepOnly(usage, {"/View", "/Print", "/Export", "/Zoom"});
			}
		}
	}
	auto config = layers.getKey("/D");
	if (config.isDictionary()) {
		KeepOnly(config, {"/BaseState", "/ON", "/OFF", "/AS", "/RBGroups", "/Intent"});
	}
}

void FilterPages(SourceDocument &source) {
	for (auto &helper : source.pages) {
		KeepOnly(helper.getObjectHandle(),
		         {"/Type",   "/Parent",   "/MediaBox",  "/CropBox",  "/BleedBox",     "/TrimBox",      "/ArtBox",
		          "/Rotate", "/UserUnit", "/Resources", "/Contents", "/Group",        "/Annots",       "/Tabs",
		          "/Trans",  "/Dur",      "/VP",        "/Type",     "/BoxColorInfo", "/StructParents"});
	}
	std::vector<QPDFObjectHandle> nodes = {source.doc.getRoot().getKey("/Pages")};
	QPDFObjGen::set seen;
	while (!nodes.empty()) {
		auto node = nodes.back();
		nodes.pop_back();
		if (!node.isDictionary() || !node.hasKey("/Kids") || !seen.add(node)) {
			continue;
		}
		KeepOnly(node, {"/Type", "/Parent", "/Kids", "/Count"});
		for (auto &kid : Items(node.getKey("/Kids"))) {
			nodes.push_back(kid);
		}
	}
}

} // namespace

void RemoveTraces(SourceDocument &source, const std::vector<RebuiltPage> &pages) {
	auto &doc = source.doc;
	auto root = doc.getRoot();
	KeepOnly(doc.getTrailer(), {"/Root", "/Size"});
	KeepOnly(root,
	         {"/Type", "/Version", "/Pages", "/Lang", "/AcroForm", "/OCProperties", "/StructTreeRoot", "/MarkInfo"});
	FilterPages(source);
	AnnotationFilter annotations(source, pages);
	annotations.Run();
	ResourceFilter resources(source);
	resources.Run();
	if (root.getKey("/OCProperties").isDictionary()) {
		FilterLayers(root.getKey("/OCProperties"));
	}
	try {
		FilterTags(source, pages, annotations.kept, resources.drawn);
	} catch (const std::exception &) {
		// Untagged or damaged: the pages are worth having without tags.
		pdf_interrupt::Check();
		root.removeKey("/StructTreeRoot");
		root.removeKey("/MarkInfo");
	}
}

} // namespace pdf_qpdf
