// PDF/A rules about the catalog, forms, optional content (layers) and annotations.
#include "pdfa_internal.hpp"

#include <qpdf/QPDFPageDocumentHelper.hh>
#include <qpdf/QPDFPageObjectHelper.hh>

#include <cmath>

namespace pdf_pdfa {

static const Rule NO_EXTRA_ACTIONS_CATALOG = {"6.6.2", "6.5.2", "The catalog has no additional actions (AA)"};
static const Rule NO_EXTRA_ACTIONS_PAGE = {nullptr, "6.5.2", "A page has no additional actions (AA)"};
static const Rule NO_EXTRA_ACTIONS_FIELD = {"6.6.2", "6.4.1", "A form field has no additional actions (AA)"};
static const Rule NO_ACTION_FIELD = {"6.6.1", "6.4.1", "A form field has no action"};
static const Rule NEED_APPEARANCES = {"6.9", "6.4.1", "NeedAppearances is not set"};
static const Rule NO_XFA = {nullptr, "6.4.2", "The form has no XFA"};
static const Rule NO_NEEDS_RENDERING = {nullptr, "6.4.2", "The catalog has no NeedsRendering"};
static const Rule NO_LAYERS = {"6.1.13", nullptr, "There is no optional content"};
static const Rule LAYER_NAME = {nullptr, "6.9", "Each layer configuration has a name of its own"};
static const Rule LAYER_ORDER = {nullptr, "6.9", "The Order of a layer configuration lists every layer"};
static const Rule LAYER_AS = {nullptr, "6.9", "A layer configuration has no AS entry"};
static const Rule PERMISSIONS = {nullptr, "6.1.12", "The permissions dictionary has only UR3 and DocMDP"};
static const Rule SIGNATURE_DIGEST = {nullptr, "6.1.12", "With DocMDP, signature references have no digest entries"};
static const Rule PAGE_SIZE = {nullptr, "6.1.13", "Page boxes are between 3 and 14400 units on each side"};
static const Rule ANNOTATION_TYPE = {"6.5.2", "6.3.1", "Annotations are of the permitted types"};
static const Rule ANNOTATION_OPAQUE = {"6.5.3", nullptr, "Annotations are fully opaque"};
static const Rule ANNOTATION_FLAGS = {"6.5.3", "6.3.2", "Annotations are printed and not hidden"};
static const Rule ANNOTATION_COLOR = {"6.5.3", nullptr, "Annotation colours need an RGB output profile"};
static const Rule APPEARANCE = {"6.9", "6.3.3", "An annotation or field has an appearance"};
static const Rule APPEARANCE_NORMAL = {"6.5.3", "6.3.3", "An appearance dictionary has only the N entry"};
static const Rule APPEARANCE_KIND = {"6.5.3", "6.3.3",
                                     "The normal appearance is a stream, or a dictionary of streams for a button"};

static void CheckFields(Checker &checker, QPDFObjectHandle fields) {
	std::set<QPDFObjGen> seen;
	std::vector<QPDFObjectHandle> pending = {fields};
	while (!pending.empty()) {
		auto list = pending.back();
		pending.pop_back();
		if (!list.isArray()) {
			continue;
		}
		std::vector<QPDFObjectHandle> below;
		for (auto &field : list.getArrayAsVector()) {
			if (!field.isDictionary() || (field.isIndirect() && !seen.insert(field.getObjGen()).second)) {
				continue;
			}
			if (field.hasKey("/AA")) {
				checker.Broken(NO_EXTRA_ACTIONS_FIELD, "has AA", field);
			}
			below.push_back(field.getKey("/Kids"));
		}
		pending.insert(pending.end(), below.rbegin(), below.rend());
	}
}

static void CheckForm(Checker &checker, QPDFObjectHandle form) {
	if (!form.isDictionary()) {
		return;
	}
	auto need = form.getKey("/NeedAppearances");
	if (need.isBool() && need.getBoolValue()) {
		checker.Broken(NEED_APPEARANCES, "NeedAppearances true", form);
	}
	if (form.hasKey("/XFA")) {
		checker.Broken(NO_XFA, "has XFA", form);
	}
	CheckFields(checker, form.getKey("/Fields"));
}

static void CollectLayers(QPDFObjectHandle order, std::set<QPDFObjGen> &listed, int depth) {
	if (!order.isArray() || depth > 100) {
		return;
	}
	for (auto &item : order.getArrayAsVector()) {
		if (item.isDictionary()) {
			listed.insert(item.getObjGen());
		}
		CollectLayers(item, listed, depth + 1);
	}
}

static void CheckLayers(Checker &checker, QPDFObjectHandle properties) {
	if (!properties.isDictionary()) {
		return;
	}
	checker.Broken(NO_LAYERS, "OCProperties in the catalog");
	std::vector<QPDFObjectHandle> configurations = {properties.getKey("/D")};
	if (properties.getKey("/Configs").isArray()) {
		for (auto &configuration : properties.getKey("/Configs").getArrayAsVector()) {
			configurations.push_back(configuration);
		}
	}
	std::set<std::string> names;
	for (auto &configuration : configurations) {
		if (!configuration.isDictionary()) {
			continue;
		}
		auto name = configuration.getKey("/Name");
		if (!name.isString() || name.getStringValue().empty()) {
			checker.Broken(LAYER_NAME, "no Name", configuration);
		} else if (!names.insert(name.getUTF8Value()).second) {
			checker.Broken(LAYER_NAME, "two are named " + name.getUTF8Value(), configuration);
		}
		if (configuration.hasKey("/AS")) {
			checker.Broken(LAYER_AS, "has AS", configuration);
		}
		if (configuration.hasKey("/Order") && properties.getKey("/OCGs").isArray()) {
			std::set<QPDFObjGen> listed;
			CollectLayers(configuration.getKey("/Order"), listed, 0);
			for (auto &layer : properties.getKey("/OCGs").getArrayAsVector()) {
				if (!listed.count(layer.getObjGen())) {
					checker.Broken(LAYER_ORDER, "a layer is not in Order", layer);
				}
			}
		}
	}
}

static void CheckPermissions(Checker &checker, QPDFObjectHandle permissions) {
	if (!permissions.isDictionary()) {
		return;
	}
	for (auto &key : permissions.getKeys()) {
		if (key != "/UR3" && key != "/DocMDP") {
			checker.Broken(PERMISSIONS, "has " + key, permissions);
		}
	}
	auto references = permissions.getKey("/DocMDP").getKeyIfDict("/Reference");
	if (!references.isArray()) {
		return;
	}
	for (auto &reference : references.getArrayAsVector()) {
		for (const char *key : {"/DigestLocation", "/DigestMethod", "/DigestValue"}) {
			if (reference.isDictionary() && reference.hasKey(key)) {
				checker.Broken(SIGNATURE_DIGEST, std::string("has ") + key, reference);
			}
		}
	}
}

static bool IsEmptyRectangle(QPDFObjectHandle rectangle) {
	if (!rectangle.isRectangle()) {
		return false;
	}
	const auto r = rectangle.getArrayAsRectangle();
	return r.llx == r.urx && r.lly == r.ury;
}

static void CheckAppearance(Checker &checker, QPDFObjectHandle annotation, const std::string &type, int page) {
	auto appearance = annotation.getKey("/AP");
	if (!appearance.isDictionary()) {
		const bool needed = checker.part == 1
		                        ? type == "/Widget"
		                        : type != "/Popup" && type != "/Link" && !IsEmptyRectangle(annotation.getKey("/Rect"));
		if (needed) {
			checker.Broken(APPEARANCE, type + " without AP", annotation, page);
		}
		return;
	}
	const auto keys = appearance.getKeys();
	if (keys.size() != 1 || !keys.count("/N")) {
		std::string found;
		for (auto &key : keys) {
			found += (found.empty() ? "" : " ") + key;
		}
		checker.Broken(APPEARANCE_NORMAL, "has " + (found.empty() ? std::string("nothing") : found), annotation, page);
		return;
	}
	auto kind = annotation.getKey("/FT");
	std::set<QPDFObjGen> above;
	for (auto parent = annotation.getKey("/Parent");
	     kind.isNull() && parent.isDictionary() && above.insert(parent.getObjGen()).second;
	     parent = parent.getKey("/Parent")) {
		kind = parent.getKey("/FT");
	}
	const bool button = type == "/Widget" && kind.isNameAndEquals("/Btn");
	auto normal = appearance.getKey("/N");
	bool right = normal.isStream();
	if (button) {
		right = normal.isDictionary() && !normal.getKeys().empty();
		for (auto &state : right ? normal.getDictAsMap() : std::map<std::string, QPDFObjectHandle>()) {
			right = right && state.second.isStream();
		}
	}
	if (!right) {
		checker.Broken(APPEARANCE_KIND, type + (button ? " button" : "") + " with another kind", annotation, page);
	}
}

static bool IsPermittedAnnotation(const std::string &type, int part) {
	static const std::set<std::string> common = {
	    "/Text",     "/Link",      "/FreeText", "/Line", "/Square", "/Circle", "/Highlight",   "/Underline",
	    "/Squiggly", "/StrikeOut", "/Stamp",    "/Ink",  "/Popup",  "/Widget", "/PrinterMark", "/TrapNet"};
	static const std::set<std::string> later = {"/Polygon",        "/PolyLine",  "/Caret",
	                                            "/FileAttachment", "/Watermark", "/Redact"};
	return common.count(type) || (part > 1 && later.count(type));
}

static void CheckAnnotation(Checker &checker, QPDFObjectHandle annotation, int page) {
	const std::string type = annotation.getKey("/Subtype").isName() ? annotation.getKey("/Subtype").getName() : "none";
	if (!IsPermittedAnnotation(type, checker.part)) {
		checker.Broken(ANNOTATION_TYPE, type, annotation, page);
	}
	auto opacity = annotation.getKey("/CA");
	if (opacity.isNumber() && opacity.getNumericValue() != 1.0) {
		checker.Broken(ANNOTATION_OPAQUE, "CA " + opacity.unparse(), annotation, page);
	}
	if ((annotation.hasKey("/C") || annotation.hasKey("/IC")) && checker.output_color != "RGB ") {
		checker.Broken(ANNOTATION_COLOR, "no RGB output profile", annotation, page);
	}
	// Invisible 1, Hidden 2, Print 4, NoView 32, and from part 2 on ToggleNoView 256.
	auto flags = annotation.getKey("/F");
	const long long forbidden = checker.part == 1 ? 1 | 2 | 32 : 1 | 2 | 32 | 256;
	if (!flags.isInteger()) {
		if (checker.part == 1 || type != "/Popup") {
			checker.Broken(ANNOTATION_FLAGS, type + " without F", annotation, page);
		}
	} else if ((flags.getIntValue() & 4) == 0 || (flags.getIntValue() & forbidden) != 0) {
		checker.Broken(ANNOTATION_FLAGS, type + " with F " + flags.unparse(), annotation, page);
	}
	if (type == "/Widget") {
		if (annotation.hasKey("/A")) {
			checker.Broken(NO_ACTION_FIELD, "has A", annotation, page);
		}
		if (annotation.hasKey("/AA")) {
			checker.Broken(NO_EXTRA_ACTIONS_FIELD, "has AA", annotation, page);
		}
	}
	CheckAppearance(checker, annotation, type, page);
}

static void CheckPageBoxes(Checker &checker, QPDFObjectHandle page, int number) {
	for (const char *key : {"/MediaBox", "/CropBox", "/BleedBox", "/TrimBox", "/ArtBox"}) {
		auto box = QPDFPageObjectHelper(page).getAttribute(key, false);
		if (!box.isRectangle()) {
			continue;
		}
		const auto r = box.getArrayAsRectangle();
		for (double side : {std::fabs(r.urx - r.llx), std::fabs(r.ury - r.lly)}) {
			if (side < 3 || side > 14400) {
				checker.Broken(PAGE_SIZE, std::string(key) + " " + box.unparse(), page, number);
			}
		}
	}
}

void CheckDocument(Checker &checker) {
	auto catalog = checker.doc.getRoot();
	if (catalog.hasKey("/AA")) {
		checker.Broken(NO_EXTRA_ACTIONS_CATALOG, "has AA", catalog);
	}
	auto rendering = catalog.getKey("/NeedsRendering");
	if (rendering.isBool() && rendering.getBoolValue()) {
		checker.Broken(NO_NEEDS_RENDERING, "NeedsRendering true", catalog);
	}
	CheckForm(checker, catalog.getKey("/AcroForm"));
	CheckLayers(checker, catalog.getKey("/OCProperties"));
	CheckPermissions(checker, catalog.getKey("/Perms"));
	int number = 0;
	for (auto &helper : QPDFPageDocumentHelper(checker.doc).getAllPages()) {
		auto page = helper.getObjectHandle();
		number++;
		if (page.hasKey("/AA")) {
			checker.Broken(NO_EXTRA_ACTIONS_PAGE, "has AA", page, number);
		}
		CheckPageBoxes(checker, page, number);
		auto annotations = page.getKey("/Annots");
		if (annotations.isArray()) {
			for (auto &annotation : annotations.getArrayAsVector()) {
				if (annotation.isDictionary()) {
					CheckAnnotation(checker, annotation, number);
				}
			}
		}
	}
}

} // namespace pdf_pdfa
