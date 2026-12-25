// PDF/A rules about XMP metadata.
#include "pdfa_internal.hpp"
#include "qpdf_guard.hpp"
#include "pdfa_xmp.hpp"

#include <qpdf/Buffer.hh>
#include <qpdf/QUtil.hh>

namespace pdf_pdfa {

static const Rule HAS_METADATA = {"6.7.2", "6.6.2.1", "The catalog has a metadata stream"};
static const Rule METADATA_PLAIN = {"6.7.2", nullptr, "The metadata stream has no filter"};
static const Rule INFO_MATCHES = {"6.7.3", nullptr, "The document information and the metadata say the same"};
static const Rule PACKET_HEADER = {"6.7.5", "6.6.2.1",
                                   "The metadata packet header has no bytes and no encoding attribute"};
static const Rule METADATA_VALID = {"6.7.9", "6.6.2.1", "Metadata is well-formed XMP in UTF-8"};
static const Rule KNOWN_PROPERTY = {
    "6.7.9", "6.6.2.3.1", "Metadata properties are predefined, or described by an extension schema in the file"};
static const Rule PROPERTY_TYPE = {"6.7.9", "6.6.2.3.1", "Metadata properties have values of their type"};
static const Rule EXTENSION = {"6.7.8", "6.6.2.3.3", "Extension schemas are described as prescribed"};
static const Rule EXTENSION_FIELDS = {"6.7.8", "6.6.2.3.2", "Extension schemas have only the prescribed fields"};
static const Rule IDENTIFICATION = {"6.7.11", "6.6.4", "The metadata says which PDF/A part and level the file follows"};

static const char *const ID = "http://www.aiim.org/pdfa/ns/id/";
static const char *const DC = "http://purl.org/dc/elements/1.1/";
static const char *const XMP = "http://ns.adobe.com/xap/1.0/";
static const char *const PDF = "http://ns.adobe.com/pdf/1.3/";
static const char *const EXTENSIONS = "http://www.aiim.org/pdfa/ns/extension/";
static const char *const SCHEMA = "http://www.aiim.org/pdfa/ns/schema#";
static const char *const PROPERTY = "http://www.aiim.org/pdfa/ns/property#";
static const char *const TYPE = "http://www.aiim.org/pdfa/ns/type#";
static const char *const FIELD = "http://www.aiim.org/pdfa/ns/field#";

static std::string TextOf(const XmpPacket &packet, const char *space, const char *name) {
	const auto *property = packet.Find(space, name);
	return property ? property->Value().text : "";
}

static std::string PacketBytes(QPDFObjectHandle stream) {
	try {
		return pdf_qpdf::StreamData(stream).Bytes();
	} catch (const pdf_qpdf::DamagedStream &) {
		return ""; // it claims nothing
	}
}

std::string ClaimedLevel(QPDF &doc) {
	auto stream = doc.getRoot().getKey("/Metadata");
	if (!stream.isStream()) {
		return "2b";
	}
	const auto packet = ParseXmp(PacketBytes(stream));
	const std::string part = TextOf(packet, ID, "part");
	const std::string conformance = TextOf(packet, ID, "conformance");
	if (part != "1" && part != "2" && part != "3") {
		return "2b";
	}
	const bool unicode = part != "1" && (conformance == "U" || conformance == "A");
	return part + (unicode ? "u" : "b");
}

namespace {

// Reads the descriptions of extension schemas, reports what is wrong with them, and adds the rest to `schemas`.
class ExtensionReader {
public:
	ExtensionReader(Checker &checker, XmpSchemas &schemas, QPDFObjectHandle stream)
	    : checker(checker), schemas(schemas), stream(stream) {
	}

