// PDF/A rules about how the file is written: they concern bytes that a PDF library hides.
#include "pdfa_internal.hpp"
#include "pdfa_lexer.hpp"

#include <qpdf/QPDFXRefEntry.hh>

#include <cmath>
#include <cstring>

namespace pdf_pdfa {

static const Rule HEADER = {"6.1.2", "6.1.2", "The file starts with %PDF-1.n and a line end"};
static const Rule HEADER_COMMENT = {
    "6.1.2", "6.1.2", "The second line is a comment that starts with four bytes above 127"};
static const Rule TRAILER_ID = {"6.1.3", "6.1.3", "The trailer has a file identifier (ID)"};
static const Rule NOT_ENCRYPTED = {"6.1.3", "6.1.3", "The file is not encrypted"};
static const Rule NOTHING_AFTER_EOF = {"6.1.3", "6.1.3", "Nothing follows the last %%EOF but one line end"};
static const Rule XREF_LINE_END = {"6.1.4", "6.1.4", "One line end separates xref from the first subsection"};
static const Rule XREF_SPACE = {"6.1.4", nullptr, "One space separates the two numbers that start an xref subsection"};
static const Rule NO_XREF_STREAM = {"6.1.4", nullptr, "The cross-reference table is not a stream"};
static const Rule HEX_EVEN = {"6.1.6", "6.1.6", "A hexadecimal string has an even number of digits"};
static const Rule HEX_DIGITS = {"6.1.6", "6.1.6", "A hexadecimal string has only the digits 0-9, A-F and a-f"};
static const Rule STREAM_LENGTH = {"6.1.7", "6.1.7.1", "A stream is as long as its Length says"};
static const Rule STREAM_LINE_ENDS = {
    "6.1.7", "6.1.7.1", "A line end follows the word stream and comes before the word endstream"};
static const Rule OBJECT_SPACING = {
    "6.1.8", "6.1.9", "Object numbers, obj and endobj are separated by one space or line end as prescribed"};
static const Rule LIMIT_INTEGER = {"6.1.12", "6.1.13", "Integers are between -2147483648 and 2147483647"};
static const Rule LIMIT_REAL_1 = {"6.1.12", nullptr, "Real numbers are between -32767 and 32767"};
static const Rule LIMIT_REAL_2 = {nullptr, "6.1.13", "Real numbers fit in single precision"};
static const Rule LIMIT_STRING_1 = {"6.1.12", nullptr, "Strings have at most 65535 bytes"};
static const Rule LIMIT_STRING_2 = {nullptr, "6.1.13", "Strings have at most 32767 bytes"};
static const Rule LIMIT_NAME = {"6.1.12", "6.1.13", "Names have at most 127 bytes"};
static const Rule LIMIT_ARRAY = {"6.1.12", nullptr, "Arrays have at most 8191 elements"};
static const Rule LIMIT_DICTIONARY = {"6.1.12", nullptr, "Dictionaries have at most 4095 entries"};
static const Rule LIMIT_OBJECTS = {"6.1.12", "6.1.13", "The file has at most 8388607 objects"};

// Length of the one line end at `at`: 0 when there is none.
static size_t LineEndLength(const std::string &bytes, size_t at) {
	if (at >= bytes.size() || !IsLineEnd(bytes[at])) {
		return 0;
	}
	return bytes[at] == '\r' && at + 1 < bytes.size() && bytes[at + 1] == '\n' ? 2 : 1;
}

static bool StartsWith(const std::string &bytes, size_t at, const char *word) {
	return bytes.compare(at, std::strlen(word), word) == 0;
}

static bool IsDigit(const std::string &bytes, size_t at) {
	return at < bytes.size() && bytes[at] >= '0' && bytes[at] <= '9';
}

static void CheckHeader(Checker &checker) {
	const auto &bytes = checker.bytes;
	const bool version_fits = StartsWith(bytes, 0, "%PDF-") && IsDigit(bytes, 5) && bytes.size() > 8 &&
	                          bytes[6] == '.' && IsDigit(bytes, 7) &&
	                          (checker.part == 1 || (bytes[5] == '1' && bytes[7] <= '7' && IsLineEnd(bytes[8])));
	if (!version_fits) {
		checker.Broken(HEADER, "starts with " + QPDFObjectHandle::newString(bytes.substr(0, 10)).unparse());
	}
	size_t at = 0;
	while (at < bytes.size() && !IsLineEnd(bytes[at])) {
		at++;
	}
	at += LineEndLength(bytes, at);
	bool marked = at + 4 < bytes.size() && bytes[at] == '%';
	for (size_t i = at + 1; marked && i <= at + 4; i++) {
		marked = static_cast<unsigned char>(bytes[i]) > 127;
	}
	if (!marked) {
		checker.Broken(HEADER_COMMENT, "no such comment");
	}
}

static void CheckTrailer(Checker &checker) {
	auto trailer = checker.doc.getTrailer();
	auto id = trailer.getKey("/ID");
	if (!id.isArray() || id.getArrayNItems() == 0 || !id.getArrayItem(0).isString() ||
	    id.getArrayItem(0).getStringValue().empty()) {
		checker.Broken(TRAILER_ID, "no ID");
	}
	if (checker.doc.isEncrypted()) {
		checker.Broken(NOT_ENCRYPTED, "has an Encrypt entry");
	}
	const auto &bytes = checker.bytes;
	const size_t eof = bytes.rfind("%%EOF");
	if (eof == std::string::npos) {
		checker.Broken(NOTHING_AFTER_EOF, "no %%EOF");
	} else if (eof + 5 + LineEndLength(bytes, eof + 5) != bytes.size()) {
		checker.Broken(NOTHING_AFTER_EOF, std::to_string(bytes.size() - eof - 5) + " bytes follow");
	}
	if (trailer.getKey("/Type").isNameAndEquals("/XRef")) {
		checker.Broken(NO_XREF_STREAM, "cross-reference stream");
	}
	if (checker.doc.getObjectCount() > 8388607) {
		checker.Broken(LIMIT_OBJECTS, std::to_string(checker.doc.getObjectCount()) + " objects");
	}
}

// Checks the subsection headers ("0 12") of the table whose first header is at `at`.
static void CheckXrefSubsections(Checker &checker, size_t at) {
	const auto &bytes = checker.bytes;
	while (IsDigit(bytes, at)) {
		Lexer lexer(bytes, at);
		const auto first = lexer.Next();
		const auto count = lexer.Next();
		if (count.kind != Token::Integer) {
			return;
		}
		if (bytes[first.begin + first.text.size()] != ' ' || count.begin != first.begin + first.text.size() + 1) {
			checker.Broken(XREF_SPACE, "at byte " + std::to_string(at));
		}
		for (double i = 0; i < count.Number(); i++) {
			lexer.Next();
			lexer.Next();
			const auto kind = lexer.Next();
			if (kind.text != "n" && kind.text != "f") {
				return;
			}
		}
		at = lexer.Next().begin;
	}
}

static void CheckXrefTables(Checker &checker) {
	const auto &bytes = checker.bytes;
	for (size_t at = bytes.find("xref"); at != std::string::npos; at = bytes.find("xref", at + 4)) {
		if (at == 0 || !IsSpace(bytes[at - 1])) {
			continue; // startxref
		}
		Lexer lexer(bytes, at + 4);
		const auto first = lexer.Next();
		// A table and not the same letters by chance: two numbers and a 10-digit offset follow.
		if (first.kind != Token::Integer || lexer.Next().kind != Token::Integer || lexer.Next().text.size() != 10) {
			continue;
		}
		if (at + 4 + LineEndLength(bytes, at + 4) != first.begin || LineEndLength(bytes, at + 4) == 0) {
			checker.Broken(XREF_LINE_END, "at byte " + std::to_string(at));
		}
		CheckXrefSubsections(checker, first.begin);
	}
}

static void CheckToken(Checker &checker, const Token &token, int object_id) {
	switch (token.kind) {
	case Token::Integer:
		if (token.Number() > 2147483647.0 || token.Number() < -2147483648.0) {
			checker.Broken(LIMIT_INTEGER, token.text.substr(0, 40), object_id, 0);
		}
		break;
	case Token::Real: {
		const double size = std::fabs(token.Number());
		if (size > 32767) {
			checker.Broken(LIMIT_REAL_1, token.text.substr(0, 40), object_id, 0);
		}
		if (size > 3.403e38 || (size != 0 && size < 1.175e-38)) {
			checker.Broken(LIMIT_REAL_2, token.text.substr(0, 40), object_id, 0);
		}
		break;
	}
	case Token::Name:
		if (token.text.size() > 127) {
			checker.Broken(LIMIT_NAME, std::to_string(token.text.size()) + " bytes", object_id, 0);
		}
		break;
	case Token::HexString:
		if (token.hex_digits % 2 != 0) {
			checker.Broken(HEX_EVEN, std::to_string(token.hex_digits) + " digits", object_id, 0);
		}
		if (!token.only_hex) {
			checker.Broken(HEX_DIGITS, "another character", object_id, 0);
		}
		// fall through: it is also a string
	case Token::String:
		if (token.text.size() > 65535) {
			checker.Broken(LIMIT_STRING_1, std::to_string(token.text.size()) + " bytes", object_id, 0);
		}
		if (token.text.size() > 32767) {
			checker.Broken(LIMIT_STRING_2, std::to_string(token.text.size()) + " bytes", object_id, 0);
		}
		break;
	default:
		break;
	}
}

// Checks the tokens of one object and returns the word that ends it: endobj, stream or nothing.
static Token CheckValue(Checker &checker, Lexer &lexer, int object_id) {
	std::vector<size_t> sizes; // elements so far in each open array or dictionary
	for (;;) {
		const auto token = lexer.Next();
		if (token.kind == Token::End) {
			return token;
		}
		if (token.kind == Token::Word && token.text != "R" && token.text != "true" && token.text != "false" &&
		    token.text != "null") {
			return token;
		}
		if (token.kind == Token::ArrayClose || token.kind == Token::DictClose) {
			if (sizes.empty()) {
				return Token();
			}
			if (token.kind == Token::ArrayClose && sizes.back() > 8191) {
				checker.Broken(LIMIT_ARRAY, std::to_string(sizes.back()) + " elements", object_id, 0);
			}
			if (token.kind == Token::DictClose && sizes.back() / 2 > 4095) {
				checker.Broken(LIMIT_DICTIONARY, std::to_string(sizes.back() / 2) + " entries", object_id, 0);
			}
			sizes.pop_back();
			continue;
		}
		if (!sizes.empty()) {
			// "12 0 R" is one element: its R takes back one of the two numbers.
			sizes.back() += token.text == "R" ? static_cast<size_t>(-1) : 1;
		}
		if (token.kind == Token::ArrayOpen || token.kind == Token::DictOpen) {
			sizes.push_back(0);
		}
		CheckToken(checker, token, object_id);
	}
}

static void CheckStream(Checker &checker, Lexer &lexer, int object_id, QPDFObjectHandle stream) {
	const auto &bytes = checker.bytes;
	const size_t line_end = LineEndLength(bytes, lexer.position);
	if (line_end == 0 || (line_end == 1 && bytes[lexer.position] == '\r')) {
		checker.Broken(STREAM_LINE_ENDS, "no line end after stream", object_id, 0);
	}
	const size_t start = lexer.position + line_end;
	auto length = stream.isStream() ? stream.getDict().getKey("/Length") : QPDFObjectHandle::newNull();
	if (!length.isInteger() || length.getIntValue() < 0) {
		checker.Broken(STREAM_LENGTH, "no Length", object_id, 0);
		return;
	}
	const size_t end = start + static_cast<size_t>(length.getIntValue());
	if (end < bytes.size() && StartsWith(bytes, end + LineEndLength(bytes, end), "endstream")) {
		if (LineEndLength(bytes, end) == 0) {
			checker.Broken(STREAM_LINE_ENDS, "no line end before endstream", object_id, 0);
		}
		return;
	}
	checker.Broken(STREAM_LENGTH, "Length says " + std::to_string(length.getIntValue()), object_id, 0);
}

static void CheckObject(Checker &checker, const QPDFObjGen &id, size_t at) {
	const auto &bytes = checker.bytes;
	Lexer lexer(bytes, at);
	const auto number = lexer.Next();
	const auto generation = lexer.Next();
	const auto keyword = lexer.Next();
	if (number.kind != Token::Integer || generation.kind != Token::Integer || keyword.text != "obj") {
		return;
	}
	auto one_space = [&](const Token &left, const Token &right) {
		return right.begin == left.begin + left.text.size() + 1;
	};
	const bool starts_line = number.begin == 0 || IsLineEnd(bytes[number.begin - 1]);
	if (!starts_line || !one_space(number, generation) || !one_space(generation, keyword) ||
	    LineEndLength(bytes, lexer.position) == 0) {
		checker.Broken(OBJECT_SPACING, "around " + number.text + " " + generation.text + " obj", id.getObj(), 0);
	}
	auto last = CheckValue(checker, lexer, id.getObj());
	if (last.text == "stream") {
		CheckStream(checker, lexer, id.getObj(), checker.doc.getObject(id));
		const size_t end = bytes.find("endstream", lexer.position);
		if (end == std::string::npos) {
			return;
		}
		lexer.position = end + 9;
		last = lexer.Next();
	}
	if (last.text == "endobj" &&
	    (!IsLineEnd(bytes[last.begin - 1]) || LineEndLength(bytes, last.begin + last.text.size()) == 0)) {
		checker.Broken(OBJECT_SPACING, "around endobj", id.getObj(), 0);
	}
}

// Objects kept in an object stream have no obj and endobj, but the same limits hold for them.
static void CheckObjectStream(Checker &checker, QPDFObjectHandle stream) {
	if (!stream.isStream() || !stream.getDict().getKey("/First").isInteger()) {
		return;
	}
	const auto buffer = stream.getStreamData(qpdf_dl_generalized);
	const std::string data(reinterpret_cast<const char *>(buffer->getBuffer()), buffer->getSize());
	Lexer lexer(data, static_cast<size_t>(stream.getDict().getKey("/First").getIntValue()));
	CheckValue(checker, lexer, ObjectId(stream));
}

void CheckFileStructure(Checker &checker) {
	CheckHeader(checker);
	CheckTrailer(checker);
	CheckXrefTables(checker);
	std::set<int> object_streams;
	for (const auto &entry : checker.doc.getXRefTable()) {
		if (entry.second.getType() == 1) {
			CheckObject(checker, entry.first, static_cast<size_t>(entry.second.getOffset()));
		} else if (entry.second.getType() == 2 && object_streams.insert(entry.second.getObjStreamNumber()).second) {
			CheckObjectStream(checker, checker.doc.getObject(entry.second.getObjStreamNumber(), 0));
		}
	}
}

} // namespace pdf_pdfa
