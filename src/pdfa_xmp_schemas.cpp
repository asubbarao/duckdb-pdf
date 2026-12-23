// The predefined XMP schemas: which properties exist, and what values they take.
#include "pdfa_xmp.hpp"

#include <regex>

namespace pdf_pdfa {

namespace {

struct Property {
	const char *name;
	const char *type;
	int since = 1; // the first part of ISO 19005 whose XMP specification has it
	int until = 3; // and the last
};

struct Schema {
	const char *space;
	std::vector<Property> properties;
};

} // namespace

// Types: Text, Integer, Real, Rational, Boolean, Date, MIMEType, GPSCoordinate, "Lang Alt", the name of a
// structure, or one of these after "bag ", "seq " or "alt ".
static const std::vector<Schema> &Schemas() {
	static const std::vector<Schema> *const schemas = new std::vector<Schema> {
	    {"http://purl.org/dc/elements/1.1/",
	     {{"contributor", "bag Text"},
	      {"coverage", "Text"},
	      {"creator", "seq Text"},
	      {"date", "seq Date"},
	      {"description", "Lang Alt"},
	      {"format", "MIMEType"},
	      {"identifier", "Text"},
	      {"language", "bag Text"},
	      {"publisher", "bag Text"},
	      {"relation", "bag Text"},
	      {"rights", "Lang Alt"},
	      {"source", "Text"},
	      {"subject", "bag Text"},
	      {"title", "Lang Alt"},
	      {"type", "bag Text"}}},
	    {"http://ns.adobe.com/xap/1.0/",
	     {{"Advisory", "bag Text"},
	      {"BaseURL", "Text"},
	      {"CreateDate", "Date"},
	      {"CreatorTool", "Text"},
	      {"Identifier", "bag Text"},
	      {"Label", "Text", 2},
	      {"MetadataDate", "Date"},
	      {"ModifyDate", "Date"},
	      {"Nickname", "Text"},
	      {"Rating", "Integer", 2},
	      {"Thumbnails", "alt Thumbnail"}}},
	    {"http://ns.adobe.com/xap/1.0/rights/",
	     {{"Certificate", "Text"},
	      {"Marked", "Boolean"},
	      {"Owner", "bag Text"},
	      {"UsageTerms", "Lang Alt"},
	      {"WebStatement", "Text"}}},
	    {"http://ns.adobe.com/xap/1.0/mm/",
	     {{"DerivedFrom", "ResourceRef"},
	      {"DocumentID", "Text"},
	      {"History", "seq ResourceEvent"},
	      {"InstanceID", "Text"},
	      {"ManagedFrom", "ResourceRef"},
	      {"Manager", "Text"},
	      {"ManageTo", "Text"},
	      {"ManageUI", "Text"},
	      {"ManagerVariant", "Text"},
	      {"RenditionClass", "Text"},
	      {"RenditionParams", "Text"},
	      {"VersionID", "Text"},
	      {"Versions", "seq Version"},
	      {"LastURL", "Text"},
	      {"RenditionOf", "ResourceRef"},
	      {"SaveID", "Integer"},
	      {"Ingredients", "bag ResourceRef", 2},
	      {"OriginalDocumentID", "Text", 2},
	      {"Pantry", "bag Structure", 2}}},
	    {"http://ns.adobe.com/xap/1.0/bj/", {{"JobRef", "bag Job"}}},
	    {"http://ns.adobe.com/xap/1.0/t/pg/",
	     {{"MaxPageSize", "Dimensions"},
	      {"NPages", "Integer"},
	      {"Fonts", "bag Font", 2},
	      {"Colorants", "seq Colorant", 2},
	      {"PlateNames", "seq Text", 2}}},
	    {"http://ns.adobe.com/xmp/1.0/DynamicMedia/",
	     {{"projectRef", "ProjectLink", 2},
	      {"videoFrameRate", "Text", 2},
	      {"videoFrameSize", "Dimensions", 2},
	      {"videoPixelAspectRatio", "Rational", 2},
	      {"videoPixelDepth", "Text", 2},
	      {"videoColorSpace", "Text", 2},
	      {"videoAlphaMode", "Text", 2},
	      {"videoAlphaPremultipleColor", "Colorant", 2},
	      {"videoAlphaUnityIsTransparent", "Boolean", 2},
	      {"videoCompressor", "Text", 2},
	      {"videoFieldOrder", "Text", 2},
	      {"pullDown", "Text", 2},
	      {"audioSampleRate", "Integer", 2},
	      {"audioSampleType", "Text", 2},
	      {"audioChannelType", "Text", 2},
	      {"audioCompressor", "Text", 2},
	      {"speakerPlacement", "Text", 2},
	      {"fileDataRate", "Rational", 2},
	      {"tapeName", "Text", 2},
	      {"altTapeName", "Text", 2},
	      {"startTimecode", "Timecode", 2},
	      {"altTimecode", "Timecode", 2},
	      {"duration", "Time", 2},
	      {"scene", "Text", 2},
	      {"shotName", "Text", 2},
	      {"shotDate", "Date", 2},
	      {"shotLocation", "Text", 2},
	      {"logComment", "Text", 2},
	      {"markers", "seq Marker", 2},
	      {"contributedMedia", "bag Media", 2},
	      {"absPeakAudioFilePath", "Text", 2},
	      {"relativePeakAudioFilePath", "Text", 2},
	      {"videoModDate", "Date", 2},
	      {"audioModDate", "Date", 2},
	      {"metadataModDate", "Date", 2},
	      {"artist", "Text", 2},
	      {"album", "Text", 2},
	      {"trackNumber", "Integer", 2},
	      {"genre", "Text", 2},
	      {"copyright", "Text", 2},
	      {"releaseDate", "Date", 2},
	      {"composer", "Text", 2},
	      {"engineer", "Text", 2},
	      {"tempo", "Real", 2},
	      {"instrument", "Text", 2},
	      {"introTime", "Time", 2},
	      {"outCue", "Time", 2},
	      {"relativeTimestamp", "Time", 2},
	      {"loop", "Boolean", 2},
	      {"numberOfBeats", "Real", 2},
	      {"key", "Text", 2},
	      {"stretchMode", "Text", 2},
	      {"timeScaleParams", "TimeScaleStretch", 2},
	      {"resampleParams", "ResampleStretch", 2},
	      {"beatSpliceParams", "BeatSpliceStretch", 2},
	      {"timeSignature", "Text", 2},
	      {"scaleType", "Text", 2}}},
	    {"http://ns.adobe.com/pdf/1.3/",
	     {{"Keywords", "Text"}, {"PDFVersion", "Text"}, {"Producer", "Text"}, {"Trapped", "Boolean", 2}}},
	    {"http://ns.adobe.com/photoshop/1.0/",
	     {{"AuthorsPosition", "Text"},
	      {"CaptionWriter", "Text"},
	      {"Category", "Text"},
	      {"City", "Text"},
	      {"Country", "Text"},
	      {"Credit", "Text"},
	      {"DateCreated", "Date"},
	      {"Headline", "Text"},
	      {"Instructions", "Text"},
	      {"Source", "Text"},
	      {"State", "Text"},
	      {"SupplementalCategories", "bag Text"},
	      {"TransmissionReference", "Text"},
	      {"Urgency", "Integer"}}},
	    {"http://ns.adobe.com/camera-raw-settings/1.0/",
	     {{"AutoBrightness", "Boolean", 2},
	      {"AutoContrast", "Boolean", 2},
	      {"AutoExposure", "Boolean", 2},
	      {"AutoShadows", "Boolean", 2},
	      {"BlueHue", "Integer", 2},
	      {"BlueSaturation", "Integer", 2},
	      {"Brightness", "Integer", 2},
	      {"CameraProfile", "Text", 2},
	      {"ChromaticAberrationB", "Integer", 2},
	      {"ChromaticAberrationR", "Integer", 2},
	      {"ColorNoiseReduction", "Integer", 2},
	      {"Contrast", "Integer", 2},
	      {"CropTop", "Real", 2},
	      {"CropLeft", "Real", 2},
	      {"CropBottom", "Real", 2},
	      {"CropRight", "Real", 2},
	      {"CropAngle", "Real", 2},
	      {"CropWidth", "Real", 2},
	      {"CropHeight", "Real", 2},
	      {"CropUnits", "Integer", 2},
	      {"Exposure", "Real", 2},
	      {"GreenHue", "Integer", 2},
	      {"GreenSaturation", "Integer", 2},
	      {"HasCrop", "Boolean", 2},
	      {"HasSettings", "Boolean", 2},
	      {"LuminanceSmoothing", "Integer", 2},
	      {"RawFileName", "Text", 2},
	      {"RedHue", "Integer", 2},
	      {"RedSaturation", "Integer", 2},
	      {"Saturation", "Integer", 2},
	      {"Shadows", "Integer", 2},
	      {"ShadowTint", "Integer", 2},
	      {"Sharpness", "Integer", 2},
	      {"Temperature", "Integer", 2},
	      {"Tint", "Integer", 2},
	      {"ToneCurve", "seq Text", 2},
	      {"ToneCurveName", "Text", 2},
	      {"Version", "Text", 2},
	      {"VignetteAmount", "Integer", 2},
	      {"VignetteMidpoint", "Integer", 2},
	      {"WhiteBalance", "Text", 2}}},
	    {"http://ns.adobe.com/tiff/1.0/",
	     {{"ImageWidth", "Integer"},
	      {"ImageLength", "Integer"},
	      {"BitsPerSample", "seq Integer"},
	      {"Compression", "Integer"},
	      {"PhotometricInterpretation", "Integer"},
	      {"Orientation", "Integer"},
	      {"SamplesPerPixel", "Integer"},
	      {"PlanarConfiguration", "Integer"},
	      {"YCbCrSubSampling", "seq Integer"},
	      {"YCbCrPositioning", "Integer"},
	      {"XResolution", "Rational"},
	      {"YResolution", "Rational"},
	      {"ResolutionUnit", "Integer"},
	      {"TransferFunction", "seq Integer"},
	      {"WhitePoint", "seq Rational"},
	      {"PrimaryChromaticities", "seq Rational"},
	      {"YCbCrCoefficients", "seq Rational"},
	      {"ReferenceBlackWhite", "seq Rational"},
	      {"DateTime", "Date"},
	      {"ImageDescription", "Lang Alt"},
	      {"Make", "Text"},
	      {"Model", "Text"},
	      {"Software", "Text"},
	      {"Artist", "Text"},
	      {"Copyright", "Lang Alt"}}},
	    {"http://ns.adobe.com/exif/1.0/",
	     {{"ExifVersion", "Text"},
	      {"FlashpixVersion", "Text"},
	      {"ColorSpace", "Integer"},
	      {"ComponentsConfiguration", "seq Integer"},
	      {"CompressedBitsPerPixel", "Rational"},
	      {"PixelXDimension", "Integer"},
	      {"PixelYDimension", "Integer"},
	      {"MakerNote", "Text", 1, 1},
	      {"UserComment", "Lang Alt"},
	      {"RelatedSoundFile", "Text"},
	      {"DateTimeOriginal", "Date"},
	      {"DateTimeDigitized", "Date"},
	      {"ExposureTime", "Rational"},
	      {"FNumber", "Rational"},
	      {"ExposureProgram", "Integer"},
	      {"SpectralSensitivity", "Text"},
	      {"ISOSpeedRatings", "seq Integer"},
	      {"OECF", "ToneTable"},
	      {"ShutterSpeedValue", "Rational"},
	      {"ApertureValue", "Rational"},
	      {"BrightnessValue", "Rational"},
	      {"ExposureBiasValue", "Rational"},
	      {"MaxApertureValue", "Rational"},
	      {"SubjectDistance", "Rational"},
	      {"MeteringMode", "Integer"},
	      {"LightSource", "Integer"},
	      {"Flash", "Flash"},
	      {"FocalLength", "Rational"},
	      {"SubjectArea", "seq Integer"},
	      {"FlashEnergy", "Rational"},
	      {"SpatialFrequencyResponse", "ToneTable"},
	      {"FocalPlaneXResolution", "Rational"},
	      {"FocalPlaneYResolution", "Rational"},
	      {"FocalPlaneResolutionUnit", "Integer"},
	      {"SubjectLocation", "seq Integer"},
	      {"ExposureIndex", "Rational"},
	      {"SensingMethod", "Integer"},
	      {"FileSource", "Integer"},
	      {"SceneType", "Integer"},
	      {"CFAPattern", "CFAPattern"},
	      {"CustomRendered", "Integer"},
	      {"ExposureMode", "Integer"},
	      {"WhiteBalance", "Integer"},
	      {"DigitalZoomRatio", "Rational"},
	      {"FocalLengthIn35mmFilm", "Integer"},
	      {"SceneCaptureType", "Integer"},
	      {"GainControl", "Integer"},
	      {"Contrast", "Integer"},
	      {"Saturation", "Integer"},
	      {"Sharpness", "Integer"},
	      {"DeviceSettingDescription", "DeviceSettings"},
	      {"SubjectDistanceRange", "Integer"},
	      {"ImageUniqueID", "Text"},
	      {"GPSVersionID", "Text"},
	      {"GPSLatitude", "GPSCoordinate"},
	      {"GPSLongitude", "GPSCoordinate"},
	      {"GPSAltitudeRef", "Integer"},
	      {"GPSAltitude", "Rational"},
	      {"GPSTimeStamp", "Date"},
	      {"GPSSatellites", "Text"},
	      {"GPSStatus", "Text"},
	      {"GPSMeasureMode", "Text"},
	      {"GPSDOP", "Rational"},
	      {"GPSSpeedRef", "Text"},
	      {"GPSSpeed", "Rational"},
	      {"GPSTrackRef", "Text"},
	      {"GPSTrack", "Rational"},
	      {"GPSImgDirectionRef", "Text"},
	      {"GPSImgDirection", "Rational"},
	      {"GPSMapDatum", "Text"},
	      {"GPSDestLatitude", "GPSCoordinate"},
	      {"GPSDestLongitude", "GPSCoordinate"},
	      {"GPSDestBearingRef", "Text"},
	      {"GPSDestBearing", "Rational"},
	      {"GPSDestDistanceRef", "Text"},
	      {"GPSDestDistance", "Rational"},
	      {"GPSProcessingMethod", "Text"},
	      {"GPSAreaInformation", "Text"},
	      {"GPSDifferential", "Integer"}}},
	    {"http://ns.adobe.com/exif/1.0/aux/", {{"Lens", "Text", 2}, {"SerialNumber", "Text", 2}}},
	    {"http://www.aiim.org/pdfa/ns/id/",
	     {{"part", "Integer"}, {"amd", "Text"}, {"corr", "Text", 2}, {"conformance", "Text"}}},
	    {"http://www.aiim.org/pdfa/ns/extension/", {{"schemas", "bag Extension"}}},
	};
	return *schemas;
}

using StructureMap = std::map<std::string, XmpSchemas::StructureType>;

static const StructureMap &Structures() {
	static const char *const RESOURCE = "http://ns.adobe.com/xap/1.0/sType/";
	static const char *const EXIF = "http://ns.adobe.com/exif/1.0/";
	static const char *const MEDIA = "http://ns.adobe.com/xmp/1.0/DynamicMedia/";
	static const StructureMap *const structures = new StructureMap {
	    {"Thumbnail",
	     {"http://ns.adobe.com/xap/1.0/g/img/",
	      {{"height", "Integer"}, {"width", "Integer"}, {"format", "Text"}, {"image", "Text"}}}},
	    {"Dimensions",
	     {std::string(RESOURCE) + "Dimensions#", {{"w", "Real"}, {"h", "Real"}, {"unit", "Text"}}}},
	    {"ResourceRef",
	     {std::string(RESOURCE) + "ResourceRef#",
	      {{"instanceID", "Text"},
	       {"documentID", "Text"},
	       {"versionID", "Text"},
	       {"renditionClass", "Text"},
	       {"renditionParams", "Text"},
	       {"manager", "Text"},
	       {"managerVariant", "Text"},
	       {"manageTo", "Text"},
	       {"manageUI", "Text"},
	       {"filePath", "Text"},
	       {"lastModifyDate", "Date"},
	       {"fromPart", "Text"},
	       {"toPart", "Text"},
	       {"partMapping", "Text"},
	       {"maskMarkers", "Text"},
	       {"alternatePaths", "seq Text"}}}},
	    {"ResourceEvent",
	     {std::string(RESOURCE) + "ResourceEvent#",
	      {{"action", "Text"},
	       {"instanceID", "Text"},
	       {"parameters", "Text"},
	       {"softwareAgent", "Text"},
	       {"when", "Date"},
	       {"changed", "Text"}}}},
	    {"Version",
	     {std::string(RESOURCE) + "Version#",
	      {{"comments", "Text"},
	       {"event", "ResourceEvent"},
	       {"modifyDate", "Date"},
	       {"modifier", "Text"},
	       {"version", "Text"}}}},
	    {"Job", {std::string(RESOURCE) + "Job#", {{"name", "Text"}, {"id", "Text"}, {"url", "Text"}}}},
	    {"Font",
	     {std::string(RESOURCE) + "Font#",
	      {{"fontName", "Text"},
	       {"fontFamily", "Text"},
	       {"fontFace", "Text"},
	       {"fontType", "Text"},
	       {"versionString", "Text"},
	       {"composite", "Boolean"},
	       {"fontFileName", "Text"},
	       {"childFontFiles", "seq Text"}}}},
	    {"Colorant",
	     {"http://ns.adobe.com/xap/1.0/g/",
	      {{"swatchName", "Text"},
	       {"mode", "Text"},
	       {"type", "Text"},
	       {"cyan", "Real"},
	       {"magenta", "Real"},
	       {"yellow", "Real"},
	       {"black", "Real"},
	       {"red", "Integer"},
	       {"green", "Integer"},
	       {"blue", "Integer"},
	       {"L", "Real"},
	       {"A", "Integer"},
	       {"B", "Integer"}}}},
	    {"ToneTable",
	     {EXIF, {{"Columns", "Integer"}, {"Rows", "Integer"}, {"Names", "seq Text"}, {"Values", "seq Rational"}}}},
	    {"CFAPattern", {EXIF, {{"Columns", "Integer"}, {"Rows", "Integer"}, {"Values", "seq Integer"}}}},
	    {"DeviceSettings", {EXIF, {{"Columns", "Integer"}, {"Rows", "Integer"}, {"Settings", "seq Text"}}}},
	    {"Flash",
	     {EXIF,
	      {{"Fired", "Boolean"},
	       {"Return", "Integer"},
	       {"Mode", "Integer"},
	       {"Function", "Boolean"},
	       {"RedEyeMode", "Boolean"}}}},
	    {"ProjectLink", {MEDIA, {{"type", "Text"}, {"path", "Text"}}}},
	    {"Time", {MEDIA, {{"value", "Integer"}, {"scale", "Rational"}}}},
	    {"Timecode", {MEDIA, {{"timeValue", "Text"}, {"timeFormat", "Text"}}}},
	    {"Marker",
	     {MEDIA,
	      {{"startTime", "Time"},
	       {"duration", "Time"},
	       {"comment", "Text"},
	       {"chapter", "Text"},
	       {"location", "Text"},
	       {"target", "Text"},
	       {"type", "Text"}}}},
	    {"Media",
	     {MEDIA,
	      {{"path", "Text"},
	       {"track", "Text"},
	       {"startTime", "Time"},
	       {"duration", "Time"},
	       {"managed", "Boolean"},
	       {"webStatement", "Text"}}}},
	    {"TimeScaleStretch",
	     {MEDIA, {{"quality", "Text"}, {"frameSize", "Real"}, {"frameOverlappingPercentage", "Real"}}}},
	    {"ResampleStretch", {MEDIA, {{"quality", "Text"}}}},
	    {"BeatSpliceStretch",
	     {MEDIA,
	      {{"useFileBeatsMarker", "Boolean"}, {"riseInDecibel", "Real"}, {"riseInTimeDuration", "Time"}}}},
	};
	return *structures;
}

XmpSchemas::XmpSchemas(int part) : structures(Structures()) {
	for (auto &schema : Schemas()) {
		for (auto &property : schema.properties) {
			if (part >= property.since && part <= property.until) {
				AddProperty(schema.space, property.name, property.type);
			}
		}
	}
}

void XmpSchemas::AddProperty(const std::string &space, const std::string &name, const std::string &type) {
	properties[{space, name}] = type;
}

void XmpSchemas::AddType(const std::string &name, const StructureType &type) {
	structures[name] = type;
}

std::string XmpSchemas::TypeOf(const std::string &space, const std::string &name) const {
	const auto found = properties.find({space, name});
	return found == properties.end() ? "" : found->second;
}

// An extension schema may write "Seq Text", "bag of ProperName" or "Closed Choice of Integer".
static std::string Simplified(std::string type) {
	for (const char *prefix : {"open ", "closed ", "Open ", "Closed ", "choice ", "Choice ", "of "}) {
		if (type.compare(0, std::string(prefix).size(), prefix) == 0) {
			return Simplified(type.substr(std::string(prefix).size()));
		}
	}
	return type;
}

static std::string ItemType(const std::string &type, XmpValue::Kind &kind) {
	static const std::vector<std::pair<const char *, XmpValue::Kind>> arrays = {{"bag", XmpValue::Bag},
	                                                                          {"seq", XmpValue::Seq},
	                                                                          {"alt", XmpValue::Alt}};
	if (type.size() < 5 || type[3] != ' ') {
		return "";
	}
	for (auto &array : arrays) {
		if (type.compare(1, 3, std::string(array.first).substr(1) + " ") == 0 &&
		    (type[0] == array.first[0] || type[0] == array.first[0] - 'a' + 'A')) {
			kind = array.second;
			return Simplified(type.substr(4));
		}
	}
	return "";
}

static const std::map<std::string, std::regex> &TextTypes() {
	static const std::string date = "\\d{4}(-\\d\\d(-\\d\\d(T\\d\\d:\\d\\d(:\\d\\d(\\.\\d+)?)?(Z|[+-]\\d\\d:\\d\\d)?)?)?)?";
	static const auto *const types = new std::map<std::string, std::regex> {
	    {"Integer", std::regex("[+-]?\\d+")},
	    {"Real", std::regex("[+-]?(\\d+\\.?\\d*|\\.\\d+)")},
	    {"Rational", std::regex("-?\\d+/-?\\d+")},
	    {"Boolean", std::regex("True|False")},
	    {"Date", std::regex(date)},
	    {"MIMEType", std::regex("[-\\w+.]+/[-\\w+.]+(;.*)?")},
	    {"GPSCoordinate", std::regex("\\d{1,3},\\d{1,2}(,\\d{1,2}|\\.\\d+)[NSEW]")},
	};
	return *types;
}

bool XmpSchemas::IsDefinedType(const std::string &written) const {
	static const std::vector<std::string> plain = {"Text",   "Lang Alt",       "URI",       "URL",   "ProperName", "AgentName",
	                                               "Locale", "RenditionClass", "GUID",      "XPath", "Structure",  "Any",
	                                               "Choice", "FrameCount",     "FrameRate", "Lang alt"};
	const std::string type = Simplified(written);
	for (auto &name : plain) {
		if (type == name) {
			return true;
		}
	}
	XmpValue::Kind kind = XmpValue::Text;
	const std::string item = ItemType(type, kind);
	return !item.empty() ? IsDefinedType(item) : TextTypes().count(type) > 0 || structures.count(type) > 0;
}

bool XmpSchemas::Fits(const XmpValue &value, const std::string &written) const {
	const std::string type = Simplified(written);
	if (type == "Any" || type == "Extension") {
		return true;
	}
	if (type == "Structure") {
		return value.kind == XmpValue::Structure;
	}
	if (type == "Lang Alt" || type == "Lang alt") {
		for (auto &item : value.items) {
			if (item.kind != XmpValue::Text || item.language.empty()) {
				return false;
			}
		}
		return value.kind == XmpValue::Alt;
	}
	XmpValue::Kind kind = XmpValue::Text;
	const std::string item_type = ItemType(type, kind);
	if (!item_type.empty()) {
		for (auto &item : value.items) {
			if (!Fits(item, item_type)) {
				return false;
			}
		}
		return value.kind == kind;
	}
	const auto structure = structures.find(type);
	if (structure != structures.end()) {
		for (auto &field : value.fields) {
			const auto expected = structure->second.fields.find(field.name);
			if (field.space != structure->second.space || expected == structure->second.fields.end() ||
			    !Fits(field.Value(), expected->second)) {
				return false;
			}
		}
		return value.kind == XmpValue::Structure;
	}
	const auto pattern = TextTypes().find(type);
	return value.kind == XmpValue::Text &&
	       (pattern == TextTypes().end() || std::regex_match(value.text, pattern->second));
}

} // namespace pdf_pdfa
