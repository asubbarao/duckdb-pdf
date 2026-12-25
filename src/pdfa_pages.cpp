// Runs the content streams of each page to find what they really use, and checks that against PDF/A.
#include "pdf_interrupt.hpp"
#include "qpdf_guard.hpp"
#include "pdfa_content.hpp"
#include "pdfa_lexer.hpp"

#include <qpdf/Buffer.hh>
#include <qpdf/QPDFPageDocumentHelper.hh>
#include <qpdf/QPDFPageObjectHelper.hh>

#include <cmath>

namespace pdf_pdfa {

static const Rule KNOWN_OPERATORS = {"6.2.10", "6.2.2",
                                     "Content streams use only operators that the PDF standard defines"};
static const Rule OWN_RESOURCES = {nullptr, "6.2.2", "A content stream names what it uses in its own Resources"};
static const Rule SAVE_DEPTH = {"6.1.12", "6.1.13", "Graphics states are saved at most 28 deep"};
static const Rule RENDERING_INTENT = {"6.2.9", "6.2.6", "A rendering intent is one of the four standard ones"};
static const Rule NO_INLINE_LZW = {"6.1.10", "6.1.10", "An inline image uses a permitted filter"};
static const Rule NO_ALTERNATES = {"6.2.4", "6.2.8", "An image has no Alternates"};
static const Rule NO_OPI = {"6.2.4", "6.2.8", "An image has no OPI entry"};
static const Rule NO_INTERPOLATE = {"6.2.4", "6.2.8", "An image is not interpolated"};
static const Rule IMAGE_BITS = {"6.2.4", "6.2.8",
                                "An image has 1, 2, 4 or 8 bits per component (from part 2 on also 16)"};
static const Rule JPEG2000 = {nullptr, "6.2.8.3", "A JPEG 2000 image has permitted channels, depth and colour data"};
static const Rule NO_FORM_POSTSCRIPT = {"6.2.5", "6.2.9", "A form has no PostScript and no OPI entry"};
static const Rule NO_REFERENCE = {"6.2.6", "6.2.9", "There are no reference XObjects"};
static const Rule NO_POSTSCRIPT = {"6.2.7", "6.2.9", "There are no PostScript XObjects"};
static const Rule NO_TRANSFER = {"6.2.8", "6.2.5", "A graphics state has no transfer function"};
static const Rule NO_HALFTONE_PHASE = {nullptr, "6.2.5", "A graphics state has no HTP entry"};
static const Rule HALFTONE = {nullptr, "6.2.5",
                              "A halftone has type 1 or 5, no name, and no needless transfer function"};
static const Rule BLEND_MODE = {nullptr, "6.2.10", "Blend modes are those of the PDF standard"};
static const Rule GROUP_COLOR = {nullptr, "6.2.10",
                                 "A page with transparency has an output profile or a group colour space"};
static const Rule NO_TRANSPARENCY = {"6.4", nullptr, "There is no transparency"};

namespace {

struct State {
	QPDFObjectHandle fill = QPDFObjectHandle::newName("/DeviceGray");
	QPDFObjectHandle stroke = QPDFObjectHandle::newName("/DeviceGray");
	QPDFObjectHandle font = QPDFObjectHandle::newNull();
	long long render_mode = 0;
	bool overprint_fill = false;
	bool overprint_stroke = false;
	long long overprint_mode = 0;
};

// One content stream: a page, a form, a pattern, a glyph of a Type 3 font or an appearance.
struct Scope {
	QPDFObjectHandle resources; // its own
	QPDFObjectHandle inherited; // what a viewer falls back on
};

class PageChecker {
public:
	explicit PageChecker(Checker &checker) : checker(checker), colors(checker), fonts(checker) {
	}