	void Read(const XmpProperty &container) {
		if (container.prefix != "pdfaExtension" || container.Value().kind != XmpValue::Bag) {
			checker.Broken(EXTENSION, "pdfaExtension:schemas is not a bag with that prefix", stream);
		}
		for (auto &schema : container.Value().items) {
			ReadSchema(schema);
		}
	}

private:
	void ReadSchema(const XmpValue &schema) {
		CheckFields(schema, SCHEMA, "pdfaSchema", {"schema", "namespaceURI", "prefix", "property", "valueType"});
		RequireText(schema, SCHEMA, "schema");
		const std::string space = RequireText(schema, SCHEMA, "namespaceURI");
		RequireText(schema, SCHEMA, "prefix");
		for (auto &type : Sequence(schema, SCHEMA, "valueType")) {
			ReadType(type);
		}
		for (auto &property : Sequence(schema, SCHEMA, "property")) {
			CheckFields(property, PROPERTY, "pdfaProperty", {"name", "valueType", "category", "description"});
			const std::string name = RequireText(property, PROPERTY, "name");
			const std::string type = RequireText(property, PROPERTY, "valueType");
			const std::string category = RequireText(property, PROPERTY, "category");
			RequireText(property, PROPERTY, "description");
			if (!category.empty() && category != "internal" && category != "external") {
				checker.Broken(EXTENSION, "category " + category, stream);
			}
			RequireType(type);
			schemas.AddProperty(space, name, schemas.IsDefinedType(type) ? type : "Any");
		}
	}

	void ReadType(const XmpValue &type) {
		CheckFields(type, TYPE, "pdfaType", {"type", "namespaceURI", "prefix", "description", "field"});
		XmpSchemas::StructureType structure;
		const std::string name = RequireText(type, TYPE, "type");
		structure.space = RequireText(type, TYPE, "namespaceURI");
		RequireText(type, TYPE, "prefix");
		RequireText(type, TYPE, "description");
		for (auto &field : Sequence(type, TYPE, "field")) {
			CheckFields(field, FIELD, "pdfaField", {"name", "valueType", "description"});
			const std::string field_type = RequireText(field, FIELD, "valueType");
			RequireText(field, FIELD, "description");
			RequireType(field_type);
			structure.fields[RequireText(field, FIELD, "name")] =
			    schemas.IsDefinedType(field_type) ? field_type : "Any";
		}
		schemas.AddType(name, structure);
	}

	void RequireType(const std::string &type) {
		if (!type.empty() && !schemas.IsDefinedType(type)) {
			checker.Broken(EXTENSION, "value type " + type + " is not defined", stream);
		}
	}

	std::string RequireText(const XmpValue &holder, const char *space, const char *name) {
		const auto *field = holder.Field(space, name);
		if (!field || field->Value().kind != XmpValue::Text) {
			checker.Broken(EXTENSION, std::string("no ") + name, stream);
			return "";
		}
		return field->Value().text;
	}

	std::vector<XmpValue> Sequence(const XmpValue &holder, const char *space, const char *name) {
		const auto *field = holder.Field(space, name);
		if (!field) {
			return {};
		}
		if (field->Value().kind != XmpValue::Seq) {
			checker.Broken(EXTENSION, std::string(name) + " is not a sequence", stream);
		}
		return field->Value().items;
	}

	void CheckFields(const XmpValue &holder, const std::string &space, const std::string &prefix,
	                 const std::set<std::string> &known) {
		for (auto &field : holder.fields) {
			if (field.space != space || !known.count(field.name)) {
				checker.Broken(EXTENSION_FIELDS, field.prefix + ":" + field.name, stream);
			} else if (field.prefix != prefix) {
				checker.Broken(EXTENSION, "prefix " + field.prefix + " instead of " + prefix, stream);
			}
		}
	}

