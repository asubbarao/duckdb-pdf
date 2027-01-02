// Text in Helvetica in a qpdf document, and drawing on top of its pages; see qpdf_text.hpp.
#include "qpdf_text.hpp"
#include "pdf_interrupt.hpp"
#include "qpdf_guard.hpp"
#include "qpdf_internal.hpp"
#include "winansi.hpp"

#include <qpdf/Pl_Buffer.hh>
#include <qpdf/QPDFTokenizer.hh>
#include <qpdf/QUtil.hh>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <stdexcept>

namespace pdf_qpdf {

using pdf_text::NextLetter;
using pdf_text::TextFont;

std::string Printable(const std::string &text, const char *field) {
	std::string out;
	const auto error = pdf_text::PrintableText(text, field, out);
	if (!error.empty()) {
		throw std::runtime_error(error);
	}
	return out;
}

static const TextFont &FontFor(bool bold) {
	return bold ? TextFont::Bold() : TextFont::Regular();
}

DocumentFonts::DocumentFonts(QPDF &doc_p) : doc(doc_p) {
	auto intents = doc.getRoot().getKey("/OutputIntents");
	for (int i = 0; intents.isArray() && i < intents.getArrayNItems(); i++) {
		embed_all = embed_all || intents.getArrayItem(i).getKeyIfDict("/S").isNameAndEquals("/GTS_PDFA1");
	}
}

DocumentFonts::Embedded &DocumentFonts::NewFont(bool bold) {
	Embedded font;
	font.bold = bold;
	font.dict = doc.makeIndirectObject(QPDFObjectHandle::newDictionary());
	embedded.push_back(std::move(font));
	return embedded.back();
}

// A line that WinAnsiEncoding covers is set in the Helvetica of the viewer. Any other is set in embedded fonts as a
// whole, so that its letters match.
std::vector<DocumentFonts::Run> DocumentFonts::Encode(const std::string &text, bool bold) {
	static const char *const STANDARD_NAMES[] = {"/Helvetica", "/HelveticaBold"};
	static const char *const EMBEDDED_NAMES[] = {"/Sans", "/SansBold"};
	std::vector<uint32_t> letters;
	bool winansi = !embed_all;
	uint32_t letter;
	for (size_t pos = 0; pos < text.size() && NextLetter(text, pos, letter);) {
		letters.push_back(letter);
		winansi = winansi && pdf_winansi::Cp1252Byte(letter) != 0;
	}
	std::vector<Run> runs;
	if (winansi) {
		auto &font = standard[bold];
		if (!font) {
			font = QPDFObjectHandle::parse("<< /Type /Font /Subtype /Type1 /Encoding /WinAnsiEncoding >>");
			font.replaceKey("/BaseFont", QPDFObjectHandle::newName("/" + FontFor(bold).Name()));
			font = doc.makeIndirectObject(font);
		}
		runs.push_back({font, STANDARD_NAMES[bold], std::string()});
		for (auto cp : letters) {
			runs.back().codes += static_cast<char>(pdf_winansi::Cp1252Byte(cp));
		}
		return runs;
	}
	size_t current = embedded.size();
	for (auto cp : letters) {
		size_t index;
		char code;
		if (cp < 0x80) {
			// In the font of the letters around it, else in any of this weight.
			index = current;
			for (size_t i = 0; index == embedded.size() && i < embedded.size(); i++) {
				index = embedded[i].bold == bold ? i : index;
			}
			if (index == embedded.size()) {
				NewFont(bold);
			}
			code = static_cast<char>(cp);
		} else {
			auto place = places.find({bold, cp});
			if (place == places.end()) {
				size_t last = embedded.size();
				for (size_t i = 0; i < embedded.size(); i++) {
					last = embedded[i].bold == bold && embedded[i].next_code < 256 ? i : last;
				}
				if (last == embedded.size()) {
					NewFont(bold);
				}
				const auto free_code = static_cast<char>(embedded[last].next_code++);
				place = places.insert({{bold, cp}, {last, free_code}}).first;
			}
			index = place->second.first;
			code = place->second.second;
		}
		auto &font = embedded[index];
		font.letters[static_cast<unsigned char>(code)] = cp;
		if (runs.empty() || index != current) {
			runs.push_back({font.dict, EMBEDDED_NAMES[bold], std::string()});
			current = index;
		}
		runs.back().codes += code;
	}
	return runs;
}

std::string DocumentFonts::Show(const std::string &text, double size, bool bold, QPDFObjectHandle fonts) {
	std::string out;
	for (auto &run : Encode(text, bold)) {
		out +=
		    AddResource(fonts, run.name, run.font) + " " + Num(size) + " Tf (" + EscapePdfLiteral(run.codes) + ") Tj\n";
	}
	return out;
}

std::string DocumentFonts::Show(double x, double y, const std::string &text, double size, bool bold,
                                QPDFObjectHandle fonts) {
	return "1 0 0 1 " + Num(x) + " " + Num(y) + " Tm " + Show(text, size, bold, fonts);
}

static std::string Hex(uint32_t value, int digits) {
	char out[16];
	std::snprintf(out, sizeof(out), "%0*X", digits, static_cast<unsigned>(value));
	return out;
}

void DocumentFonts::Write(Embedded &font) {
	auto &face = FontFor(font.bold);
	std::set<std::string> glyphs;
	auto widths = QPDFObjectHandle::newArray();
	auto differences = QPDFObjectHandle::newArray();
	std::string glyph_list, mappings;
	int first = 255, last = 0, mapping_count = 0;
	for (int code = 0; code < 256; code++) {
		if (font.letters[code] != 0) {
			first = std::min(first, code);
			last = code;
		}
	}
	for (int code = first; code <= last; code++) {
		const auto letter = font.letters[code];
		widths.appendItem(QPDFObjectHandle::newInteger(letter ? std::lround(face.Width(letter) * 1000) : 0));
		if (letter == 0) {
			continue;
		}
		const auto name = "/" + face.GlyphName(letter);
		if (code >= FIRST_FREE_CODE) {
			if (differences.getArrayNItems() == 0) {
				differences.appendItem(QPDFObjectHandle::newInteger(code));
			}
			differences.appendItem(QPDFObjectHandle::newName(name));
		}
		if (glyphs.insert(face.GlyphName(letter)).second) {
			glyph_list += name;
		}
		// At most 100 in one block.
		if (mapping_count % 100 == 0) {
			mappings += mapping_count ? "endbfchar\n%\n" : "%\n";
		}
		mappings += "<" + Hex(static_cast<uint32_t>(code), 2) + "> <" + Hex(letter, 4) + ">\n";
		mapping_count++;
	}
	std::string to_unicode = "/CIDInit /ProcSet findresource begin\n12 dict begin\nbegincmap\n"
	                         "/CIDSystemInfo << /Registry (Adobe) /Ordering (UCS) /Supplement 0 >> def\n"
	                         "/CMapName /Adobe-Identity-UCS def\n/CMapType 2 def\n"
	                         "1 begincodespacerange\n<00> <FF>\nendcodespacerange\n";
	for (int left = mapping_count; left > 0; left -= 100) {
		const auto mark = mappings.find("%\n");
		mappings.replace(mark, 2, std::to_string(std::min(left, 100)) + " beginbfchar\n");
	}
	to_unicode += mappings + "endbfchar\nendcmap\nCMapName currentdict /CMap defineresource pop\nend\nend\n";

	const auto program = face.Subset(glyphs);
	auto file = doc.newStream(program.bytes);
	file.getDict().replaceKey("/Length1", QPDFObjectHandle::newInteger(static_cast<long long>(program.clear_length)));
	file.getDict().replaceKey("/Length2",
	                          QPDFObjectHandle::newInteger(static_cast<long long>(program.encrypted_length)));
	file.getDict().replaceKey("/Length3", QPDFObjectHandle::newInteger(0));

	// Six letters that differ between the fonts of a document mark a subset.
	std::string tag = "AAAAAA";
	auto number =
	    static_cast<size_t>(std::find_if(embedded.begin(), embedded.end(),
	                                     [&](const Embedded &other) { return other.dict.isSameObjectAs(font.dict); }) -
	                        embedded.begin());
	for (size_t i = tag.size(); i-- > 0; number /= 26) {
		tag[i] = static_cast<char>('A' + number % 26);
	}
	const auto base = QPDFObjectHandle::newName("/" + tag + "+" + face.EmbeddedName());
	// The box and heights of the bundled faces, rounded outwards.
	auto descriptor = QPDFObjectHandle::parse("<< /Type /FontDescriptor /Flags 32 /FontBBox [-210 -307 1069 1075] "
	                                          "/ItalicAngle 0 /Ascent 953 /Descent -285 /CapHeight 729 >>");
	descriptor.replaceKey("/FontName", base);
	descriptor.replaceKey("/StemV", QPDFObjectHandle::newInteger(font.bold ? 139 : 93));
	descriptor.replaceKey("/CharSet", QPDFObjectHandle::newString(glyph_list));
	descriptor.replaceKey("/FontFile", file);

	auto encoding = QPDFObjectHandle::parse("<< /Type /Encoding /BaseEncoding /WinAnsiEncoding >>");
	if (differences.getArrayNItems() > 0) {
		encoding.replaceKey("/Differences", differences);
	}
	auto dict = font.dict;
	dict.replaceKey("/Type", QPDFObjectHandle::newName("/Font"));
	dict.replaceKey("/Subtype", QPDFObjectHandle::newName("/Type1"));
	dict.replaceKey("/BaseFont", base);
	dict.replaceKey("/Encoding", encoding);
	dict.replaceKey("/FirstChar", QPDFObjectHandle::newInteger(first));
	dict.replaceKey("/LastChar", QPDFObjectHandle::newInteger(last));
	dict.replaceKey("/Widths", widths);
	dict.replaceKey("/FontDescriptor", doc.makeIndirectObject(descriptor));
	dict.replaceKey("/ToUnicode", doc.newStream(to_unicode));
}

void DocumentFonts::Finish() {
	for (auto &font : embedded) {
		Write(font);
	}
}

//===--------------------------------------------------------------------===//
// Pages
//===--------------------------------------------------------------------===//

QPDFObjectHandle OwnResources(QPDFPageObjectHelper &page, const std::string &kind) {
	auto resources = page.getAttribute("/Resources", true);
	if (!resources.isDictionary()) {
		resources = QPDFObjectHandle::newDictionary();
		page.getObjectHandle().replaceKey("/Resources", resources);
	}
	auto old = resources.getKey(kind);
	auto own = old.isDictionary() ? old.shallowCopy() : QPDFObjectHandle::newDictionary();
	resources.replaceKey(kind, own);
	return own;
}

std::string AddResource(QPDFObjectHandle resources, const std::string &name, QPDFObjectHandle object) {
	std::string key = name;
	for (int suffix = 1; resources.hasKey(key); suffix++) {
		if (resources.getKey(key).isSameObjectAs(object)) {
			return key;
		}
		key = name + std::to_string(suffix);
	}
	resources.replaceKey(key, object);
	return key;
}

QPDFObjectHandle NewForm(QPDF &doc, const std::string &content, double width, double height) {
	auto form = doc.newStream(content);
	auto dict = form.getDict();
	dict.replaceKey("/Type", QPDFObjectHandle::newName("/XObject"));
	dict.replaceKey("/Subtype", QPDFObjectHandle::newName("/Form"));
	dict.replaceKey("/BBox", QPDFObjectHandle::newArray(QPDFObjectHandle::Rectangle(0, 0, width, height)));
	dict.replaceKey("/Resources", QPDFObjectHandle::newDictionary());
	return form;
}

namespace {

class BalanceFilter : public QPDFObjectHandle::TokenFilter {
public:
	void handleToken(const QPDFTokenizer::Token &token) override {
		if (++tokens % 65536 == 0) {
			pdf_interrupt::Check();
		}
		if (token.getType() == QPDFTokenizer::tt_bad) {
			// Such as a string without an end, which would take in whatever follows it.
			dropped = true;
			return;
		}
		if (token.getType() != QPDFTokenizer::tt_word || !Drops(token.getValue())) {
			writeToken(token);
			return;
		}
		dropped = true;
	}