	void CheckPage(QPDFPageObjectHelper &page, int number);

private:
	void Run(const std::string &content, Scope scope, State state, int depth);
	void RunForm(QPDFObjectHandle form, const Scope &outer, const State &state, int depth);
	void Operator(const std::string &name, const std::vector<Token> &operands, const Scope &scope,
	              std::vector<State> &states, int depth);
	QPDFObjectHandle Find(const Scope &scope, const std::string &category, const std::vector<Token> &operands);
	void Paint(const Scope &scope, const State &state, bool fill, bool stroke);
	void SetColorSpace(QPDFObjectHandle &space, const Scope &scope, const std::vector<Token> &operands);
	void SetPattern(QPDFObjectHandle &space, const Scope &scope, const std::vector<Token> &operands, const State &state,
	                int depth);
	void ApplyState(QPDFObjectHandle dict, const Scope &scope, State &state, int depth);
	void CheckHalftone(QPDFObjectHandle halftone, const std::string &colorant, bool is_part = false);
	void CheckIntent(const std::string &intent, QPDFObjectHandle where);
	void Transparent(const std::string &why, QPDFObjectHandle where);
	void ShowText(const std::string &text, const Scope &scope, const State &state, int depth);
	void DrawObject(QPDFObjectHandle object, const Scope &scope, const State &state, int depth);
	void CheckImage(QPDFObjectHandle image, const Scope &scope, const State &state);
	void CheckJpeg2000(QPDFObjectHandle image);
	void InlineImage(Lexer &lexer, const Scope &scope, const State &state);

