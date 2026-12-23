// Reads an XMP packet into properties. C++17, without duckdb headers.
#include "pdfa_xmp.hpp"

#include <libxml/parser.h>
#include <libxml/tree.h>

#include <memory>

namespace pdf_pdfa {

static const char *const RDF = "http://www.w3.org/1999/02/22-rdf-syntax-ns#";
static const char *const XML = "http://www.w3.org/XML/1998/namespace";

const XmpValue &XmpProperty::Value() const {
	return value.front();
}

static const XmpProperty *FindIn(const std::vector<XmpProperty> &properties, const std::string &space,
                                 const std::string &name) {
	for (auto &property : properties) {
		if (property.name == name && property.space == space) {
			return &property;
		}
	}
	return nullptr;
}

const XmpProperty *XmpValue::Field(const std::string &space, const std::string &name) const {
	return FindIn(fields, space, name);
}

const XmpProperty *XmpPacket::Find(const std::string &space, const std::string &name) const {
	return FindIn(properties, space, name);
}

static std::string FromXml(const xmlChar *text) {
	return text ? std::string(reinterpret_cast<const char *>(text)) : std::string();
}

static bool IsNamed(const xmlNs *space, const xmlChar *name, const char *uri, const char *wanted) {
	return space && FromXml(space->href) == uri && FromXml(name) == wanted;
}

static bool IsRdf(const xmlNode *node, const char *name) {
	return node->type == XML_ELEMENT_NODE && IsNamed(node->ns, node->name, RDF, name);
}

static std::string AttributeText(const xmlAttr *attribute) {
	std::string text;
	for (const xmlNode *part = attribute->children; part; part = part->next) {
		text += FromXml(part->content);
	}
	return text;
}

namespace {

class Reader {
public:
	std::string problem;

	void ReadDescription(const xmlNode *description, std::vector<XmpProperty> &properties) {
		for (const xmlAttr *attribute = description->properties; attribute; attribute = attribute->next) {
			if (attribute->ns && FromXml(attribute->ns->href) != RDF && FromXml(attribute->ns->href) != XML) {
				XmpValue value;
				value.text = AttributeText(attribute);
				Add(properties, attribute->ns, attribute->name, std::move(value));
			}
		}
		for (const xmlNode *child = description->children; child; child = child->next) {
			if (child->type != XML_ELEMENT_NODE) {
				continue;
			}
			if (!child->ns) {
				problem = "a property without a namespace: " + FromXml(child->name);
				continue;
			}
			Add(properties, child->ns, child->name, ReadValue(child));
		}
	}

private:
	static void Add(std::vector<XmpProperty> &properties, const xmlNs *space, const xmlChar *name, XmpValue value) {
		XmpProperty property;
		property.space = FromXml(space->href);
		property.prefix = FromXml(space->prefix);
		property.name = FromXml(name);
		property.value.push_back(std::move(value));
		properties.push_back(std::move(property));
	}

	XmpValue ReadArray(const xmlNode *array, XmpValue::Kind kind) {
		XmpValue value;
		value.kind = kind;
		for (const xmlNode *item = array->children; item; item = item->next) {
			if (item->type != XML_ELEMENT_NODE) {
				continue;
			}
			if (!IsRdf(item, "li")) {
				problem = "an array holds " + FromXml(item->name);
				continue;
			}
			value.items.push_back(ReadValue(item));
		}
		return value;
	}

