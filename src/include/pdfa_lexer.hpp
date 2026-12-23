// Reads PDF tokens and keeps how they were written, which PDF/A has rules about.
#pragma once

#include <string>

namespace pdf_pdfa {

struct Token {
	enum Kind { End, Integer, Real, Name, String, HexString, ArrayOpen, ArrayClose, DictOpen, DictClose, Word };
	Kind kind = End;
	std::string text;   // numbers and words as written, names and strings decoded
	size_t begin = 0;   // offset of the first byte
	size_t hex_digits = 0;    // HexString: characters between the brackets that are not white space
	bool only_hex = true;     // HexString: all of those are hexadecimal digits

	double Number() const;
	bool IsNumber() const {
		return kind == Integer || kind == Real;
	}
};

class Lexer {
public:
	Lexer(const std::string &data, size_t position = 0) : data(data), position(position) {
	}

	Token Next();

	const std::string &data;
	size_t position;

private:
	void SkipSpace();
	void ReadString(Token &token);
	void ReadHexString(Token &token);
	void ReadName(Token &token);
};

bool IsSpace(char c);
bool IsLineEnd(char c);

} // namespace pdf_pdfa