	Checker &checker;
	ColorChecker colors;
	FontChecker fonts;
	int page = 0;
	bool transparent = false;
	size_t tokens = 0;         // read so far
	std::set<QPDFObjGen> seen; // forms, patterns and images already looked at
};

std::string StreamText(QPDFObjectHandle stream) {
	return pdf_qpdf::StreamData(stream).Bytes();
}

QPDFObjectHandle PageChecker::Find(const Scope &scope, const std::string &category,
                                   const std::vector<Token> &operands) {
	if (operands.empty() || operands.back().kind != Token::Name) {
		return QPDFObjectHandle::newNull();
	}
	const std::string name = "/" + operands.back().text;
	auto own = scope.resources;
	auto found = own.getKeyIfDict(category).getKeyIfDict(name);
	if (!found.isNull()) {
		return found;
	}
	auto fallback = scope.inherited;
	found = fallback.getKeyIfDict(category).getKeyIfDict(name);
	if (!found.isNull()) {
		checker.Broken(OWN_RESOURCES, category + " " + name, 0, page);
	}
	return found;
}

void PageChecker::Transparent(const std::string &why, QPDFObjectHandle where) {
	transparent = true;
	checker.Broken(NO_TRANSPARENCY, why, where, page);
}

void PageChecker::CheckIntent(const std::string &intent, QPDFObjectHandle where) {
	if (intent != "RelativeColorimetric" && intent != "AbsoluteColorimetric" && intent != "Perceptual" &&
	    intent != "Saturation") {
		checker.Broken(RENDERING_INTENT, intent, where, page);
	}
}

// The committee behind the standard ruled that a colour counts when it is set, even if nothing is
// painted with it (resolutions A011 and A015). Painting is checked as well: a page starts with grey
// that nobody set, and overprinting matters only there.
void PageChecker::Paint(const Scope &scope, const State &state, bool fill, bool stroke) {
	if (fill) {
		colors.Use(state.fill, scope.resources, page, {state.overprint_fill, state.overprint_mode});
	}
	if (stroke) {
		colors.Use(state.stroke, scope.resources, page, {state.overprint_stroke, state.overprint_mode});
	}
}

void PageChecker::SetColorSpace(QPDFObjectHandle &space, const Scope &scope, const std::vector<Token> &operands) {
	if (operands.empty() || operands.back().kind != Token::Name) {
		return;
	}
	const std::string &name = operands.back().text;
	if (name == "DeviceGray" || name == "DeviceRGB" || name == "DeviceCMYK" || name == "Pattern") {
		space = QPDFObjectHandle::newName("/" + name);
	} else {
		space = Find(scope, "/ColorSpace", operands);
	}
	colors.Use(space, scope.resources, page, {});
}

void PageChecker::SetPattern(QPDFObjectHandle &space, const Scope &scope, const std::vector<Token> &operands,
                             const State &state, int depth) {
	const bool is_pattern = space.isNameAndEquals("/Pattern") || (space.isArray() && space.getArrayNItems() > 0 &&
	                                                              space.getArrayItem(0).isNameAndEquals("/Pattern"));
	if (!is_pattern) {
		return;
	}
	auto pattern = Find(scope, "/Pattern", operands);
	if (pattern.isStream()) {
		if (seen.insert(pattern.getObjGen()).second) {
			Run(StreamText(pattern), {pattern.getDict().getKey("/Resources"), scope.resources}, State(), depth + 1);
		}
	} else if (pattern.isDictionary()) {
		colors.Use(pattern.getKey("/Shading").getKeyIfDict("/ColorSpace"), scope.resources, page, {});
		auto shading = pattern.getKey("/Shading");
		if (shading.isStream()) {
			colors.Use(shading.getDict().getKey("/ColorSpace"), scope.resources, page, {});
		}
		State copy = state;
		ApplyState(pattern.getKey("/ExtGState"), scope, copy, depth);
	}
}

// A halftone of type 5 holds one for each colorant, which cannot be of type 5 themselves.
void PageChecker::CheckHalftone(QPDFObjectHandle halftone, const std::string &colorant, bool is_part) {
	auto dict = halftone.isStream() ? halftone.getDict() : halftone;
	if (!dict.isDictionary()) {
		return;
	}
	auto type = dict.getKey("/HalftoneType");
	const long long kind = type.isInteger() ? type.getIntValue() : 0;
	if (kind != 1 && kind != 5) {
		checker.Broken(HALFTONE, "type " + type.unparse(), halftone, page);
	}
	if (dict.hasKey("/HalftoneName")) {
		checker.Broken(HALFTONE, "has HalftoneName", halftone, page);
	}
	const bool process = colorant.empty() || colorant == "/Cyan" || colorant == "/Magenta" || colorant == "/Yellow" ||
	                     colorant == "/Black";
	if (colorant != "/Default" && dict.hasKey("/TransferFunction") == process) {
		checker.Broken(HALFTONE, process ? "has TransferFunction" : "no TransferFunction for " + colorant, halftone,
		               page);
	}
	if (kind == 5 && !is_part) {
		for (auto &entry : dict.getDictAsMap()) {
			if (entry.second.isDictionary() || entry.second.isStream()) {
				CheckHalftone(entry.second, entry.first, true);
			}
		}
	}
}

bool IsStandardBlendMode(const std::string &mode) {
	static const std::set<std::string> modes = {"/Normal",    "/Compatible", "/Multiply",   "/Screen",    "/Overlay",
	                                            "/Darken",    "/Lighten",    "/ColorDodge", "/ColorBurn", "/HardLight",
	                                            "/SoftLight", "/Difference", "/Exclusion",  "/Hue",       "/Saturation",
	                                            "/Color",     "/Luminosity"};
	return modes.count(mode) > 0;
}

void PageChecker::ApplyState(QPDFObjectHandle dict, const Scope &scope, State &state, int depth) {
	if (!dict.isDictionary()) {
		return;
	}
	if (dict.hasKey("/TR")) {
		checker.Broken(NO_TRANSFER, "has TR", dict, page);
	}
	if (dict.hasKey("/TR2") && !dict.getKey("/TR2").isNameAndEquals("/Default")) {
		checker.Broken(NO_TRANSFER, "has TR2", dict, page);
	}
	if (dict.hasKey("/HTP")) {
		checker.Broken(NO_HALFTONE_PHASE, "has HTP", dict, page);
	}
	CheckHalftone(dict.getKey("/HT"), "");
	if (dict.getKey("/RI").isName()) {
		CheckIntent(dict.getKey("/RI").getName().substr(1), dict);
	}
	auto blend = dict.getKey("/BM");
	for (auto &mode : blend.isArray() ? blend.getArrayAsVector() : std::vector<QPDFObjectHandle> {blend}) {
		if (mode.isNull()) {
			continue;
		}
		if (!mode.isName() || !IsStandardBlendMode(mode.getName())) {
			checker.Broken(BLEND_MODE, mode.unparse(), dict, page);
		}
		if (!mode.isNameAndEquals("/Normal") && !mode.isNameAndEquals("/Compatible")) {
			Transparent("blend mode " + mode.unparse(), dict);
		}
	}
	for (const char *key : {"/CA", "/ca"}) {
		auto opacity = dict.getKey(key);
		if (opacity.isNumber() && std::fabs(opacity.getNumericValue() - 1.0) > 0.000001) {
			Transparent(std::string(key) + " " + opacity.unparse(), dict);
		}
	}
	auto mask = dict.getKey("/SMask");
	if (!mask.isNull() && !mask.isNameAndEquals("/None")) {
		Transparent("SMask", dict);
		auto group = mask.getKeyIfDict("/G");
		if (group.isStream()) {
			RunForm(group, scope, State(), depth + 1);
		}
	}
	auto flag = [&](const char *key, bool &value) {
		if (dict.getKey(key).isBool()) {
			value = dict.getKey(key).getBoolValue();
		}
	};
	flag("/OP", state.overprint_stroke);
	flag(dict.hasKey("/op") ? "/op" : "/OP", state.overprint_fill);
	if (dict.getKey("/OPM").isInteger()) {
		state.overprint_mode = dict.getKey("/OPM").getIntValue();
	}
	auto font = dict.getKey("/Font");
	if (font.isArray() && font.getArrayNItems() > 0) {
		state.font = font.getArrayItem(0);
	}
}

void PageChecker::ShowText(const std::string &text, const Scope &scope, const State &state, int depth) {
	const bool invisible = state.render_mode == 3 || state.render_mode == 7;
	const bool first_use = fonts.Show(state.font, text, state.render_mode == 3, page);
	auto font = state.font;
	if (font.isDictionary() && font.getKey("/Subtype").isNameAndEquals("/Type3")) {
		if (first_use) {
			for (auto &glyph : font.getKey("/CharProcs").getDictAsMap()) {
				if (glyph.second.isStream()) {
					Run(StreamText(glyph.second), {font.getKey("/Resources"), scope.resources}, state, depth + 1);
				}
			}
		}
		return;
	}
	if (!invisible && !text.empty()) {
		const long long mode = state.render_mode % 4;
		Paint(scope, state, mode == 0 || mode == 2, mode == 1 || mode == 2);
	}
}

// Walks the boxes of a JP2 file up to the colour and header data.
void PageChecker::CheckJpeg2000(QPDFObjectHandle image) {
	const auto raw = image.getRawStreamData();
	const std::string data(reinterpret_cast<const char *>(raw->getBuffer()), raw->getSize());
	auto number = [&](size_t at, int bytes) {
		unsigned long long value = 0;
		for (int i = 0; i < bytes; i++) {
			value = value * 256 + (at + i < data.size() ? static_cast<unsigned char>(data[at + i]) : 0);
		}
		return value;
	};
	int colors_found = 0, approximate = 0, first_method = 0;
	unsigned long long enumerated = 0;
	for (size_t at = 0, end = data.size(); at + 8 <= end;) {
		unsigned long long size = number(at, 4);
		size_t body = at + 8;
		if (size == 1) {
			size = number(at + 8, 8);
			body = at + 16;
		}
		if (size > end - at) {
			size = end - at;
		}
		const std::string kind = data.substr(at + 4, 4);
		if (kind == "jp2h") {
			at = body; // its boxes are inside
			continue;
		}
		if (kind == "ihdr") {
			const auto channels = number(body + 8, 2);
			const auto depth = number(body + 10, 1);
			if (channels != 1 && channels != 3 && channels != 4 && image.getDict().getKey("/SMaskInData").isNull()) {
				checker.Broken(JPEG2000, std::to_string(channels) + " channels", image, page);
			}
			if (depth != 255 && (depth & 127) + 1 > 38) {
				checker.Broken(JPEG2000, std::to_string((depth & 127) + 1) + " bits", image, page);
			}
		} else if (kind == "bpcc" && size > 8) {
			for (size_t i = body + 1; i < at + size; i++) {
				if (number(i, 1) != number(body, 1)) {
					checker.Broken(JPEG2000, "channels of different depth", image, page);
				}
			}
		} else if (kind == "colr") {
			const int method = static_cast<int>(number(body, 1));
			approximate += number(body + 2, 1) == 1;
			if (colors_found++ == 0 || number(body + 2, 1) == 1) {
				first_method = method;
				enumerated = method == 1 ? number(body + 3, 4) : 0;
			}
		} else if (kind == "jp2c" || size < 8) {
			break;
		}
		at += size;
	}
	if (!image.getDict().getKey("/ColorSpace").isNull() || colors_found == 0) {
		return;
	}
	if (colors_found > 1 && approximate != 1) {
		checker.Broken(JPEG2000, "several colour specifications, none marked as the best", image, page);
	}
	if (first_method < 1 || first_method > 3) {
		checker.Broken(JPEG2000, "colour method " + std::to_string(first_method), image, page);
	}
	if (enumerated == 19) {
		checker.Broken(JPEG2000, "CIEJab colours", image, page);
	}
	if (enumerated == 12) {
		colors.Use(QPDFObjectHandle::newName("/DeviceCMYK"), QPDFObjectHandle::newNull(), page, {});
	}
}

void PageChecker::CheckImage(QPDFObjectHandle image, const Scope &scope, const State &state) {
	auto dict = image.getDict();
	if (dict.hasKey("/Alternates")) {
		checker.Broken(NO_ALTERNATES, "has Alternates", image, page);
	}
	if (dict.hasKey("/OPI")) {
		checker.Broken(NO_OPI, "has OPI", image, page);
	}
	auto interpolate = dict.getKey("/Interpolate");
	if (interpolate.isBool() && interpolate.getBoolValue()) {
		checker.Broken(NO_INTERPOLATE, "Interpolate true", image, page);
	}
	if (dict.getKey("/Intent").isName()) {
		CheckIntent(dict.getKey("/Intent").getName().substr(1), image);
	}
	auto stencil = dict.getKey("/ImageMask");
	const bool is_stencil = stencil.isBool() && stencil.getBoolValue();
	auto bits = dict.getKey("/BitsPerComponent");
	if (bits.isInteger()) {
		const long long n = bits.getIntValue();
		if (is_stencil ? n != 1 : n != 1 && n != 2 && n != 4 && n != 8 && !(n == 16 && checker.part > 1)) {
			checker.Broken(IMAGE_BITS, std::to_string(n) + " bits", image, page);
		}
	}
	auto filter = dict.getKey("/Filter");
	const bool jpeg2000 = filter.isNameAndEquals("/JPXDecode") ||
	                      (filter.isArray() && filter.getArrayNItems() > 0 &&
	                       filter.getArrayItem(filter.getArrayNItems() - 1).isNameAndEquals("/JPXDecode"));
	if (jpeg2000 && checker.part > 1) {
		CheckJpeg2000(image);
	}
	if (is_stencil) {
		Paint(scope, state, true, false);
	} else {
		colors.Use(dict.getKey("/ColorSpace"), scope.resources, page, {state.overprint_fill, state.overprint_mode});
	}
	auto mask = dict.getKey("/SMask");
	auto mask_in_data = dict.getKey("/SMaskInData");
	if (dict.hasKey("/SMask") || (mask_in_data.isInteger() && mask_in_data.getIntValue() > 0)) {
		Transparent("image with SMask", image);
	}
	for (auto &part : {mask, dict.getKey("/Mask")}) {
		if (part.isStream() && seen.insert(part.getObjGen()).second) {
			auto part_bits = part.getDict().getKey("/BitsPerComponent");
			auto part_interpolate = part.getDict().getKey("/Interpolate");
			if (part_interpolate.isBool() && part_interpolate.getBoolValue()) {
				checker.Broken(NO_INTERPOLATE, "mask with Interpolate true", part, page);
			}
			auto part_stencil = part.getDict().getKey("/ImageMask");
			if (part_stencil.isBool() && part_stencil.getBoolValue() && part_bits.isInteger() &&
			    part_bits.getIntValue() != 1) {
				checker.Broken(IMAGE_BITS, "mask with " + part_bits.unparse() + " bits", part, page);
			}
		}
	}
}

void PageChecker::RunForm(QPDFObjectHandle form, const Scope &outer, const State &state, int depth) {
	auto dict = form.getDict();
	auto group = dict.getKey("/Group");
	if (group.isDictionary() && group.getKey("/S").isNameAndEquals("/Transparency")) {
		Transparent("form with a transparency group", form);
		colors.Use(group.getKey("/CS"), dict.getKey("/Resources"), page, {});
	}
	if (!seen.insert(form.getObjGen()).second) {
		return;
	}
	if (dict.hasKey("/PS") || dict.getKey("/Subtype2").isNameAndEquals("/PS")) {
		checker.Broken(NO_FORM_POSTSCRIPT, "PostScript form", form, page);
	}
	if (dict.hasKey("/OPI")) {
		checker.Broken(checker.part == 1 ? NO_OPI : NO_FORM_POSTSCRIPT, "has OPI", form, page);
	}
	if (dict.hasKey("/Ref")) {
		checker.Broken(NO_REFERENCE, "has Ref", form, page);
	}
	auto fallback = outer.resources.isDictionary() ? outer.resources : outer.inherited;
	Run(StreamText(form), {dict.getKey("/Resources"), fallback}, state, depth + 1);
}

void PageChecker::DrawObject(QPDFObjectHandle object, const Scope &scope, const State &state, int depth) {
	if (!object.isStream()) {
		return;
	}
	auto kind = object.getDict().getKey("/Subtype");
	if (kind.isNameAndEquals("/Image")) {
		CheckImage(object, scope, state);
	} else if (kind.isNameAndEquals("/PS")) {
		checker.Broken(NO_POSTSCRIPT, "Subtype PS", object, page);
	} else if (kind.isNameAndEquals("/Form")) {
		RunForm(object, scope, state, depth);
	}
}

void PageChecker::InlineImage(Lexer &lexer, const Scope &scope, const State &state) {
	std::map<std::string, std::vector<Token>> entries;
	std::string key;
	for (auto token = lexer.Next(); token.kind != Token::End && token.text != "ID"; token = lexer.Next()) {
		const bool in_array = !key.empty() && !entries[key].empty() && entries[key].front().kind == Token::ArrayOpen &&
		                      entries[key].back().kind != Token::ArrayClose;
		if (token.kind == Token::Name && (key.empty() || (!entries[key].empty() && !in_array))) {
			key = token.text;
			entries[key];
		} else {
			entries[key].push_back(token);
		}
	}
	auto value = [&](const char *brief, const char *full) {
		return entries.count(brief) ? entries[brief] : entries.count(full) ? entries[full] : std::vector<Token>();
	};
	static const std::set<std::string> filters = {"AHx", "ASCIIHexDecode", "A85", "ASCII85Decode",
	                                              "Fl",  "FlateDecode",    "RL",  "RunLengthDecode",
	                                              "CCF", "CCITTFaxDecode", "DCT", "DCTDecode"};
	for (auto &filter : value("F", "Filter")) {
		const bool lzw = filter.text == "LZW" || filter.text == "LZWDecode";
		if (filter.kind == Token::Name && (lzw || (checker.part > 1 && !filters.count(filter.text)))) {
			checker.Broken(NO_INLINE_LZW, filter.text, 0, page);
		}
	}
	const auto interpolate = value("I", "Interpolate");
	if (!interpolate.empty() && interpolate[0].text == "true") {
		checker.Broken(NO_INTERPOLATE, "inline image with I true", 0, page);
	}
	const auto intent = value("Intent", "Intent");
	if (!intent.empty()) {
		CheckIntent(intent[0].text, QPDFObjectHandle::newNull());
	}
	const auto stencil = value("IM", "ImageMask");
	const auto space = value("CS", "ColorSpace");
	if (!stencil.empty() && stencil[0].text == "true") {
		Paint(scope, state, true, false);
	} else if (!space.empty()) {
		static const std::map<std::string, std::string> brief = {
		    {"G", "/DeviceGray"}, {"RGB", "/DeviceRGB"}, {"CMYK", "/DeviceCMYK"}};
		// An array here is an indexed space: [/I /RGB 255 <...>].
		const Token &name = space[0].kind == Token::ArrayOpen && space.size() > 2 ? space[2] : space[0];
		const auto device = brief.find(name.text);
		auto used = device != brief.end()                    ? QPDFObjectHandle::newName(device->second)
		            : name.text.compare(0, 6, "Device") == 0 ? QPDFObjectHandle::newName("/" + name.text)
		                                                     : Find(scope, "/ColorSpace", {name});
		colors.Use(used, scope.resources, page, {state.overprint_fill, state.overprint_mode});
	}
	// The data ends at an EI that stands alone, with text after it.
	const auto &data = lexer.data;
	for (size_t at = data.find("EI", lexer.position); at != std::string::npos; at = data.find("EI", at + 1)) {
		const bool alone = IsSpace(data[at - 1]) && (at + 2 >= data.size() || IsSpace(data[at + 2]));
		bool text_follows = true;
		for (size_t i = at + 2; i < data.size() && i < at + 12; i++) {
			const auto c = static_cast<unsigned char>(data[i]);
			text_follows = text_follows && ((c >= 32 && c < 127) || IsSpace(data[i]));
		}
		if (alone && text_follows) {
			lexer.position = at + 2;
			return;
		}
	}
	lexer.position = data.size();
}

void PageChecker::Operator(const std::string &name, const std::vector<Token> &operands, const Scope &scope,
                           std::vector<State> &states, int depth) {
	static const std::set<std::string> known = {
	    "b",  "B",  "b*", "B*", "BDC", "BMC", "BT", "BX", "c",  "cm", "CS",  "cs",  "d",  "d0", "d1", "DP", "EMC", "ET",
	    "EX", "f",  "F",  "f*", "G",   "g",   "gs", "h",  "i",  "j",  "J",   "K",   "k",  "l",  "m",  "M",  "MP",  "n",
	    "q",  "Q",  "re", "RG", "rg",  "ri",  "s",  "S",  "SC", "sc", "SCN", "scn", "sh", "T*", "Tc", "Td", "TD",  "Tf",
	    "Tj", "TJ", "TL", "Tm", "Tr",  "Ts",  "Tw", "Tz", "v",  "w",  "W",   "W*",  "y",  "'",  "\"", "Do"};
	if (!known.count(name)) {
		checker.Broken(KNOWN_OPERATORS, name.substr(0, 40), 0, page);
		return;
	}
	State &state = states.back();
	if (name == "q") {
		states.push_back(states.back());
		if (states.size() - 1 > 28) {
			checker.Broken(SAVE_DEPTH, std::to_string(states.size() - 1) + " deep", 0, page);
		}
	} else if (name == "Q") {
		if (states.size() > 1) {
			states.pop_back();
		}
	} else if (name == "g" || name == "rg" || name == "k") {
		state.fill = QPDFObjectHandle::newName(name == "g"    ? "/DeviceGray"
		                                       : name == "rg" ? "/DeviceRGB"
		                                                      : "/DeviceCMYK");
		colors.Use(state.fill, scope.resources, page, {});
	} else if (name == "G" || name == "RG" || name == "K") {
		state.stroke = QPDFObjectHandle::newName(name == "G"    ? "/DeviceGray"
		                                         : name == "RG" ? "/DeviceRGB"
		                                                        : "/DeviceCMYK");
		colors.Use(state.stroke, scope.resources, page, {});
	} else if (name == "cs" || name == "CS") {
		SetColorSpace(name == "cs" ? state.fill : state.stroke, scope, operands);
	} else if (name == "scn" || name == "SCN") {
		SetPattern(name == "scn" ? state.fill : state.stroke, scope, operands, state, depth);
	} else if (name == "f" || name == "F" || name == "f*") {
		Paint(scope, state, true, false);
	} else if (name == "S" || name == "s") {
		Paint(scope, state, false, true);
	} else if (name == "B" || name == "B*" || name == "b" || name == "b*") {
		Paint(scope, state, true, true);
	} else if (name == "sh") {
		auto shading = Find(scope, "/Shading", operands);
		auto dict = shading.isStream() ? shading.getDict() : shading;
		colors.Use(dict.getKeyIfDict("/ColorSpace"), scope.resources, page,
		           {state.overprint_fill, state.overprint_mode});
	} else if (name == "gs") {
		ApplyState(Find(scope, "/ExtGState", operands), scope, state, depth);
	} else if (name == "ri" && !operands.empty()) {
		CheckIntent(operands.back().text, QPDFObjectHandle::newNull());
	} else if (name == "Tf" && operands.size() > 1) {
		state.font = Find(scope, "/Font", {operands[operands.size() - 2]});
	} else if (name == "Tr" && !operands.empty()) {
		state.render_mode = static_cast<long long>(operands.back().Number());
	} else if (name == "Tj" || name == "TJ" || name == "'" || name == "\"") {
		std::string text;
		for (auto &operand : operands) {
			if (operand.kind == Token::String || operand.kind == Token::HexString) {
				text += operand.text;
			}
		}
		ShowText(text, scope, state, depth);
	} else if (name == "Do") {
		DrawObject(Find(scope, "/XObject", operands), scope, state, depth);
	} else if (name == "BDC" || name == "DP") {
		if (operands.size() > 1) {
			Find(scope, "/Properties", operands);
		}
	}
}

void PageChecker::Run(const std::string &content, Scope scope, State state, int depth) {
	if (depth > 20) {
		return;
	}
	if (!scope.resources.isInitialized() || scope.resources.isNull()) {
		scope.resources = QPDFObjectHandle::newDictionary();
	}
	std::vector<State> states = {state};
	std::vector<Token> operands;
	Lexer lexer(content);
	for (auto token = lexer.Next(); token.kind != Token::End; token = lexer.Next()) {
		if (++tokens % 65536 == 0) {
			pdf_interrupt::Check();
		}
		CheckToken(checker, token, 0, page);
		if (token.kind != Token::Word || token.text == "true" || token.text == "false" || token.text == "null") {
			operands.push_back(token);
			continue;
		}
		if (token.text == "BI") {
			InlineImage(lexer, scope, states.back());
		} else {
			Operator(token.text, operands, scope, states, depth);
		}
		operands.clear();
	}
}

void PageChecker::CheckPage(QPDFPageObjectHelper &helper, int number) {
	page = number;
	transparent = false;
	seen.clear();
	auto object = helper.getObjectHandle();
	const pdf_qpdf::ContentMemory content_memory(helper);
	const Scope scope = {object.getKey("/Resources"), helper.getAttribute("/Resources", false)};
	std::string content;
	for (auto &stream : helper.getPageContents()) {
		content += StreamText(stream) + "\n";
	}
	Run(content, scope, State(), 0);
	auto annotations = object.getKey("/Annots");
	for (auto &annotation : annotations.isArray() ? annotations.getArrayAsVector() : std::vector<QPDFObjectHandle>()) {
		auto normal = annotation.getKeyIfDict("/AP").getKeyIfDict("/N");
		if (normal.isStream()) {
			RunForm(normal, Scope {QPDFObjectHandle::newNull(), QPDFObjectHandle::newNull()}, State(), 0);
		} else if (normal.isDictionary()) {
			for (auto &appearance : normal.getDictAsMap()) {
				if (appearance.second.isStream()) {
					RunForm(appearance.second, Scope {QPDFObjectHandle::newNull(), QPDFObjectHandle::newNull()},
					        State(), 0);
				}
			}
		}
	}
	auto group = object.getKey("/Group");
	if (group.isDictionary() && group.getKey("/S").isNameAndEquals("/Transparency")) {
		checker.Broken(NO_TRANSPARENCY, "page with a transparency group", object, page);
	}
	auto group_color = group.getKeyIfDict("/CS");
	if (!group_color.isNull()) {
		colors.Use(group_color, scope.resources, page, {});
	}
	if (transparent && checker.output_color.empty() && group_color.isNull()) {
		checker.Broken(GROUP_COLOR, "neither", object, page);
	}
}

} // namespace

void CheckPages(Checker &checker) {
	PageChecker pages(checker);
	int number = 0;
	for (auto &page : QPDFPageDocumentHelper(checker.doc).getAllPages()) {
		pdf_interrupt::Check();
		pages.CheckPage(page, ++number);
	}
}

} // namespace pdf_pdfa
