// Takes glyphs out of a page's content streams (C++17 TU, no duckdb headers).
#include "content_redactor.hpp"
#include "qpdf_guard.hpp"
#include "qpdf_internal.hpp"

#include <qpdf/Pl_String.hh>
#include <qpdf/QPDF.hh>
#include <qpdf/QPDFPageObjectHelper.hh>
#include <qpdf/QPDFTokenizer.hh>

#include <algorithm>
#include <initializer_list>
#include <map>
#include <set>
#include <stdexcept>
#include <vector>

namespace pdf_qpdf {

namespace {

constexpr int MAX_FORM_DEPTH = 12;

using Token = QPDFTokenizer::Token;

// Keys whose values repeat, for screen readers, what the page shows.
bool SpeaksForContent(QPDFObjectHandle properties) {
	return properties.isDictionary() &&
	       (properties.hasKey("/ActualText") || properties.hasKey("/Alt") || properties.hasKey("/E"));
}

std::string HexString(const std::string &bytes) {
	static const char DIGITS[] = "0123456789ABCDEF";
	std::string hex = "<";
	for (const char c : bytes) {
		const auto byte = static_cast<unsigned char>(c);
		hex += DIGITS[byte >> 4];
		hex += DIGITS[byte & 0xF];
	}
	return hex + ">";
}

// The strings of the page in the order they are drawn, shared by the page and its forms.
struct StringCursor {
	const std::vector<RedactedString> &strings;
	size_t next = 0;
	size_t removed = 0; // glyphs taken out so far

	const RedactedString &Take(const std::string &bytes) {
		if (next >= strings.size() || strings[next].bytes != bytes) {
			throw std::runtime_error("the page draws its text in a way that cannot be followed");
		}
		return strings[next++];
	}
};

QPDFObjectHandle RedactForm(QPDF &doc, QPDFObjectHandle form, QPDFObjectHandle resources, StringCursor &cursor,
                            int depth);

// The marked passages of one content stream that lose a glyph. What they say for screen
// readers has to go too, and that stands before the passage, so it takes a pass to find out.
struct SpokenPassages {
	std::set<size_t> changed;       // by their number in the stream
	std::set<std::string> property; // names of property lists that speak for one of them
};

// Copies a content stream operator by operator, without the glyphs marked in the strings.
class ContentRedactor : public QPDFObjectHandle::TokenFilter {
public:
	ContentRedactor(QPDF &doc, QPDFObjectHandle resources, StringCursor &cursor, int depth,
	                const SpokenPassages &silenced)
	    : doc(doc), resources(resources), cursor(cursor), depth(depth), silenced(silenced) {
	}

	void handleToken(Token const &token) override {
		if (token.getType() == QPDFTokenizer::tt_bad) {
			throw std::runtime_error("the page's content is damaged");
		}
		if (token.getType() == QPDFTokenizer::tt_comment) {
			return; // shown nowhere, and some programs repeat the text in them
		}
		operands.push_back(token);
		if (token.getType() == QPDFTokenizer::tt_word) {
			Operator(token.getValue());
			operands.clear();
		}
	}
	void handleEOF() override {
		operands.clear(); // without an operator they do nothing
		while (!open_passages.empty()) {
			ClosePassage();
		}
	}

	// The passages that lost a glyph in this pass.
	const SpokenPassages &Changed() const {
		return changed;
	}

	// How many states the content restores without having saved them, and saves without
	// restoring them.
	int UnsavedRestores() const {
		return -lowest_level;
	}
	int UnrestoredSaves() const {
		return level - lowest_level;
	}

	// The resources with only what the content still uses. What it no longer uses could
	// hold the text that was taken out.
	QPDFObjectHandle UsedResources() {
		auto used = resources.isDictionary() ? resources.shallowCopy() : QPDFObjectHandle::newDictionary();
		for (const char *category : {"/XObject", "/ExtGState", "/Pattern", "/Properties"}) {
			auto entries = used.getKey(category);
			if (!entries.isDictionary()) {
				used.removeKey(category);
				continue;
			}
			auto kept = QPDFObjectHandle::newDictionary();
			for (const auto &name : used_names) {
				if (entries.hasKey(name)) {
					kept.replaceKey(name, entries.getKey(name));
				}
			}
			used.replaceKey(category, kept);
		}
		for (const auto &form : forms) {
			auto xobjects = used.getKey("/XObject");
			if (!xobjects.isDictionary()) {
				xobjects = used.replaceKeyAndGetNew("/XObject", QPDFObjectHandle::newDictionary());
			}
			xobjects.replaceKey(form.first, form.second);
		}
		return used;
	}

private:
	QPDF &doc;
	QPDFObjectHandle resources;
	StringCursor &cursor;
	int depth;
	const SpokenPassages &silenced;
	SpokenPassages changed;
	struct Passage {
		size_t number;
		size_t removed_before;
		std::string property;
	};
	std::vector<Passage> open_passages;
	size_t passages = 0;
	std::vector<Token> operands; // of the operator being read, and the operator itself
	std::set<std::string> used_names;
	std::map<std::string, QPDFObjectHandle> forms; // the redacted copies, by their new names
	int level = 0;
	int lowest_level = 0;