	std::string Closing() const {
		std::string out;
		for (auto open = opened.rbegin(); open != opened.rend(); ++open) {
			out += *open == 'q' ? " Q" : *open == 'B' ? " ET" : " EMC";
		}
		return out.empty() ? out : out.substr(1) + "\n";
	}

	bool dropped = false;

private:
	size_t tokens = 0; // read so far

	bool Drops(const std::string &op) {
		if (op == "q" || op == "BT" || op == "BMC" || op == "BDC") {
			opened.push_back(op == "q" ? 'q' : op == "BT" ? 'B' : 'M');
			return false;
		}
		const char closes = op == "Q" ? 'q' : op == "ET" ? 'B' : op == "EMC" ? 'M' : 0;
		if (closes == 0) {
			return false;
		}
		// Marked content may overlap the others, so this need not be the last one opened.
		const auto match = std::find(opened.rbegin(), opened.rend(), closes);
		if (match == opened.rend()) {
			return true;
		}
		opened.erase(std::next(match).base());
		return false;
	}

	std::string opened;
};

} // namespace

void BalanceContent(QPDF &doc, QPDFPageObjectHelper &page) {
	BalanceFilter filter;
	const ContentMemory content_memory(page);
	Pl_Buffer balanced("balanced content");
	try {
		page.filterContents(&filter, &balanced);
	} catch (const std::exception &) {
		pdf_interrupt::Check(); // a cancelled query looks like damage
		return;                 // content that cannot be decoded is not drawn either
	}
	const auto closing = filter.Closing();
	if (filter.dropped) {
		page.getObjectHandle().replaceKey("/Contents", doc.newStream(balanced.getString() + "\n" + closing));
	} else if (!closing.empty()) {
		page.addPageContents(doc.newStream("\n" + closing), false);
	}
}

void DrawOnTop(QPDF &doc, QPDFPageObjectHelper &page, const std::string &drawing) {
	BalanceContent(doc, page);
	page.addPageContents(doc.newStream("q\n"), true);
	page.addPageContents(doc.newStream("\nQ\n" + drawing), false);
}

} // namespace pdf_qpdf