	Checker &checker;
	XmpSchemas &schemas;
	QPDFObjectHandle stream;
};

} // namespace

static void CheckPacket(Checker &checker, const XmpPacket &packet, XmpSchemas &schemas, QPDFObjectHandle stream) {
	if (packet.has_bytes || packet.has_encoding) {
		checker.Broken(PACKET_HEADER, packet.has_bytes ? "has bytes" : "has encoding", stream);
	}
	if (!packet.valid) {
		checker.Broken(METADATA_VALID, packet.problem, stream);
	}
	if (const auto *container = packet.Find(EXTENSIONS, "schemas")) {
		ExtensionReader(checker, schemas, stream).Read(*container);
	}
	for (auto &property : packet.properties) {
		const std::string name = property.prefix + ":" + property.name;
		const std::string type = schemas.TypeOf(property.space, property.name);
		if (type.empty()) {
			checker.Broken(KNOWN_PROPERTY, name, stream);
		} else if (!schemas.Fits(property.Value(), type)) {
			checker.Broken(PROPERTY_TYPE, name + " is not " + type, stream);
		}
	}
}

static void CheckIdentification(Checker &checker, const XmpPacket &packet, QPDFObjectHandle stream) {
	const auto *part = packet.Find(ID, "part");
	if (!part) {
		checker.Broken(IDENTIFICATION, "no pdfaid:part", stream);
		return;
	}
	if (part->Value().text != std::to_string(checker.part)) {
		checker.Broken(IDENTIFICATION, "part " + part->Value().text, stream);
	}
	const std::string conformance = TextOf(packet, ID, "conformance");
	const std::string permitted = checker.part == 1 ? "AB" : checker.conformance == 'b' ? "ABU" : "AU";
	if (conformance.size() != 1 || permitted.find(conformance) == std::string::npos) {
		checker.Broken(IDENTIFICATION, conformance.empty() ? "no conformance" : "conformance " + conformance, stream);
	}
	for (auto &property : packet.properties) {
		if (property.space == ID && property.prefix != "pdfaid") {
			checker.Broken(IDENTIFICATION, "prefix " + property.prefix, stream);
		}
	}
}

// Seconds since 1970 of a PDF date (D:20260131120000+01'00') or an XMP date (2026-01-31T12:00:00+01:00).
// Returns false for anything else. Missing parts are the first possible ones.
static bool ReadDate(const std::string &text, long long &seconds) {
	std::string digits;
	long long zone = 0;
	for (size_t i = text.compare(0, 2, "D:") == 0 ? 2 : 0; i < text.size(); i++) {
		const char c = text[i];
		const bool after_time = digits.size() >= 10;
		if (c >= '0' && c <= '9') {
			digits += c;
		} else if (after_time && (c == '+' || c == '-')) {
			std::string offset;
			for (char o : text.substr(i + 1)) {
				offset += o >= '0' && o <= '9' ? std::string(1, o) : "";
			}
			offset.resize(4, '0');
			zone = (std::stoll(offset.substr(0, 2)) * 60 + std::stoll(offset.substr(2))) * (c == '+' ? 60 : -60);
			break;
		} else if (c == 'Z' || c == '.') {
			break;
		}
	}
	if (digits.size() < 4 || digits.size() > 14) {
		return false;
	}
	static const std::string first = "00000101000000";
	digits += first.substr(digits.size());
	const long long month = std::stoll(digits.substr(4, 2));
	const long long year = std::stoll(digits.substr(0, 4)) - (month <= 2);
	const long long day_of_year = (153 * (month + (month > 2 ? -3 : 9)) + 2) / 5 + std::stoll(digits.substr(6, 2)) - 1;
	const long long era = year / 400, year_of_era = year % 400;
	const long long day = era * 146097 + year_of_era * 365 + year_of_era / 4 - year_of_era / 100 + day_of_year - 719468;
	seconds = day * 86400 + std::stoll(digits.substr(8, 2)) * 3600 + std::stoll(digits.substr(10, 2)) * 60 +
	          std::stoll(digits.substr(12, 2)) - zone;
	return true;
}

static std::string DefaultText(const XmpPacket &packet, const char *space, const char *name) {
	const auto *property = packet.Find(space, name);
	if (!property) {
		return "";
	}
	for (auto &item : property->Value().items) {
		if (item.language == "x-default") {
			return item.text;
		}
	}
	return property->Value().items.empty() ? property->Value().text : "";
}

static void CheckInfo(Checker &checker, const XmpPacket &packet, QPDFObjectHandle info) {
	if (!info.isDictionary()) {
		return;
	}
	auto compare = [&](const char *key, bool found, const std::string &in_metadata) {
		auto value = info.getKey(key);
		if (!value.isString()) {
			if (!value.isNull()) {
				checker.Broken(INFO_MATCHES, std::string(key) + " is not a string", info);
			}
			return;
		}
		std::string text = value.getUTF8Value();
		while (!text.empty() && text.back() == '\0') {
			text.pop_back();
		}
		if (!found || text != in_metadata) {
			checker.Broken(INFO_MATCHES, std::string(key) + ": '" + text + "' and '" + in_metadata + "'", info);
		}
	};
	auto has = [&](const char *space, const char *name) {
		return packet.Find(space, name) != nullptr;
	};
	compare("/Title", has(DC, "title"), DefaultText(packet, DC, "title"));
	compare("/Subject", has(DC, "description"), DefaultText(packet, DC, "description"));
	compare("/Keywords", has(PDF, "Keywords"), TextOf(packet, PDF, "Keywords"));
	compare("/Producer", has(PDF, "Producer"), TextOf(packet, PDF, "Producer"));
	compare("/Creator", has(XMP, "CreatorTool"), TextOf(packet, XMP, "CreatorTool"));
	const auto *creator = packet.Find(DC, "creator");
	const bool one_creator = creator && creator->Value().items.size() == 1;
	compare("/Author", one_creator, one_creator ? creator->Value().items[0].text : "");
	for (auto &date : {std::make_pair("/CreationDate", "CreateDate"), std::make_pair("/ModDate", "ModifyDate")}) {
		auto value = info.getKey(date.first);
		if (!value.isString()) {
			continue;
		}
		const std::string text = value.getUTF8Value(), in_metadata = TextOf(packet, XMP, date.second);
		long long left = 0, right = 0;
		if (text.compare(0, 2, "D:") != 0 || !ReadDate(text, left) || !ReadDate(in_metadata, right) || left != right) {
			checker.Broken(INFO_MATCHES, std::string(date.first) + ": " + text + " and " + in_metadata, info);
		}
	}
}

void CheckMetadata(Checker &checker) {
	XmpSchemas schemas(checker.part);
	auto main = checker.doc.getRoot().getKey("/Metadata");
	if (!main.isStream() || !main.getDict().getKey("/Type").isNameAndEquals("/Metadata") ||
	    !main.getDict().getKey("/Subtype").isNameAndEquals("/XML")) {
		checker.Broken(HAS_METADATA, main.isStream() ? "Type or Subtype is wrong" : "none");
	}
	if (main.isStream()) {
		if (main.getDict().hasKey("/Filter")) {
			checker.Broken(METADATA_PLAIN, "has Filter", main);
		}
		const auto packet = ParseXmp(checker.Decode(main));
		CheckPacket(checker, packet, schemas, main);
		CheckIdentification(checker, packet, main);
		if (checker.part == 1) {
			CheckInfo(checker, packet, checker.doc.getTrailer().getKey("/Info"));
		}
	}
	for (auto &object : checker.doc.getAllObjects()) {
		if (object.isStream() && object.getDict().getKey("/Type").isNameAndEquals("/Metadata") &&
		    !(main.isStream() && object.getObjGen() == main.getObjGen())) {
			XmpSchemas own = checker.part == 1 ? XmpSchemas(1) : schemas;
			CheckPacket(checker, ParseXmp(checker.Decode(object)), own, object);
		}
	}
}

} // namespace pdf_pdfa