	void CopyOperator() {
		for (const auto &token : operands) {
			writeToken(token);
		}
	}

	QPDFObjectHandle Resource(const char *category, const std::string &name) {
		auto entries = resources.isDictionary() ? resources.getKey(category) : QPDFObjectHandle::newNull();
		return entries.isDictionary() ? entries.getKey(name) : QPDFObjectHandle::newNull();
	}

	// The last name among the operands.
	std::string Name() const {
		for (auto token = operands.rbegin(); token != operands.rend(); ++token) {
			if (token->getType() == QPDFTokenizer::tt_name) {
				return token->getValue();
			}
		}
		return std::string();
	}

	void Operator(const std::string &name) {
		if (name == "Tj" || name == "TJ" || name == "'" || name == "\"") {
			ShowText(name);
		} else if (name == "Do") {
			DrawObject();
		} else if (name == "BDC" || name == "BMC") {
			OpenPassage(name);
		} else if (name == "DP") {
			// A note on a point of the page: nothing is shown for it, so nothing is lost.
		} else if (name == "EMC") {
			ClosePassage();
			CopyOperator();
		} else {
			if (name == "q") {
				level++;
			} else if (name == "Q") {
				level--;
				lowest_level = std::min(lowest_level, level);
			} else if (name == "gs") {
				auto state = Resource("/ExtGState", Name());
				if (state.isDictionary() && state.getKey("/SMask").isDictionary()) {
					throw std::runtime_error("the page draws through a mask");
				}
			}
			for (const auto &token : operands) {
				if (token.getType() == QPDFTokenizer::tt_name) {
					used_names.insert(token.getValue());
				}
			}
			// Of these, only the head of a picture has strings, for its colors. Viewers ignore others, but they stay.
			if (name != "ID") {
				operands.erase(
				    std::remove_if(operands.begin(), operands.end(),
				                   [](const Token &token) { return token.getType() == QPDFTokenizer::tt_string; }),
				    operands.end());
			}
			CopyOperator();
		}
	}

	void ShowText(const std::string &name) {
		std::string array;
		double pending = 0.0; // distance since the last kept glyph
		bool has_removed = false;
		std::vector<std::string> spacing; // the first two operands of the " operator
		for (const auto &token : operands) {
			if (token.getType() == QPDFTokenizer::tt_integer || token.getType() == QPDFTokenizer::tt_real) {
				if (name == "\"") {
					spacing.push_back(token.getValue());
				} else {
					pending += std::stod(token.getValue());
				}
			}
			if (token.getType() != QPDFTokenizer::tt_string) {
				continue;
			}
			const auto &string = cursor.Take(token.getValue());
			size_t at = 0;
			std::string kept;
			auto flush = [&]() {
				if (kept.empty()) {
					return;
				}
				if (pending != 0.0) {
					array += Num(pending) + " ";
					pending = 0.0;
				}
				array += HexString(kept) + " ";
				kept.clear();
			};
			for (const auto &glyph : string.glyphs) {
				if (glyph.is_removed) {
					flush();
					pending += glyph.advance;
					has_removed = true;
					cursor.removed++;
				} else {
					kept += string.bytes.substr(at, glyph.bytes);
				}
				at += glyph.bytes;
			}
			flush();
		}
		if (!has_removed) {
			CopyOperator();
			return;
		}
		if (pending != 0.0) {
			array += Num(pending) + " ";
		}
		if (name == "\"" && spacing.size() == 2) {
			write("\n" + spacing[0] + " Tw " + spacing[1] + " Tc");
		}
		if (name == "'" || name == "\"") {
			write("\nT*");
		}
		write("\n[ " + array + "] TJ");
	}

	void DrawObject() {
		const std::string name = Name();
		auto object = Resource("/XObject", name);
		if (!object.isStream() || !object.getDict().getKey("/Subtype").isNameAndEquals("/Form")) {
			used_names.insert(name);
			CopyOperator();
			return;
		}
		const std::string copy = "/PdfRedacted" + std::to_string(forms.size());
		forms[copy] = RedactForm(doc, object, resources, cursor, depth + 1);
		write("\n" + copy + " Do");
	}

