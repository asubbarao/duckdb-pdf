// AcroForm fields: reading and setting their values. qpdf_form_draw.cpp draws them.
#include "pdf_interrupt.hpp"
#include "qpdf_form_fields.hpp"
#include "qpdf_internal.hpp"
#include "qpdf_ops.hpp"
#include "qpdf_text.hpp"

#include <qpdf/Constants.h>
#include <qpdf/QPDF.hh>
#include <qpdf/QPDFAcroFormDocumentHelper.hh>
#include <qpdf/QPDFAnnotationObjectHelper.hh>
#include <qpdf/QPDFFormFieldObjectHelper.hh>
#include <qpdf/QPDFObjGen.hh>
#include <qpdf/QPDFObjectHandle.hh>
#include <qpdf/QPDFPageDocumentHelper.hh>
#include <qpdf/QPDFPageObjectHelper.hh>
#include <qpdf/QUtil.hh>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <map>
#include <stdexcept>
#include <string>
#include <vector>

namespace pdf_qpdf {

namespace {

// The position of every field in the form's own tree. qpdf lists fields by object number, which changes whenever a
// file is rewritten.
std::map<QPDFObjGen, size_t> FieldOrder(QPDF &doc) {
	std::map<QPDFObjGen, size_t> order;
	std::vector<QPDFObjectHandle> pending;
	auto push_all = [&](QPDFObjectHandle list) {
		for (int i = list.isArray() ? list.getArrayNItems() - 1 : -1; i >= 0; i--) {
			pending.push_back(list.getArrayItem(i));
		}
	};
	push_all(doc.getRoot().getKey("/AcroForm").getKeyIfDict("/Fields"));
	while (!pending.empty()) {
		auto node = pending.back();
		pending.pop_back();
		if (node.isIndirect() && node.isDictionary() && order.emplace(node.getObjGen(), order.size()).second) {
			push_all(node.getKey("/Kids"));
		}
	}
	return order;
}

// Lists the fields that stand on a page only, which some writers forget to put into the form, or make no form at all.
void CompleteForm(QPDF &doc) {
	auto form = doc.getRoot().getKey("/AcroForm");
	if (!form.isDictionary()) {
		form = doc.getRoot().replaceKeyAndGetNew("/AcroForm", QPDFObjectHandle::newDictionary());
	}
	auto listed = form.getKey("/Fields");
	if (!listed.isArray()) {
		listed = form.replaceKeyAndGetNew("/Fields", QPDFObjectHandle::newArray());
	}
	auto known = FieldOrder(doc);
	for (auto &page : QPDFPageDocumentHelper(doc).getAllPages()) {
		pdf_interrupt::Check();
		for (auto &annotation : page.getAnnotations("/Widget")) {
			auto node = annotation.getObjectHandle();
			QPDFObjGen::set seen;
			while (seen.add(node) && node.getKey("/Parent").isDictionary()) {
				node = node.getKey("/Parent");
			}
			if (node.isIndirect() && node.hasKey("/T") && known.emplace(node.getObjGen(), known.size()).second) {
				listed.appendItem(node);
			}
		}
	}
}

// The text of a name object, without its slash. Names are bytes; most writers use UTF-8 or Latin-1.
std::string NameText(const std::string &name) {
	auto text = name.substr(1);
	bool has_8bit = false, is_utf8 = false, is_utf16 = false;
	QUtil::analyze_encoding(text, has_8bit, is_utf8, is_utf16);
	return has_8bit && !is_utf8 ? QUtil::win_ansi_to_utf8(text) : text;
}

} // namespace

std::vector<Field> CollectFields(QPDF &doc, QPDFAcroFormDocumentHelper &acroform) {
	std::vector<Field> fields;
	std::map<QPDFObjGen, size_t> index;
	for (auto &part : acroform.getFormFields()) {
		auto node = part.getObjectHandle();
		QPDFObjGen::set seen;
		while (!node.hasKey("/T") && seen.add(node) && node.getKey("/Parent").isDictionary()) {
			node = node.getKey("/Parent");
		}
		auto entry = index.emplace(node.getObjGen(), fields.size());
		if (entry.second) {
			Field field;
			field.node = node;
			field.name = part.getFullyQualifiedName();
			fields.push_back(std::move(field));
		}
		for (auto &widget : acroform.getAnnotationsForField(part)) {
			fields[entry.first->second].widgets.push_back(widget.getObjectHandle());
		}
	}
	fields.erase(std::remove_if(fields.begin(), fields.end(), [](const Field &field) { return field.widgets.empty(); }),
	             fields.end());
	const auto order = FieldOrder(doc);
	auto position = [&](const Field &field) {
		const auto found = order.find(field.node.getObjGen());
		return found == order.end() ? order.size() : found->second;
	};
	std::stable_sort(fields.begin(), fields.end(),
	                 [&](const Field &a, const Field &b) { return position(a) < position(b); });
	return fields;
}

// The states that switch a check box or a radio button on.
std::vector<Option> ButtonStates(const Field &field) {
	std::vector<Option> states;
	auto labels = field.Inherited("/Opt");
	for (auto widget : field.widgets) {
		auto normal = widget.getKey("/AP").getKeyIfDict("/N");
		if (!normal.isDictionary()) {
			continue;
		}
		for (auto &state : normal.getKeys()) {
			if (state == "/Off" ||
			    std::any_of(states.begin(), states.end(), [&](const Option &known) { return known.stored == state; })) {
				continue;
			}
			Option option {state, NameText(state)};
			// With /Opt the states are only positions in it: /0, /1, ...
			if (labels.isArray() && option.label.size() < 6 &&
			    std::all_of(option.label.begin(), option.label.end(), [](char c) { return c >= '0' && c <= '9'; })) {
				const int position = std::atoi(option.label.c_str());
				if (position < labels.getArrayNItems() && labels.getArrayItem(position).isString()) {
					option.label = labels.getArrayItem(position).getUTF8Value();
				}
			}
			states.push_back(std::move(option));
		}
	}
	return states;
}

std::vector<Option> Choices(const Field &field) {
	std::vector<Option> choices;
	auto options = field.Inherited("/Opt");
	if (!options.isArray()) {
		return choices;
	}
	for (int i = 0; i < options.getArrayNItems(); i++) {
		auto item = options.getArrayItem(i);
		if (item.isString()) {
			choices.push_back({item.getUTF8Value(), item.getUTF8Value()});
		} else if (item.isArray() && item.getArrayNItems() == 2 && item.getArrayItem(0).isString() &&
		           item.getArrayItem(1).isString()) {
			choices.push_back({item.getArrayItem(0).getUTF8Value(), item.getArrayItem(1).getUTF8Value()});
		}
	}
	return choices;
}

[[noreturn]] void Fail(const Field &field, const std::string &message) {
	throw std::runtime_error("field '" + field.name + "' " + message);
}

namespace {

std::string List(const std::vector<std::string> &names) {
	const size_t shown = 50;
	std::string out;
	for (size_t i = 0; i < std::min(names.size(), shown); i++) {
		out += (i ? ", '" : "'") + names[i] + "'";
	}
	if (names.size() > shown) {
		out += " and " + std::to_string(names.size() - shown) + " more";
	}
	return out;
}

std::string List(const std::vector<Option> &options) {
	std::vector<std::string> labels;
	for (auto &option : options) {
		labels.push_back(option.label);
	}
	return List(labels);
}

std::string Lower(std::string s) {
	std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
	return s;
}

//===--------------------------------------------------------------------===//
// Values
//===--------------------------------------------------------------------===//

// The value belongs to the field; a copy on a widget would hide it.
void StoreValue(Field &field, QPDFObjectHandle value) {
	for (auto &widget : field.widgets) {
		widget.removeKey("/V");
	}
	// The rich text copy of the value and the selected positions describe the old one.
	field.node.removeKey("/RV");
	field.node.removeKey("/I");
	field.node.replaceKey("/V", value);
}

void ShowState(const Field &field, const std::string &state) {
	for (auto widget : field.widgets) {
		const bool on = widget.getKey("/AP").getKeyIfDict("/N").getKeyIfDict(state).isStream();
		widget.replaceKey("/AS", QPDFObjectHandle::newName(on ? state : "/Off"));
	}
}

void FillButton(QPDF &doc, Field &field, const FormValue &value) {
	DrawMissingStates(doc, field);
	const auto states = ButtonStates(field);
	std::string state;
	for (auto &option : states) {
		if (option.label == value.text || NameText(option.stored) == value.text) {
			state = option.stored;
			break;
		}
	}
	const auto word = Lower(value.text);
	if (state.empty() && (value.text.empty() || word == "off" || word == "false")) {
		state = "/Off";
	}
	if (state.empty() && word == "true" && states.size() == 1) {
		state = states.front().stored;
	}
	if (state.empty()) {
		Fail(field, "cannot be '" + value.text + "'; valid values are " + List(states) + ", " +
		                (states.size() == 1 ? "true, " : "") + "false");
	}
	StoreValue(field, QPDFObjectHandle::newName(state));
	ShowState(field, state);
}

void FillChoice(Field &field, const FormValue &value) {
	const auto choices = Choices(field);
	const int flags = field.Helper().getFlags();
	const auto chosen = std::find_if(choices.begin(), choices.end(), [&](const Option &option) {
		return option.stored == value.text || option.label == value.text;
	});
	if (chosen != choices.end()) {
		StoreValue(field, QPDFObjectHandle::newUnicodeString(chosen->stored));
		if (!(flags & ff_ch_combo)) {
			auto selected = QPDFObjectHandle::newArray();
			selected.appendItem(QPDFObjectHandle::newInteger(chosen - choices.begin()));
			field.node.replaceKey("/I", selected);
		}
	} else if ((flags & ff_ch_combo) && (flags & ff_ch_edit)) {
		StoreValue(field, QPDFObjectHandle::newUnicodeString(value.text));
	} else {
		Fail(field, "cannot be '" + value.text + "'; valid values are " + List(choices));
	}
}

void FillText(Field &field, const FormValue &value) {
	const auto max_length = field.Inherited("/MaxLen");
	const auto length = std::count_if(value.text.begin(), value.text.end(),
	                                  [](char c) { return (static_cast<unsigned char>(c) & 0xC0) != 0x80; });
	if (max_length.isInteger() && length > max_length.getIntValue()) {
		Fail(field, "holds at most " + std::to_string(max_length.getIntValue()) + " characters, but the value has " +
		                std::to_string(length));
	}
	StoreValue(field, QPDFObjectHandle::newUnicodeString(value.text));
}

void FillField(QPDF &doc, DocumentFonts &fonts, Field &field, const FormValue &value, bool must_fit) {
	auto helper = field.Helper();
	const auto type = helper.getFieldType();
	if (type == "/Btn" && !helper.isPushbutton()) {
		FillButton(doc, field, value);
		return;
	}
	if (type != "/Tx" && type != "/Ch") {
		Fail(field, type == "/Sig"   ? "is a signature field; sign it with pdf_sign"
		            : type == "/Btn" ? "is a push button, which has no value"
		                             : "has an unknown type, so it cannot be filled");
	}
	if (value.text.empty()) {
		StoreValue(field, QPDFObjectHandle::newNull());
	} else if (type == "/Ch") {
		FillChoice(field, value);
	} else {
		FillText(field, value);
	}
	for (auto &widget : field.widgets) {
		DrawValue(doc, fonts, field, widget, must_fit);
	}
}

// Draws the fields that have no appearance, and all of them when the form leaves drawing to the viewer.
void DrawMissing(QPDF &doc, DocumentFonts &fonts, bool redraw_all, const std::vector<Field> &fields, bool must_fit) {
	for (auto &field : fields) {
		auto helper = field.Helper();
		if (helper.isText() || helper.isChoice()) {
			for (auto &widget : field.widgets) {
				if (redraw_all || !widget.getKey("/AP").getKeyIfDict("/N").isStream()) {
					DrawValue(doc, fonts, field, widget, must_fit);
				}
			}
			continue;
		}
		if (!helper.isCheckbox() && !helper.isRadioButton()) {
			continue;
		}
		DrawMissingStates(doc, field);
		const auto value = field.Value();
		if ((redraw_all && value.isName()) || !field.widgets.front().getKey("/AS").isName()) {
			ShowState(field, value.isName() ? value.getName() : "/Off");
		}
	}
}

// Draws the widgets of a page as part of its content. The same as QPDFPageDocumentHelper::flattenAnnotations, which
// collects all names in use again for every widget and so takes minutes for a page with 20,000 of them.
void DrawWidgets(QPDF &doc, QPDFAcroFormDocumentHelper &acroform, QPDFPageObjectHelper &page,
                 std::vector<QPDFAnnotationObjectHelper> &widgets) {
	auto page_object = page.getObjectHandle();
	auto resources = page.getAttribute("/Resources", true);
	if (!resources.isDictionary()) {
		resources = page_object.replaceKeyAndGetNew("/Resources", QPDFObjectHandle::newDictionary());
	}
	auto rotation = page.getAttribute("/Rotate", false);
	const int rotate = rotation.isInteger() ? rotation.getIntValueAsInt() : 0;
	const auto names = resources.getResourceNames();
	auto drawings = QPDFObjectHandle::newDictionary();
	std::string content;
	int suffix = 1;
	for (auto &widget : widgets) {
		pdf_interrupt::Check();
		auto look = widget.getAppearanceStream("/N");
		if (!look.isStream()) {
			continue;
		}
		auto look_resources = look.getDict().getKey("/Resources");
		if (look_resources.isIndirect()) {
			look_resources = look.getDict().replaceKeyAndGetNew("/Resources", look_resources.shallowCopy());
		}
		if (look_resources.isDictionary()) {
			look_resources.mergeResources(acroform.getFieldForAnnotation(widget).getDefaultResources());
		}
		while (names.count("/Fxo" + std::to_string(suffix)) > 0) {
			suffix++;
		}
		const auto name = "/Fxo" + std::to_string(suffix);
		const auto drawing = widget.getPageContentForAppearance(name, rotate, 0, an_invisible | an_hidden);
		if (!drawing.empty()) {
			drawings.replaceKey(name, look);
			suffix++;
			content += drawing;
		}
	}
	if (content.empty()) {
		return;
	}
	auto added = QPDFObjectHandle::newDictionary();
	added.replaceKey("/XObject", drawings);
	resources.mergeResources(added);
	page.addPageContents(doc.newStream("q\n"), true);
	page.addPageContents(doc.newStream("\nQ\n" + content), false);
}

// Makes the widgets part of the page. Comments, links and other annotations stay as they are.
void Flatten(QPDF &doc, DocumentFonts &fonts, QPDFAcroFormDocumentHelper &acroform, const std::vector<Field> &fields) {
	DrawMissing(doc, fonts, acroform.getNeedAppearances(), fields, true);
	for (auto &page : QPDFPageDocumentHelper(doc).getAllPages()) {
		pdf_interrupt::Check();
		std::vector<QPDFAnnotationObjectHelper> widgets;
		auto others = QPDFObjectHandle::newArray();
		for (auto &annotation : page.getAnnotations()) {
			if (annotation.getSubtype() == "/Widget") {
				widgets.push_back(annotation);
			} else {
				others.appendItem(annotation.getObjectHandle());
			}
		}
		BalanceContent(doc, page);
		DrawWidgets(doc, acroform, page, widgets);
		if (others.getArrayNItems() > 0) {
			page.getObjectHandle().replaceKey("/Annots", others);
		} else {
			page.getObjectHandle().removeKey("/Annots");
		}
	}
	doc.getRoot().removeKey("/AcroForm");
}

} // namespace

std::vector<FormField> ReadFormFields(const std::string &pdf_bytes, const std::string &password) {
	std::vector<FormField> result;
	QPDF doc;
	OpenQpdfBytes(doc, pdf_bytes, password);
	CompleteForm(doc);
	QPDFAcroFormDocumentHelper acroform(doc);
	std::map<QPDFObjGen, int> widget_page; // 1-based
	int page_number = 0;
	for (auto &page : QPDFPageDocumentHelper(doc).getAllPages()) {
		pdf_interrupt::Check();
		page_number++;
		for (auto &widget : acroform.getWidgetAnnotationsForPage(page)) {
			widget_page.emplace(widget.getObjectHandle().getObjGen(), page_number);
		}
	}
	for (auto &field : CollectFields(doc, acroform)) {
		auto helper = field.Helper();
		FormField out;
		for (auto &widget : field.widgets) {
			const auto page = widget_page.find(widget.getObjGen());
			if (page != widget_page.end() && (!out.has_page || page->second < out.page)) {
				out.has_page = true;
				out.page = page->second;
			}
		}
		out.name = field.name;
		out.type = helper.getFieldType();
		const auto value = field.Value();
		if (value.isName()) {
			// The state of a check box or radio group.
			out.has_value = true;
			out.value = NameText(value.getName());
			for (auto &state : ButtonStates(field)) {
				if (state.stored == value.getName()) {
					out.value = state.label;
				}
			}
		} else if (!value.isNull()) {
			out.has_value = true;
			out.value = value.isString() ? value.getUTF8Value() : "";
		}
		out.is_required = (helper.getFlags() & ff_all_required) != 0;
		result.push_back(std::move(out));
	}
	return result;
}

void FillForm(const std::string &input, const std::string &output, const std::vector<FormValue> &values, bool flatten,
              const std::string &password) {
	QPDF doc;
	OpenQpdfFile(doc, input, password);
	CompleteForm(doc);
	QPDFAcroFormDocumentHelper acroform(doc);
	auto fields = CollectFields(doc, acroform);
	DocumentFonts fonts(doc);
	std::map<std::string, std::vector<Field *>> by_name;
	std::vector<std::string> names;
	for (auto &field : fields) {
		if (field.Helper().getFieldType() == "/Sig" && field.Value().isDictionary()) {
			throw std::runtime_error("the document is signed, and filling a field would break the signature");
		}
		auto &same_name = by_name[field.name];
		if (same_name.empty() && !field.name.empty()) {
			names.push_back(field.name);
		}
		same_name.push_back(&field);
	}
	if (names.empty()) {
		throw std::runtime_error("the document has no form fields");
	}
	for (auto &value : values) {
		const auto found = by_name.find(value.name);
		if (value.name.empty() || found == by_name.end()) {
			throw std::runtime_error("there is no field '" + value.name + "'; the fields are " + List(names));
		}
		for (auto *field : found->second) {
			FillField(doc, fonts, *field, value, flatten);
		}
	}
	// An XFA copy of the form would take precedence in Acrobat and still show the old values.
	auto form = doc.getRoot().getKey("/AcroForm");
	if (form.isDictionary()) {
		form.removeKey("/XFA");
	}
	if (flatten) {
		Flatten(doc, fonts, acroform, fields);
	} else if (acroform.getNeedAppearances()) {
		// The viewer would draw every field anew, in its own way, or not at all if it cannot.
		try {
			DrawMissing(doc, fonts, true, fields, false);
			acroform.setNeedAppearances(false);
		} catch (const std::runtime_error &) {
			// A field that nobody asked to fill has a value that the built-in font lacks: the viewer has to draw it.
		}
	}
	fonts.Finish();
	WriteDocument(doc, output);
}

} // namespace pdf_qpdf
