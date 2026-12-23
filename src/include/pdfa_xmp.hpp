// XMP metadata as PDF/A looks at it: properties with their values, and the types they must have.
#pragma once

#include <map>
#include <string>
#include <utility>
#include <vector>

class QPDF;

namespace pdf_pdfa {

struct XmpValue;

struct XmpProperty {
	std::string space; // namespace URI
	std::string prefix;
	std::string name;
	// Exactly one element. A vector, because the type is not complete here yet.
	std::vector<XmpValue> value;

	const XmpValue &Value() const;
};

struct XmpValue {
	enum Kind { Text, Structure, Bag, Seq, Alt };
	Kind kind = Text;
	std::string text;
	std::string language;             // xml:lang
	std::vector<XmpProperty> fields;  // Structure
	std::vector<XmpValue> items;      // Bag, Seq, Alt

	const XmpProperty *Field(const std::string &space, const std::string &name) const;
};

struct XmpPacket {
	bool valid = false; // well-formed XML and RDF
	std::string problem;
	bool has_bytes = false;    // attributes of the packet header
	bool has_encoding = false;
	std::vector<XmpProperty> properties;

	const XmpProperty *Find(const std::string &space, const std::string &name) const;
};

XmpPacket ParseXmp(const std::string &bytes);

// "2b" from the metadata's PDF/A identification; "2b" also when it has none.
// Conformance A is what B and U ask for, and a tagged structure, which is not checked.
std::string ClaimedLevel(QPDF &doc);

// The properties that a file may use, and their value types.
class XmpSchemas {
public:
	// `part` of ISO 19005: part 1 builds on the XMP specification of 2004, the others on that of 2005.
	explicit XmpSchemas(int part);

	// Empty when the property is not defined.
	std::string TypeOf(const std::string &space, const std::string &name) const;
	bool Fits(const XmpValue &value, const std::string &type) const;
	bool IsDefinedType(const std::string &type) const;

	void AddProperty(const std::string &space, const std::string &name, const std::string &type);
	struct StructureType {
		std::string space;
		std::map<std::string, std::string> fields; // name to type
	};
	void AddType(const std::string &name, const StructureType &type);

private:
	std::map<std::pair<std::string, std::string>, std::string> properties;
	std::map<std::string, StructureType> structures;
};

} // namespace pdf_pdfa