	void OpenPassage(const std::string &name) {
		const std::string property = name == "BDC" && operands.size() >= 2 ? Name() : std::string();
		const size_t number = passages++;
		open_passages.push_back({number, cursor.removed, property});
		if (silenced.changed.count(number) == 0 && silenced.property.count(property) == 0) {
			used_names.insert(property);
			CopyOperator();
			return;
		}
		// Only its tag stays, and its number in the tags of the document.
		const auto id = PassageId(property);
		for (const auto &token : operands) {
			if (token.getType() == QPDFTokenizer::tt_name) {
				write("\n" + token.getRawValue() + (id.empty() ? " BMC" : " << /MCID " + id + " >> BDC"));
				return;
			}
		}
	}

	std::string PassageId(const std::string &property) {
		bool is_next = false;
		for (const auto &token : operands) {
			if (is_next && token.getType() == QPDFTokenizer::tt_integer) {
				return token.getValue();
			}
			is_next = token.getValue() == "/MCID" || (is_next && token.getType() == QPDFTokenizer::tt_space);
		}
		auto id = Resource("/Properties", property).getKeyIfDict("/MCID");
		return id.isInteger() ? std::to_string(id.getIntValue()) : std::string();
	}

	void ClosePassage() {
		if (open_passages.empty()) {
			return;
		}
		const auto passage = open_passages.back();
		open_passages.pop_back();
		if (cursor.removed != passage.removed_before) {
			changed.changed.insert(passage.number);
			if (SpeaksForContent(Resource("/Properties", passage.property))) {
				changed.property.insert(passage.property);
			}
		}
	}
};

struct RedactedStream {
	std::string content;
	QPDFObjectHandle resources;
	int unsaved_restores = 0;
	int unrestored_saves = 0;
};

RedactedStream RedactStream(QPDF &doc, QPDFPageObjectHelper &page_or_form, QPDFObjectHandle resources,
                            StringCursor &cursor, int depth) {
	const auto start = cursor.next;
	const ContentMemory content_memory(page_or_form);
	SpokenPassages silenced;
	for (bool is_first = true;; is_first = false) {
		cursor.next = start;
		ContentRedactor redactor(doc, resources, cursor, depth, silenced);
		RedactedStream redacted;
		Pl_String collector("redacted content", nullptr, redacted.content);
		page_or_form.filterContents(&redactor, &collector);
		if (is_first && !redactor.Changed().changed.empty()) {
			silenced = redactor.Changed();
			continue;
		}
		redacted.resources = redactor.UsedResources();
		redacted.unsaved_restores = redactor.UnsavedRestores();
		redacted.unrestored_saves = redactor.UnrestoredSaves();
		return redacted;
	}
}

QPDFObjectHandle RedactForm(QPDF &doc, QPDFObjectHandle form, QPDFObjectHandle resources, StringCursor &cursor,
                            int depth) {
	if (depth > MAX_FORM_DEPTH) {
		throw std::runtime_error("the page nests its forms too deeply");
	}
	auto own = form.getDict().getKey("/Resources");
	QPDFPageObjectHelper helper(form);
	const auto redacted = RedactStream(doc, helper, own.isDictionary() ? own : resources, cursor, depth);
	auto copy = QPDFObjectHandle::newStream(&doc, redacted.content);
	auto dict = copy.getDict();
	for (const char *key : {"/Type", "/Subtype", "/FormType", "/BBox", "/Matrix", "/Group", "/OC"}) {
		if (form.getDict().hasKey(key)) {
			dict.replaceKey(key, form.getDict().getKey(key));
		}
	}
	dict.replaceKey("/Resources", redacted.resources);
	return copy;
}

} // namespace

void RedactPageContent(QPDF &doc, QPDFPageObjectHelper &page, const std::vector<RedactedString> &strings,
                       const std::vector<RedactBar> &bars) {
	StringCursor cursor {strings, 0, 0};
	const auto redacted = RedactStream(doc, page, page.getAttribute("/Resources", false), cursor, 0);
	if (cursor.next != strings.size()) {
		throw std::runtime_error("the page draws text outside its content streams");
	}
	// The bars go on top, in the page's own coordinates.
	std::string framed;
	for (int i = 0; i <= redacted.unsaved_restores; i++) {
		framed += "q ";
	}
	framed += redacted.content + "\n";
	for (int i = 0; i <= redacted.unrestored_saves; i++) {
		framed += "Q ";
	}
	framed += "\n/Artifact BMC q 0 0 0 rg\n";
	for (const auto &bar : bars) {
		framed += Num(bar.x) + " " + Num(bar.y) + " " + Num(bar.w) + " " + Num(bar.h) + " re\n";
	}
	framed += "f Q EMC\n";
	auto object = page.getObjectHandle();
	object.replaceKey("/Resources", redacted.resources);
	object.replaceKey("/Contents", doc.makeIndirectObject(QPDFObjectHandle::newStream(&doc, framed)));
}

} // namespace pdf_qpdf
