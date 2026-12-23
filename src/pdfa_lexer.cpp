#include "pdfa_lexer.hpp"

#include <cstdlib>
#include <cstring>

namespace pdf_pdfa {

bool IsSpace(char c) {
	return c == ' ' || c == '\n' || c == '\r' || c == '\t' || c == '\f' || c == '\0';
}

bool IsLineEnd(char c) {
	return c == '\n' || c == '\r';
}

static bool IsDelimiter(char c) {
	return c != '\0' && std::strchr("()<>[]{}/%", c) != nullptr;
}

static int HexValue(char c) {
	if (c >= '0' && c <= '9') {
		return c - '0';
	}
	if (c >= 'a' && c <= 'f') {
		return c - 'a' + 10;
	}
	return c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

double Token::Number() const {
	return std::strtod(text.c_str(), nullptr);
}

void Lexer::SkipSpace() {
	while (position < data.size()) {
		if (data[position] == '%') {
			while (position < data.size() && !IsLineEnd(data[position])) {
				position++;
			}
		} else if (IsSpace(data[position])) {
			position++;
		} else {
			return;
		}
	}
}

void Lexer::ReadString(Token &token) {
	token.kind = Token::String;
	int depth = 1;
	while (position < data.size()) {
		char c = data[position++];
		if (c == '\\' && position < data.size()) {
			c = data[position++];
			if (c >= '0' && c <= '7') {
				int value = c - '0';
				for (int i = 0; i < 2 && position < data.size() && data[position] >= '0' && data[position] <= '7';
				     i++) {
					value = value * 8 + (data[position++] - '0');
				}
				token.text += static_cast<char>(value);
			} else if (IsLineEnd(c)) {
				if (c == '\r' && position < data.size() && data[position] == '\n') {
					position++;
				}
			} else {
				const char *from = "nrtbf", *to = "\n\r\t\b\f";
				const char *escape = std::strchr(from, c);
				token.text += c != '\0' && escape ? to[escape - from] : c;
			}
			continue;
		}
		if (c == '(') {
			depth++;
		} else if (c == ')' && --depth == 0) {
			return;
		}
		token.text += c;
	}
}

void Lexer::ReadHexString(Token &token) {
	token.kind = Token::HexString;
	int high = -1;
	while (position < data.size() && data[position] != '>') {
		const char c = data[position++];
		if (IsSpace(c)) {
			continue;
		}
		token.hex_digits++;
		const int value = HexValue(c);
		if (value < 0) {
			token.only_hex = false;
		} else if (high < 0) {
			high = value;
		} else {
			token.text += static_cast<char>(high * 16 + value);
			high = -1;
		}
	}
	if (high >= 0) {
		token.text += static_cast<char>(high * 16);
	}
	position++;
}

void Lexer::ReadName(Token &token) {
	token.kind = Token::Name;
	while (position < data.size() && !IsSpace(data[position]) && !IsDelimiter(data[position])) {
		const char c = data[position++];
		if (c == '#' && position + 1 < data.size() && HexValue(data[position]) >= 0 &&
		    HexValue(data[position + 1]) >= 0) {
			token.text += static_cast<char>(HexValue(data[position]) * 16 + HexValue(data[position + 1]));
			position += 2;
		} else {
			token.text += c;
		}
	}
}

Token Lexer::Next() {
	SkipSpace();
	Token token;
	token.begin = position;
	if (position >= data.size()) {
		return token;
	}
	const char c = data[position++];
	const bool doubled = position < data.size() && data[position] == c;
	switch (c) {
	case '(':
		ReadString(token);
		return token;
	case '/':
		ReadName(token);
		return token;
	case '[':
		token.kind = Token::ArrayOpen;
		return token;
	case ']':
		token.kind = Token::ArrayClose;
		return token;
	case '<':
		if (doubled) {
			position++;
			token.kind = Token::DictOpen;
		} else {
			ReadHexString(token);
		}
		return token;
	case '>':
		if (doubled) {
			position++;
		}
		token.kind = Token::DictClose;
		return token;
	default:
		break;
	}
	token.text = c;
	if (!IsDelimiter(c)) {
		while (position < data.size() && !IsSpace(data[position]) && !IsDelimiter(data[position])) {
			token.text += data[position++];
		}
	}
	const size_t digits = token.text.find_first_not_of("0123456789", c == '+' || c == '-' ? 1 : 0);
	const bool has_digit = token.text.find_first_of("0123456789") != std::string::npos;
	if (has_digit && digits == std::string::npos) {
		token.kind = Token::Integer;
	} else if (has_digit && token.text.find_first_not_of("+-.0123456789") == std::string::npos) {
		token.kind = Token::Real;
	} else {
		token.kind = Token::Word;
	}
	return token;
}

} // namespace pdf_pdfa
