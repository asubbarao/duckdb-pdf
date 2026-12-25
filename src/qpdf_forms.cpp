// AcroForm fields: reading their values, and filling them with appearances every viewer can draw.
#include "qpdf_internal.hpp"
#include "qpdf_ops.hpp"
#include "qpdf_text.hpp"
#include "winansi.hpp"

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
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace pdf_qpdf {

namespace {

// One field and the widgets that show it. A radio group is one field with a widget per button, although qpdf
// counts every widget below a field as a field of its own.
struct Field {
	QPDFObjectHandle node; // where the name and the value are stored
	std::string name;      // fully qualified
	std::vector<QPDFObjectHandle> widgets;

	// Type, flags and options are inherited, so the lowest object sees all of them.
	QPDFFormFieldObjectHelper Helper() const {
		return QPDFFormFieldObjectHelper(widgets.front());
	}
	QPDFObjectHandle Inherited(const char *key) const {
		return Helper().getInheritableFieldValue(key);
	}
};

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

// The text of a name object, without its slash. Names are bytes; most writers use UTF-8 or Latin-1.
std::string NameText(const std::string &name) {
	auto text = name.substr(1);
	bool has_8bit = false, is_utf8 = false, is_utf16 = false;
	QUtil::analyze_encoding(text, has_8bit, is_utf8, is_utf16);
	return has_8bit && !is_utf8 ? QUtil::win_ansi_to_utf8(text) : text;
}

struct Option {
	std::string stored; // what /V holds: a name for buttons, the export value for choices
	std::string label;  // what the reader of the form sees
};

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

[[noreturn]] void Fail(const Field &field, const std::string &message) {
	throw std::runtime_error("field '" + field.name + "' " + message);
}

std::string Lower(std::string s) {
	std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
	return s;
}

//===--------------------------------------------------------------------===//
// Appearances
//
// qpdf can generate one, but only for a single line of ASCII: it ignores wrapping, alignment, comb fields and
// automatic font sizes, and prints '?' for anything it cannot encode.
//===--------------------------------------------------------------------===//

constexpr double SMALLEST_FONT = 4.0;
constexpr double LARGEST_AUTOMATIC_FONT = 12.0; // for text that wraps, where the height says nothing
constexpr double LEADING = 1.15;

// The font a value is set in: the one the field names, or Helvetica when that one cannot print the text.
class FieldFont : public pdf_text::LetterWidths {
public:
	FieldFont(DocumentFonts &fonts_p, const Field &field, const std::string &resource, const std::string &text)
	    : resources(QPDFObjectHandle::newDictionary()), fonts(fonts_p) {
		if (!ReadOwn(field, resource)) {
			return;
		}
		uint32_t letter;
		for (size_t pos = 0; pos < text.size() && pdf_text::NextLetter(text, pos, letter);) {
			if (letter != '\n' && OwnWidth(letter) <= 0) {
				return;
			}
		}
		own = true;
		resources.replaceKey("/FormFont", own_font);
	}

	double Width(uint32_t letter) const override {
		return own ? OwnWidth(letter) : pdf_text::TextFont::Regular().Width(letter);
	}

	std::string Show(double x, double y, const std::string &text, double size) const {
		if (!own) {
			return fonts.Show(x, y, text, size, false, resources);
		}
		std::string codes;
		uint32_t letter;
		for (size_t pos = 0; pos < text.size() && pdf_text::NextLetter(text, pos, letter);) {
			codes += static_cast<char>(pdf_winansi::Cp1252Byte(letter));
		}
		return "/FormFont " + Num(size) + " Tf 1 0 0 1 " + Num(x) + " " + Num(y) + " Tm (" + EscapePdfLiteral(codes) +
		       ") Tj\n";
	}

	QPDFObjectHandle resources; // the /Font dictionary that the shown text needs

private:
	double OwnWidth(uint32_t letter) const {
		return widths[pdf_winansi::Cp1252Byte(letter)];
	}

	// Usable when its encoding and widths are known and it is not a subset that may lack letters.
	bool ReadOwn(const Field &field, const std::string &resource) {
		if (resource.empty() || resource[0] != '/') {
			return false;
		}
		own_font = field.Helper().getDefaultResources().getKeyIfDict("/Font").getKeyIfDict(resource);
		if (!own_font.isDictionary() || !own_font.getKey("/Encoding").isNameAndEquals("/WinAnsiEncoding") ||
		    !own_font.getKey("/BaseFont").isName() || !own_font.getKey("/FirstChar").isInteger()) {
			return false;
		}
		const auto base = own_font.getKey("/BaseFont").getName();
		auto list = own_font.getKey("/Widths");
		const auto first = own_font.getKey("/FirstChar").getIntValue();
		if (!list.isArray() || first < 0 || first > 255 || (base.size() > 7 && base[7] == '+')) {
			return false;
		}
		for (int c = 1; c < 256; c++) {
			const long long at = c - first;
			auto width = at >= 0 && at < list.getArrayNItems() ? list.getArrayItem(static_cast<int>(at))
			                                                   : QPDFObjectHandle::newNull();
			widths[c] = width.isNumber() ? width.getNumericValue() / 1000.0 : 0.0;
		}
		return true;
	}

	DocumentFonts &fonts;
	QPDFObjectHandle own_font;
	double widths[256] = {}; // of its codes; that of 0, which stands for letters without a code, stays 0
	bool own = false;
};

// A default appearance string such as "/Helv 12 Tf 0 g". Size 0 means automatic.
struct DefaultAppearance {
	std::string font;
	double size = 0;
	std::string color = "0 g";
};

DefaultAppearance ParseDefaultAppearance(const std::string &text) {
	DefaultAppearance result;
	std::istringstream in(text);
	std::vector<std::string> operands;
	std::string token;
	while (in >> token) {
		const size_t needed = token == "Tf" ? 2 : token == "g" ? 1 : token == "rg" ? 3 : token == "k" ? 4 : 0;
		if (needed == 0) {
			operands.push_back(token);
			continue;
		}
		if (operands.size() >= needed) {
			const auto first = operands.end() - static_cast<std::ptrdiff_t>(needed);
			if (token == "Tf") {
				result.font = *first;
				const double size = std::atof(operands.back().c_str());
				result.size = size > 0 ? std::max(1.0, std::min(size, 144.0)) : 0;
			} else {
				result.color.clear();
				for (auto operand = first; operand != operands.end(); ++operand) {
					result.color += Num(std::atof(operand->c_str())) + " ";
				}
				result.color += token;
			}
		}
		operands.clear();
	}
	return result;
}

// "r g b rg" for a color array of the widget's appearance characteristics; empty for transparent.
std::string ColorOperator(QPDFObjectHandle color, bool stroke) {
	if (!color.isArray()) {
		return std::string();
	}
	const int n = color.getArrayNItems();
	const char *op = n == 1 ? "g" : n == 3 ? "rg" : n == 4 ? "k" : nullptr;
	if (!op) {
		return std::string();
	}
	std::string out;
	for (int i = 0; i < n; i++) {
		auto part = color.getArrayItem(i);
		out += Num(part.isNumber() ? part.getNumericValue() : 0) + " ";
	}
	for (const char *c = op; *c; c++) {
		out += stroke ? static_cast<char>(std::toupper(*c)) : *c;
	}
	return out;
}

std::string Rectangle(double x, double y, double w, double h) {
	return Num(x) + " " + Num(y) + " " + Num(w) + " " + Num(h) + " re";
}

// The box of a widget as its content sees it: upright, with the origin in the lower left corner.
struct Box {
	double width = 0;
	double height = 0;
	double border = 0;
	int rotation = 0;
	std::string background; // the drawing operators for fill and border
};

Box WidgetBox(QPDFObjectHandle widget) {
	Box box;
	if (!widget.getKey("/Rect").isRectangle()) {
		return box;
	}
	const auto rect = widget.getKey("/Rect").getArrayAsRectangle();
	box.width = rect.urx - rect.llx;
	box.height = rect.ury - rect.lly;
	auto look = widget.getKey("/MK");
	auto rotation = look.getKeyIfDict("/R");
	if (rotation.isInteger()) {
		box.rotation = ((rotation.getIntValueAsInt() % 360) + 360) % 360;
	}
	if (box.rotation == 90 || box.rotation == 270) {
		std::swap(box.width, box.height);
	}
	box.border = 1;
	auto style = widget.getKey("/BS");
	if (style.getKeyIfDict("/W").isNumber()) {
		box.border = style.getKey("/W").getNumericValue();
	} else if (widget.getKey("/Border").isArray() && widget.getKey("/Border").getArrayNItems() >= 3 &&
	           widget.getKey("/Border").getArrayItem(2).isNumber()) {
		box.border = widget.getKey("/Border").getArrayItem(2).getNumericValue();
	}
	box.border = std::max(0.0, std::min(box.border, std::min(box.width, box.height) / 4));
	const auto fill = ColorOperator(look.getKeyIfDict("/BG"), false);
	if (!fill.empty()) {
		box.background += "q " + fill + " " + Rectangle(0, 0, box.width, box.height) + " f Q\n";
	}
	const auto stroke = ColorOperator(look.getKeyIfDict("/BC"), true);
	if (!stroke.empty() && box.border > 0) {
		const double b = box.border;
		box.background += "q " + stroke + " " + Num(b) + " w ";
		if (style.getKeyIfDict("/S").isNameAndEquals("/U")) {
			box.background += "0 " + Num(b / 2) + " m " + Num(box.width) + " " + Num(b / 2) + " l S Q\n";
		} else {
			box.background += Rectangle(b / 2, b / 2, box.width - b, box.height - b) + " S Q\n";
		}
	}
	return box;
}

QPDFObjectHandle AppearanceStream(QPDF &doc, const Box &box, const std::string &content) {
	auto stream = doc.newStream(content);
	auto dict = stream.getDict();
	dict.replaceKey("/Type", QPDFObjectHandle::newName("/XObject"));
	dict.replaceKey("/Subtype", QPDFObjectHandle::newName("/Form"));
	dict.replaceKey("/BBox", QPDFObjectHandle::newArray(QPDFObjectHandle::Rectangle(0, 0, box.width, box.height)));
	if (box.rotation == 90) {
		dict.replaceKey("/Matrix", QPDFObjectHandle::parse("[0 1 -1 0 0 0]"));
	} else if (box.rotation == 180) {
		dict.replaceKey("/Matrix", QPDFObjectHandle::parse("[-1 0 0 -1 0 0]"));
	} else if (box.rotation == 270) {
		dict.replaceKey("/Matrix", QPDFObjectHandle::parse("[0 -1 1 0 0 0]"));
	}
	dict.replaceKey("/Resources", QPDFObjectHandle::newDictionary());
	return stream;
}

std::string PrintableValue(const Field &field, const std::string &text) {
	std::string printable;
	const auto error = pdf_text::PrintableText(text, "value", printable);
	if (!error.empty()) {
		Fail(field, "cannot show the " + error);
	}
	return printable;
}

std::vector<std::string> Letters(const std::string &text) {
	std::vector<std::string> letters;
	uint32_t letter;
	for (size_t pos = 0, start = 0; pos < text.size() && pdf_text::NextLetter(text, pos, letter); start = pos) {
		letters.push_back(text.substr(start, pos - start));
	}
	return letters;
}

std::vector<std::string> SplitLines(const std::string &text) {
	std::vector<std::string> lines(1);
	for (char c : text) {
		if (c == '\n') {
			lines.emplace_back();
		} else {
			lines.back() += c;
		}
	}
	return lines;
}

// Draws the lines of a list box, scrolled so that the chosen one shows.
std::string DrawListBox(const std::vector<Option> &choices, const Box &box, double size, const std::string &color,
                        const FieldFont &font, const std::vector<std::string> &chosen) {
	const double row = size * LEADING;
	const auto visible = std::max<size_t>(1, static_cast<size_t>((box.height - 2 * box.border) / row));
	auto is_chosen = [&](const Option &option) {
		return std::find(chosen.begin(), chosen.end(), option.stored) != chosen.end();
	};
	const auto selected = std::find_if(choices.begin(), choices.end(), is_chosen);
	const auto position = static_cast<size_t>(selected - choices.begin());
	const size_t first = selected == choices.end() || position < visible ? 0 : position - visible + 1;
	std::string marks, text;
	double top = box.height - box.border;
	for (size_t i = first; i < std::min(choices.size(), first + visible + 1); i++, top -= row) {
		if (is_chosen(choices[i])) {
			marks +=
			    "0.6 0.75686 0.8549 rg " + Rectangle(box.border, top - row, box.width - 2 * box.border, row) + " f\n";
		}
		text += font.Show(box.border + 2, top - 0.9 * size, choices[i].label, size);
	}
	return marks + "BT " + color + "\n" + text + "ET\n";
}

// Draws the current value of a text or choice field into one of its widgets. `must_fit` refuses text that stays
// cut off at the smallest font size: in an interactive field it can be scrolled, on paper it is lost.
void DrawValue(QPDF &doc, DocumentFonts &fonts, const Field &field, QPDFObjectHandle widget, bool must_fit) {
	auto helper = QPDFFormFieldObjectHelper(widget);
	const auto box = WidgetBox(widget);
	if (box.width <= 0 || box.height <= 0) {
		return;
	}
	const bool choice = helper.isChoice();
	const int flags = helper.getFlags();
	const bool list_box = choice && !(flags & ff_ch_combo);
	std::vector<std::string> values;
	const auto stored = helper.getValue();
	if (stored.isString()) {
		values.push_back(stored.getUTF8Value());
	} else if (stored.isArray()) {
		for (auto &item : stored.getArrayAsVector()) {
			if (item.isString()) {
				values.push_back(item.getUTF8Value());
			}
		}
	}
	std::string value = values.empty() ? std::string() : values.front();
	if (choice && !list_box) {
		for (auto &option : Choices(field)) {
			if (option.stored == value) {
				value = option.label;
				break;
			}
		}
	}
	auto text = PrintableValue(field, value);
	if (!choice && (flags & ff_tx_password)) {
		text.assign(Letters(text).size(), '*');
	}
	std::vector<Option> listed;
	std::string printed = text;
	if (list_box) {
		listed = Choices(field);
		for (auto &option : listed) {
			option.label = PrintableValue(field, option.label);
			printed += option.label;
		}
	}

	const auto look = ParseDefaultAppearance(helper.getDefaultAppearance());
	const FieldFont font(fonts, field, look.font, printed);

	const double padding = std::max(2.0, 2 * box.border);
	const double room = std::max(1.0, box.width - 2 * padding);
	const double height = box.height - 2 * box.border;
	const bool multiline = !choice && (flags & ff_tx_multiline);
	const auto max_length = field.Inherited("/MaxLen");
	const bool comb = !choice && !multiline && (flags & ff_tx_comb) && max_length.isInteger() &&
	                  max_length.getIntValue() > 0 && max_length.getIntValue() <= 1000;

	std::string drawing;
	bool fits = true;
	if (list_box) {
		const double size = look.size > 0 ? look.size : LARGEST_AUTOMATIC_FONT;
		drawing = DrawListBox(listed, box, size, look.color, font, values);
	} else {
		double size = look.size;
		std::vector<std::string> lines = SplitLines(text);
		if (multiline) {
			size = size > 0 ? size : LARGEST_AUTOMATIC_FONT;
			const auto paragraphs = lines;
			for (;; size = std::max(SMALLEST_FONT, size - 0.5)) {
				lines.clear();
				for (auto &paragraph : paragraphs) {
					for (auto &part : pdf_text::WrapLine(font, paragraph, room / size)) {
						lines.push_back(part);
					}
				}
				fits = static_cast<double>(lines.size()) * LEADING * size <= height - 2;
				if (fits || size <= SMALLEST_FONT) {
					break;
				}
			}
		} else {
			for (size_t i = 1; i < lines.size(); i++) {
				lines[0] += " " + lines[i];
			}
			lines.resize(1);
			size = size > 0 ? size : std::max(SMALLEST_FONT, height / 1.35);
			const double cell = comb ? box.width / static_cast<double>(max_length.getIntValue()) : 0;
			const double width = font.Of(lines[0]);
			if (!comb && width * size > room) {
				size = std::max(std::min(size, SMALLEST_FONT), room / width);
				fits = width * size <= room + 0.01;
			}
			if (comb) {
				size = std::min(size, cell * 1.2);
				const double y = box.height / 2 - 0.36 * size;
				double center = cell / 2;
				for (auto &letter : Letters(lines[0])) {
					drawing += font.Show(center - font.Of(letter) * size / 2, y, letter, size);
					center += cell;
				}
				lines.clear();
			}
		}
		// A single line is centered on its capitals; several start at the top.
		double y = multiline ? box.height - box.border - 1 - 0.9 * size : box.height / 2 - 0.36 * size;
		const int alignment = helper.getQuadding();
		for (auto &line : lines) {
			const double free = box.width - 2 * padding - font.Of(line) * size;
			drawing += font.Show(padding + (alignment == 1 ? free / 2 : alignment == 2 ? free : 0), y, line, size);
			y -= LEADING * size;
		}
		drawing = "BT " + look.color + "\n" + drawing + "ET\n";
	}
	if (must_fit && !fits) {
		Fail(field, "is too small to show its whole value on a flattened page");
	}
	const double b = box.border;
	auto stream =
	    AppearanceStream(doc, box,
	                     box.background + "/Tx BMC\nq " + Rectangle(b, b, box.width - 2 * b, box.height - 2 * b) +
	                         " W n\n" + drawing + "Q\nEMC\n");
	stream.getDict().getKey("/Resources").replaceKey("/Font", font.resources);
	auto appearance = QPDFObjectHandle::newDictionary();
	appearance.replaceKey("/N", stream);
	widget.replaceKey("/AP", appearance);
	widget.removeKey("/AS");
}

// Gives the widget a plain check mark for `state`.
void DrawCheckMark(QPDF &doc, QPDFObjectHandle widget, const std::string &state) {
	const auto box = WidgetBox(widget);
	const double w = box.width, h = box.height;
	auto states = QPDFObjectHandle::newDictionary();
	states.replaceKey(state,
	                  AppearanceStream(doc, box,
	                                   box.background + "q 0 G " + Num(std::min(w, h) / 8) + " w " + Num(w * 0.22) +
	                                       " " + Num(h * 0.5) + " m " + Num(w * 0.42) + " " + Num(h * 0.27) + " l " +
	                                       Num(w * 0.78) + " " + Num(h * 0.75) + " l S Q\n"));
	states.replaceKey("/Off", AppearanceStream(doc, box, box.background));
	auto appearance = QPDFObjectHandle::newDictionary();
	appearance.replaceKey("/N", states);
	widget.replaceKey("/AP", appearance);
}

// A button whose states have no appearance cannot be shown as checked. Some writers leave a check box without any, or
// only name its state.
void DrawMissingStates(QPDF &doc, const Field &field) {
	for (auto &widget : field.widgets) {
		auto normal = widget.getKey("/AP").getKeyIfDict("/N");
		std::string state;
		if (normal.isDictionary()) {
			for (auto &key : normal.getKeys()) {
				state = key == "/Off" ? state : key;
			}
		}
		if (state.empty() && field.Helper().isCheckbox()) {
			const auto value = field.Helper().getValue();
			state = value.isName() && value.getName() != "/Off" ? value.getName() : "/Yes";
		}
		if (!state.empty() && !normal.getKeyIfDict(state).isStream()) {
			DrawCheckMark(doc, widget, state);
		}
	}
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
		const auto value = helper.getValue();
		if ((redraw_all && value.isName()) || !field.widgets.front().getKey("/AS").isName()) {
			ShowState(field, value.isName() ? value.getName() : "/Off");
		}
	}
}

// Makes the widgets part of the page. Comments, links and other annotations stay as they are.
void Flatten(QPDF &doc, DocumentFonts &fonts, QPDFAcroFormDocumentHelper &acroform, const std::vector<Field> &fields) {
	DrawMissing(doc, fonts, acroform.getNeedAppearances(), fields, true);
	// Otherwise qpdf keeps the widgets, and the viewer would redraw them.
	acroform.setNeedAppearances(false);

	std::vector<std::pair<QPDFObjectHandle, QPDFObjectHandle>> kept;
	for (auto &page : QPDFPageDocumentHelper(doc).getAllPages()) {
		auto widgets = QPDFObjectHandle::newArray();
		auto others = QPDFObjectHandle::newArray();
		for (auto &annotation : page.getAnnotations()) {
			(annotation.getSubtype() == "/Widget" ? widgets : others).appendItem(annotation.getObjectHandle());
		}
		BalanceContent(doc, page);
		page.getObjectHandle().replaceKey("/Annots", widgets);
		kept.emplace_back(page.getObjectHandle(), others);
	}
	QPDFPageDocumentHelper(doc).flattenAnnotations();
	for (auto &page : kept) {
		if (page.second.getArrayNItems() > 0) {
			page.first.replaceKey("/Annots", page.second);
		} else {
			page.first.removeKey("/Annots");
		}
	}
}

} // namespace

