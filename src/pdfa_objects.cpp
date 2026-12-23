// PDF/A rules that hold for an object wherever it is: streams and their filters, attached files, actions.
#include "pdfa_internal.hpp"

#include <qpdf/Buffer.hh>
#include <qpdf/QUtil.hh>

namespace pdf_pdfa {

static const Rule NO_EXTERNAL_STREAM = {"6.1.7", "6.1.7.1", "A stream does not take its data from another file"};
static const Rule NO_LZW = {"6.1.10", "6.1.7.2", "The LZW filter is not used"};
static const Rule KNOWN_FILTER = {nullptr, "6.1.7.2", "Streams use only filters that the PDF standard lists"};
static const Rule UTF8_NAME = {nullptr, "6.1.8", "Names of fonts, colorants and structure types are valid UTF-8"};
static const Rule NO_ATTACHMENT = {"6.1.11", nullptr, "No files are attached"};
static const Rule ATTACHMENT_NAMES = {nullptr, "6.8", "An attached file has its name under both F and UF"};
static const Rule ATTACHMENT_IS_PDFA = {nullptr, "6.8", "An attached file is itself PDF/A-1 or PDF/A-2"};
static const Rule ATTACHMENT_RELATION = {nullptr, "6.8", "An attached file says how it relates to the document"};
static const Rule ATTACHMENT_ASSOCIATED = {nullptr, "6.8", "An attached file is in the AF array of what it belongs to"};
static const Rule ATTACHMENT_TYPE = {nullptr, "6.8", "An attached file has its media type in Subtype"};
static const Rule ACTION_TYPE = {"6.6.1", "6.5.1", "Actions are of the permitted types"};
static const Rule NAMED_ACTION = {"6.6.1", "6.5.1", "Named actions are NextPage, PrevPage, FirstPage or LastPage"};

static std::vector<QPDFObjectHandle> ArrayOrOne(QPDFObjectHandle value) {
	if (value.isArray()) {
		return value.getArrayAsVector();
	}
	return value.isNull() ? std::vector<QPDFObjectHandle>() : std::vector<QPDFObjectHandle> {value};
}

static void CheckFilters(Checker &checker, QPDFObjectHandle stream) {
	static const std::set<std::string> known = {"/ASCIIHexDecode", "/ASCII85Decode", "/FlateDecode", "/RunLengthDecode",
	                                            "/CCITTFaxDecode", "/JBIG2Decode",   "/DCTDecode",   "/JPXDecode"};
	auto dict = stream.getDict();
	for (const char *key : {"/F", "/FFilter", "/FDecodeParms"}) {
		if (dict.hasKey(key)) {
			checker.Broken(NO_EXTERNAL_STREAM, std::string("has ") + key, stream);
		}
	}
	const auto parameters = ArrayOrOne(dict.getKey("/DecodeParms"));
	size_t index = 0;
	for (auto &filter : ArrayOrOne(dict.getKey("/Filter"))) {
		const std::string name = filter.isName() ? filter.getName() : filter.unparse();
		const size_t position = index++;
		if (name == "/LZWDecode") {
			checker.Broken(NO_LZW, name, stream);
		} else if (name == "/Crypt") {
			const bool identity = position < parameters.size() && parameters[position].isDictionary() &&
			                      parameters[position].getKeyIfDict("/Name").isNameAndEquals("/Identity");
			if (!identity) {
				checker.Broken(KNOWN_FILTER, name, stream);
			}
		} else if (!known.count(name)) {
			checker.Broken(KNOWN_FILTER, name, stream);
		}
	}
}

static void CheckAttachment(Checker &checker, QPDFObjectHandle file) {
	checker.Broken(NO_ATTACHMENT, "EF entry in a file specification", file);
	if (!file.hasKey("/F") || !file.hasKey("/UF")) {
		checker.Broken(ATTACHMENT_NAMES, file.hasKey("/F") ? "no UF" : "no F", file);
	}
	auto stream = file.getKey("/EF").getKeyIfDict("/F");
	if (!stream.isStream()) {
		return;
	}
	if (checker.part == 3) {
		if (!file.getKey("/AFRelationship").isName()) {
			checker.Broken(ATTACHMENT_RELATION, "no AFRelationship", file);
		}
		if (!stream.getDict().getKey("/Subtype").isName()) {
			checker.Broken(ATTACHMENT_TYPE, "no Subtype", file);
		}
		return;
	}
	if (checker.part != 2 || checker.embedded) {
		return;
	}
	const auto data = stream.getStreamData(qpdf_dl_generalized);
	const std::string bytes(reinterpret_cast<const char *>(data->getBuffer()), data->getSize());
	std::string problem = "not a PDF";
	if (bytes.compare(0, 5, "%PDF-") == 0) {
		const auto report = CheckAttachedPdf(bytes);
		problem = report.findings.empty() ? "" : report.findings[0].requirement;
	}
	if (!problem.empty()) {
		checker.Broken(ATTACHMENT_IS_PDFA, problem, file);
	}
}

static void CheckAction(Checker &checker, QPDFObjectHandle action) {
	static const std::set<std::string> permitted = {"/GoTo", "/GoToR", "/Thread", "/URI", "/Named", "/SubmitForm"};
	const std::string type = action.getKey("/S").getName();
	if (!permitted.count(type) && !(type == "/GoToE" && checker.part > 1)) {
		checker.Broken(ACTION_TYPE, type, action);
	}
	if (type == "/Named") {
		static const std::set<std::string> names = {"/NextPage", "/PrevPage", "/FirstPage", "/LastPage"};
		auto name = action.getKey("/N");
		if (!name.isName() || !names.count(name.getName())) {
			checker.Broken(NAMED_ACTION, name.unparse(), action);
		}
	}
}

static void CheckUtf8Name(Checker &checker, QPDFObjectHandle name) {
	bool has_8bit = false, utf8 = true, utf16 = false;
	if (name.isName()) {
		QUtil::analyze_encoding(name.getName(), has_8bit, utf8, utf16);
	}
	if (has_8bit && !utf8) {
		checker.Broken(UTF8_NAME, name.unparse(), name);
	}
}

// Visits one object and what is written directly inside it. `key` is where it was found.
static void Visit(Checker &checker, QPDFObjectHandle object, const std::string &key, int depth) {
	if (depth > 100) {
		return;
	}
	if (object.isStream()) {
		CheckFilters(checker, object);
		object = object.getDict();
	}
	if (object.isArray()) {
		const auto items = object.getArrayAsVector();
		if (items.size() > 1 && items[0].isNameAndEquals("/Separation")) {
			CheckUtf8Name(checker, items[1]);
		}
		for (auto &item : items) {
			if (key == "/Next" && item.isDictionary() && item.getKey("/S").isName()) {
				CheckAction(checker, item);
			}
			if (!item.isIndirect()) {
				Visit(checker, item, "", depth + 1);
			}
		}
		return;
	}
	if (!object.isDictionary()) {
		return;
	}
	if (object.hasKey("/EF")) {
		CheckAttachment(checker, object);
	}
	if (object.getKey("/Type").isNameAndEquals("/Font")) {
		CheckUtf8Name(checker, object.getKey("/BaseFont"));
	}
	for (auto &entry : object.getDictAsMap()) {
		if ((entry.first == "/A" || entry.first == "/OpenAction" || entry.first == "/Next" || key == "/AA") &&
		    entry.second.isDictionary() && entry.second.getKey("/S").isName()) {
			CheckAction(checker, entry.second);
		}
		if (!entry.second.isIndirect()) {
			Visit(checker, entry.second, entry.first, depth + 1);
		}
	}
}

// Part 3: a file specification with a file must be in some AF array.
static void CheckAssociated(Checker &checker) {
	std::set<QPDFObjGen> associated;
	std::vector<QPDFObjectHandle> attached;
	for (auto &object : checker.doc.getAllObjects()) {
		auto dict = object.isStream() ? object.getDict() : object;
		for (auto &file : ArrayOrOne(dict.getKeyIfDict("/AF"))) {
			associated.insert(file.getObjGen());
		}
		if (dict.isDictionary() && dict.hasKey("/EF")) {
			attached.push_back(object);
		}
	}
	for (auto &file : attached) {
		if (!associated.count(file.getObjGen())) {
			checker.Broken(ATTACHMENT_ASSOCIATED, "in no AF array", file);
		}
	}
}

void CheckObjects(Checker &checker) {
	if (checker.part == 3) {
		CheckAssociated(checker);
	}
	for (auto &object : checker.doc.getAllObjects()) {
		Visit(checker, object, "", 0);
	}
	if (checker.doc.getRoot().getKey("/Names").getKeyIfDict("/EmbeddedFiles").isDictionary()) {
		checker.Broken(NO_ATTACHMENT, "EmbeddedFiles in the catalog");
	}
}

} // namespace pdf_pdfa
