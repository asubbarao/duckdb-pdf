// PDF/A rules about colour: every colour must have a meaning that does not depend on the device.
#include "pdfa_content.hpp"

#include <qpdf/Buffer.hh>

namespace pdf_pdfa {

static const Rule OUTPUT_PROFILE = {"6.2.2", "6.2.3",
                                    "The output profile is an ICC printer or display profile for grey, RGB or CMYK"};
static const Rule ONE_OUTPUT_PROFILE = {"6.2.2", "6.2.3", "All output intents use the same profile"};
static const Rule NO_PROFILE_REFERENCE = {nullptr, "6.2.3",
                                          "A PDF/X output intent does not refer to an outside profile"};
static const Rule ICC_PROFILE = {"6.2.3.2", "6.2.4.2", "An ICC colour space holds a valid profile that fits it"};
static const Rule ICC_OVERPRINT = {nullptr, "6.2.4.2",
                                   "Overprint mode 1 is not used with an ICC CMYK colour space that overprints"};
static const Rule DEVICE_RGB = {"6.2.3.3", "6.2.4.3", "DeviceRGB needs an RGB output profile or a default RGB space"};
static const Rule DEVICE_CMYK = {"6.2.3.3", "6.2.4.3",
                                 "DeviceCMYK needs a CMYK output profile or a default CMYK space"};
static const Rule DEVICE_GRAY = {"6.2.3.3", "6.2.4.3", "DeviceGray needs an output profile or a default grey space"};
static const Rule COLORANTS = {nullptr, "6.2.4.4", "Each spot colour of a DeviceN space is described in Colorants"};
static const Rule SAME_SEPARATION = {nullptr, "6.2.4.4", "Separation spaces of the same name are made in the same way"};
static const Rule MANY_COLORANTS_1 = {"6.1.12", nullptr, "A DeviceN space has at most 8 colorants"};
static const Rule MANY_COLORANTS_2 = {nullptr, "6.1.13", "A DeviceN space has at most 32 colorants"};

static IccHeader ReadIccHeader(QPDFObjectHandle stream) {
	IccHeader header;
	if (!stream.isStream()) {
		return header;
	}
	std::string bytes;
	try {
		const auto data = stream.getStreamData(qpdf_dl_generalized);
		bytes.assign(reinterpret_cast<const char *>(data->getBuffer()), data->getSize());
	} catch (const std::exception &) {
		return header; // cannot be decoded
	}
	if (bytes.size() < 128) {
		return header;
	}
	header.valid = true;
	header.version = static_cast<unsigned char>(bytes[8]);
	header.device_class = bytes.substr(12, 4);
	header.color = bytes.substr(16, 4);
	return header;
}

void CheckOutputIntents(Checker &checker) {
	auto intents = checker.doc.getRoot().getKey("/OutputIntents");
	if (!intents.isArray()) {
		return;
	}
	QPDFObjectHandle first = QPDFObjectHandle::newNull();
	for (auto &intent : intents.getArrayAsVector()) {
		if (!intent.isDictionary()) {
			continue;
		}
		const bool pdfx = intent.getKey("/S").isNameAndEquals("/GTS_PDFX");
		if (pdfx && intent.hasKey("/DestOutputProfileRef")) {
			checker.Broken(NO_PROFILE_REFERENCE, "has DestOutputProfileRef", intent);
		}
		auto profile = intent.getKey("/DestOutputProfile");
		if (!profile.isStream()) {
			continue;
		}
		if (first.isStream() && first.getObjGen() != profile.getObjGen()) {
			checker.Broken(ONE_OUTPUT_PROFILE, "more than one profile", intent);
		}
		first = profile;
		if (!intent.getKey("/S").isNameAndEquals("/GTS_PDFA1")) {
			continue;
		}
		const auto header = ReadIccHeader(profile);
		const bool color_fits = header.color == "RGB " || header.color == "CMYK" || header.color == "GRAY";
		if (!color_fits || (header.device_class != "prtr" && header.device_class != "mntr") ||
		    header.version > (checker.part == 1 ? 2 : 4)) {
			checker.Broken(OUTPUT_PROFILE,
			               header.valid ? "ICC version " + std::to_string(header.version) + ", class " +
			                                  header.device_class + ", colours " + header.color
			                            : std::string("not an ICC profile"),
			               profile);
		}
		if (color_fits) {
			checker.output_color = header.color;
		}
	}
}

// How an object is written, with what it refers to written out, to compare two of them.
static std::string Spelled(QPDFObjectHandle object, int depth = 0) {
	if (depth > 20) {
		return "";
	}
	std::string spelled;
	if (object.isStream()) {
		const auto data = object.getStreamData(qpdf_dl_generalized);
		spelled.assign(reinterpret_cast<const char *>(data->getBuffer()), data->getSize());
		object = object.getDict();
	}
	if (object.isArray()) {
		spelled += "[";
		for (auto &item : object.getArrayAsVector()) {
			spelled += Spelled(item, depth + 1) + " ";
		}
		return spelled + "]";
	}
	if (object.isDictionary()) {
		for (auto &entry : object.getDictAsMap()) {
			if (entry.first != "/Length" && entry.first != "/Filter" && entry.first != "/DecodeParms") {
				spelled += entry.first + " " + Spelled(entry.second, depth + 1) + " ";
			}
		}
		return spelled;
	}
	return spelled + object.unparseResolved();
}

void ColorChecker::UseDevice(const std::string &name, QPDFObjectHandle resources, int page, int depth) {
	struct Device {
		const char *name, *replacement, *profile;
		const Rule &rule;
	};
	static const Device devices[] = {{"/DeviceRGB", "/DefaultRGB", "RGB ", DEVICE_RGB},
	                                 {"/DeviceCMYK", "/DefaultCMYK", "CMYK", DEVICE_CMYK},
	                                 {"/DeviceGray", "/DefaultGray", nullptr, DEVICE_GRAY}};
	for (auto &device : devices) {
		if (name != device.name) {
			continue;
		}
		auto replacement = resources.getKeyIfDict("/ColorSpace").getKeyIfDict(device.replacement);
		if (!replacement.isNull() && !replacement.isNameAndEquals(name)) {
			Use(replacement, QPDFObjectHandle::newNull(), page, Overprint(), depth + 1);
			return;
		}
		if (device.profile ? checker.output_color != device.profile : checker.output_color.empty()) {
			checker.Broken(device.rule,
			               checker.output_color.empty()
			                   ? "no output profile"
			                   : "profile for " + checker.output_color.substr(0, checker.output_color.find(' ')),
			               0, page);
		}
	}
}

void ColorChecker::CheckProfile(QPDFObjectHandle profile, int page, const Overprint &overprint) {
	const auto known = headers.find(profile.getObjGen());
	const auto header = known != headers.end() ? known->second : ReadIccHeader(profile);
	headers[profile.getObjGen()] = header;
	static const std::map<std::string, int> components = {{"GRAY", 1}, {"RGB ", 3}, {"Lab ", 3}, {"CMYK", 4}};
	static const std::set<std::string> classes = {"prtr", "mntr", "scnr", "spac"};
	auto count = profile.isStream() ? profile.getDict().getKey("/N") : QPDFObjectHandle::newNull();
	const auto expected = components.find(header.color);
	if (!classes.count(header.device_class) || expected == components.end() || !count.isInteger() ||
	    count.getIntValue() != expected->second || header.version > (checker.part == 1 ? 2 : 4)) {
		checker.Broken(ICC_PROFILE,
		               header.valid ? "ICC version " + std::to_string(header.version) + ", class " +
		                                  header.device_class + ", colours " + header.color + ", N " + count.unparse()
		                            : std::string("not an ICC profile"),
		               profile, page);
	}
	if (header.color == "CMYK" && overprint.on && overprint.mode == 1) {
		checker.Broken(ICC_OVERPRINT, "OPM 1", profile, page);
	}
}

void ColorChecker::CheckSeparation(QPDFObjectHandle space, int page) {
	auto tint = space.getArrayItem(3);
	if (tint.isIndirect() && !checked_separations.insert(tint.getObjGen()).second) {
		return;
	}
	const std::string name = space.getArrayItem(1).unparse();
	const std::string made = Spelled(space.getArrayItem(2)) + " " + Spelled(space.getArrayItem(3));
	const auto known = separations.emplace(name, made);
	if (!known.second && known.first->second != made) {
		checker.Broken(SAME_SEPARATION, name, space, page);
	}
}

void ColorChecker::CheckColorants(QPDFObjectHandle space, int page) {
	auto names = space.getArrayItem(1);
	if (!names.isArray()) {
		return;
	}
	if (names.getArrayNItems() > 8) {
		checker.Broken(MANY_COLORANTS_1, std::to_string(names.getArrayNItems()) + " colorants", space, page);
	}
	if (names.getArrayNItems() > 32) {
		checker.Broken(MANY_COLORANTS_2, std::to_string(names.getArrayNItems()) + " colorants", space, page);
	}
	auto attributes = space.getArrayNItems() > 4 ? space.getArrayItem(4) : QPDFObjectHandle::newNull();
	auto colorants = attributes.getKeyIfDict("/Colorants");
	std::set<std::string> process = {"/None", "/Cyan", "/Magenta", "/Yellow", "/Black"};
	auto components = attributes.getKeyIfDict("/Process").getKeyIfDict("/Components");
	if (components.isArray()) {
		for (auto &component : components.getArrayAsVector()) {
			process.insert(component.unparse());
		}
	}
	for (auto &name : names.getArrayAsVector()) {
		if (!name.isName() || process.count(name.getName())) {
			continue;
		}
		if (!colorants.isDictionary() || !colorants.hasKey(name.getName())) {
			checker.Broken(COLORANTS, name.unparse(), space, page);
		}
	}
	if (colorants.isDictionary()) {
		for (auto &colorant : colorants.getDictAsMap()) {
			if (colorant.second.isArray() && colorant.second.getArrayNItems() > 3) {
				CheckSeparation(colorant.second, page);
			}
		}
	}
}

void ColorChecker::Use(QPDFObjectHandle space, QPDFObjectHandle resources, int page, const Overprint &overprint,
                       int depth) {
	if (depth > 8) {
		return;
	}
	if (space.isName()) {
		UseDevice(space.getName(), resources, page, depth);
		return;
	}
	if (!space.isArray() || space.getArrayNItems() == 0 || !space.getArrayItem(0).isName()) {
		return;
	}
	const std::string kind = space.getArrayItem(0).getName();
	const int size = space.getArrayNItems();
	if (size == 1) {
		UseDevice(kind, resources, page, depth);
	} else if (kind == "/ICCBased") {
		CheckProfile(space.getArrayItem(1), page, overprint);
	} else if (kind == "/Indexed" || kind == "/Pattern") {
		Use(space.getArrayItem(1), resources, page, overprint, depth + 1);
	} else if (kind == "/Separation" && size > 3) {
		CheckSeparation(space, page);
		Use(space.getArrayItem(2), resources, page, overprint, depth + 1);
	} else if (kind == "/DeviceN" && size > 3) {
		CheckColorants(space, page);
		Use(space.getArrayItem(2), resources, page, overprint, depth + 1);
	}
}

} // namespace pdf_pdfa
