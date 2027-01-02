// What the pdfa_*.cpp sources share. C++17, without duckdb headers.
#pragma once

#include "pdfa_check.hpp"

#include <qpdf/QPDF.hh>
#include <qpdf/QPDFObjectHandle.hh>

#include <map>
#include <set>
#include <string>
#include <tuple>
#include <vector>

namespace pdf_pdfa {

// A requirement, with its clause in part 1 and in parts 2 and 3. A null clause means that the
// part does not ask for it.
struct Rule {
	const char *part1;
	const char *part2;
	const char *text;
};

class Checker {
public:
	Checker(QPDF &doc, const std::string &bytes, int part, char conformance, bool embedded)
	    : doc(doc), bytes(bytes), part(part), conformance(conformance), embedded(embedded) {
	}

	// Records that `where` breaks `rule`, once for each rule, page and object.
	void Broken(const Rule &rule, const std::string &detail, QPDFObjectHandle where = QPDFObjectHandle(), int page = 0);
	void Broken(const Rule &rule, const std::string &detail, int object_id, int page);

	// The content of a stream. One that cannot be decoded breaks a rule and is read as empty.
	std::string Decode(QPDFObjectHandle stream, int page = 0);

	QPDF &doc;
	const std::string &bytes;
	const int part;
	const char conformance; // 'b', 'u' or 'a'
	const bool embedded;    // a file inside the file: its own attachments are not opened
	// Colour space of the PDF/A output profile as ICC writes it, "RGB ", "CMYK" or "GRAY"; empty without one.
	std::string output_color;
	std::vector<Finding> findings;

private:
	std::set<std::tuple<std::string, std::string, int, int>> reported;
};

// Each looks at one side of the file and calls Broken for what it finds.
void CheckFileStructure(Checker &checker); // header, trailer, cross-reference table, how objects are written
void CheckObjects(Checker &checker);       // streams, filters, attachments, actions
void CheckDocument(Checker &checker);      // catalog, forms, layers, annotations
void CheckOutputIntents(Checker &checker); // sets output_color, so it runs before the pages
void CheckPages(Checker &checker);         // content streams with their colours, pictures and fonts
void CheckMetadata(Checker &checker);      // XMP

struct Token;
void CheckToken(Checker &checker, const Token &token, int object_id, int page); // limits of numbers, names, strings

// Checks a PDF that is attached to a PDF/A-2 file, against the level it says it has.
Report CheckAttachedPdf(const std::string &pdf_bytes);

// The number of an indirect object, 0 for a direct one.
int ObjectId(QPDFObjectHandle object);

// Whether an entry is there and true.
bool IsTrue(QPDFObjectHandle entry);

// The content of a stream, empty when it cannot be decoded: for a caller that reports that in its own way.
std::string DecodedOrEmpty(QPDFObjectHandle stream);

} // namespace pdf_pdfa
