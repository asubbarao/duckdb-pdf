// Draws the values of form fields so that every viewer can show them.
//
// qpdf can generate one, but only for a single line of ASCII: it ignores wrapping, alignment, comb fields and
// automatic font sizes, and prints '?' for anything it cannot encode.
#include "qpdf_form_fields.hpp"
#include "qpdf_internal.hpp"
#include "qpdf_text.hpp"
#include "winansi.hpp"

#include <qpdf/Constants.h>
#include <qpdf/QPDF.hh>
#include <qpdf/QPDFFormFieldObjectHelper.hh>
#include <qpdf/QPDFObjectHandle.hh>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <sstream>
#include <string>
#include <vector>

namespace pdf_qpdf {

namespace {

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

} // namespace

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

} // namespace pdf_qpdf