	XmpValue ReadValue(const xmlNode *element) {
		XmpValue value;
		bool structure = false;
		for (const xmlAttr *attribute = element->properties; attribute; attribute = attribute->next) {
			if (IsNamed(attribute->ns, attribute->name, XML, "lang")) {
				value.language = AttributeText(attribute);
			} else if (IsNamed(attribute->ns, attribute->name, RDF, "parseType")) {
				structure = AttributeText(attribute) == "Resource";
			} else if (IsNamed(attribute->ns, attribute->name, RDF, "resource")) {
				value.text = AttributeText(attribute);
			} else if (attribute->ns && FromXml(attribute->ns->href) != RDF && FromXml(attribute->ns->href) != XML) {
				// A structure written as attributes.
				XmpValue field;
				field.text = AttributeText(attribute);
				Add(value.fields, attribute->ns, attribute->name, std::move(field));
				value.kind = XmpValue::Structure;
			}
		}
		if (structure) {
			value.kind = XmpValue::Structure;
			ReadDescription(element, value.fields);
			return Unqualified(std::move(value));
		}
		for (const xmlNode *child = element->children; child; child = child->next) {
			if (child->type == XML_TEXT_NODE || child->type == XML_CDATA_SECTION_NODE) {
				value.text += FromXml(child->content);
			} else if (child->type == XML_ELEMENT_NODE) {
				const std::string language = value.language;
				if (IsRdf(child, "Bag")) {
					value = ReadArray(child, XmpValue::Bag);
				} else if (IsRdf(child, "Seq")) {
					value = ReadArray(child, XmpValue::Seq);
				} else if (IsRdf(child, "Alt")) {
					value = ReadArray(child, XmpValue::Alt);
				} else if (IsRdf(child, "Description")) {
					value = XmpValue();
					value.kind = XmpValue::Structure;
					ReadDescription(child, value.fields);
					value = Unqualified(std::move(value));
				} else {
					problem = "unexpected element " + FromXml(child->name) + " in " + FromXml(element->name);
				}
				value.language = language;
				return value;
			}
		}
		return value;
	}

	// A value with qualifiers is written as a structure whose rdf:value is the value itself.
	static XmpValue Unqualified(XmpValue value) {
		const auto *inner = value.Field(RDF, "value");
		if (!inner) {
			return value;
		}
		XmpValue plain = inner->Value();
		return plain;
	}
};

const xmlNode *FindRdf(const xmlNode *node) {
	for (; node; node = node->next) {
		if (IsRdf(node, "RDF")) {
			return node;
		}
		if (node->type == XML_ELEMENT_NODE && FromXml(node->name) == "xmpmeta") {
			return FindRdf(node->children);
		}
	}
	return nullptr;
}

} // namespace

static void ReadPacketHeader(const std::string &bytes, XmpPacket &packet) {
	const size_t start = bytes.find("<?xpacket");
	const size_t end = start == std::string::npos ? start : bytes.find("?>", start);
	if (end == std::string::npos) {
		return;
	}
	const std::string header = bytes.substr(start, end - start);
	packet.has_bytes = header.find(" bytes=") != std::string::npos;
	packet.has_encoding = header.find(" encoding=") != std::string::npos;
}

XmpPacket ParseXmp(const std::string &bytes) {
	XmpPacket packet;
	ReadPacketHeader(bytes, packet);
	// No network, no entities from outside: the options leave libxml2's own size limits on.
	std::unique_ptr<xmlDoc, void (*)(xmlDoc *)> document(
	    xmlReadMemory(bytes.data(), static_cast<int>(bytes.size()), nullptr, nullptr,
	                  XML_PARSE_NONET | XML_PARSE_NOERROR | XML_PARSE_NOWARNING),
	    [](xmlDoc *doc) { xmlFreeDoc(doc); });
	if (!document) {
		packet.problem = "not well-formed XML";
		return packet;
	}
	const xmlNode *rdf = FindRdf(xmlDocGetRootElement(document.get()));
	if (!rdf) {
		packet.problem = "no rdf:RDF element";
		return packet;
	}
	Reader reader;
	for (const xmlNode *child = rdf->children; child; child = child->next) {
		if (child->type != XML_ELEMENT_NODE) {
			continue;
		}
		if (IsRdf(child, "Description")) {
			reader.ReadDescription(child, packet.properties);
		} else {
			reader.problem = "rdf:RDF holds " + FromXml(child->name);
		}
	}
	packet.problem = reader.problem;
	packet.valid = packet.problem.empty();
	return packet;
}

} // namespace pdf_pdfa
