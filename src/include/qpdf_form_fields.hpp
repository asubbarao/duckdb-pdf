// The fields of a form as qpdf_forms.cpp fills them and qpdf_form_draw.cpp draws them. Only for files compiled as
// C++17 without duckdb headers; see qpdf_ops.hpp.
#pragma once

#include "qpdf_text.hpp"

#include <qpdf/QPDF.hh>
#include <qpdf/QPDFAcroFormDocumentHelper.hh>
#include <qpdf/QPDFFormFieldObjectHelper.hh>
#include <qpdf/QPDFObjectHandle.hh>

#include <string>
#include <vector>

namespace pdf_qpdf {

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
	// Some widgets hold an old value of their own; the one of the field counts.
	QPDFObjectHandle Value() const {
		auto value = QPDFFormFieldObjectHelper(node).getInheritableFieldValue("/V");
		return value.isNull() ? Inherited("/V") : value;
	}
};

// In the order of the form.
std::vector<Field> CollectFields(QPDF &doc, QPDFAcroFormDocumentHelper &acroform);

struct Option {
	std::string stored; // what /V holds: a name for buttons, the export value for choices
	std::string label;  // what the reader of the form sees
};

// The states that switch a check box or a radio button on.
std::vector<Option> ButtonStates(const Field &field);
std::vector<Option> Choices(const Field &field);

[[noreturn]] void Fail(const Field &field, const std::string &message);

// Draws the current value of a text or choice field into one of its widgets. `must_fit` refuses text that stays
// cut off at the smallest font size: in an interactive field it can be scrolled, on paper it is lost.
void DrawValue(QPDF &doc, DocumentFonts &fonts, const Field &field, QPDFObjectHandle widget, bool must_fit);

// A button whose states have no appearance cannot be shown as checked. Some writers leave a check box without any, or
// only name its state.
void DrawMissingStates(QPDF &doc, const Field &field);

} // namespace pdf_qpdf