std::vector<FormField> ReadFormFields(const std::string &pdf_bytes, const std::string &password) {
	std::lock_guard<std::recursive_mutex> qpdf_guard(QpdfMutex());
	std::vector<FormField> result;
	QPDF doc;
	OpenQpdfBytes(doc, pdf_bytes, password);
	QPDFAcroFormDocumentHelper acroform(doc);
	if (!acroform.hasAcroForm()) {
		return result;
	}
	std::map<QPDFObjGen, int> widget_page; // 1-based
	int page_number = 0;
	for (auto &page : QPDFPageDocumentHelper(doc).getAllPages()) {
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
		const auto value = helper.getValue();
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
			out.value = helper.getValueAsString();
		}
		out.is_required = (helper.getFlags() & ff_all_required) != 0;
		result.push_back(std::move(out));
	}
	return result;
}

void FillForm(const std::string &input, const std::string &output, const std::vector<FormValue> &values, bool flatten,
              const std::string &password) {
	std::lock_guard<std::recursive_mutex> qpdf_guard(QpdfMutex());
	QPDF doc;
	OpenQpdfFile(doc, input, password);
	QPDFAcroFormDocumentHelper acroform(doc);
	auto fields = CollectFields(doc, acroform);
	DocumentFonts fonts(doc);
	std::map<std::string, std::vector<Field *>> by_name;
	std::vector<std::string> names;
	for (auto &field : fields) {
		if (field.Helper().getFieldType() == "/Sig" && field.Helper().getValue().isDictionary()) {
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
