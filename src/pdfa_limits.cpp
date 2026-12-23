// PDF/A limits on single numbers, names and strings, in objects and in content streams.
#include "pdfa_internal.hpp"
#include "pdfa_lexer.hpp"

#include <cmath>

namespace pdf_pdfa {

static const Rule HEX_EVEN = {"6.1.6", "6.1.6", "A hexadecimal string has an even number of digits"};
static const Rule HEX_DIGITS = {"6.1.6", "6.1.6", "A hexadecimal string has only the digits 0-9, A-F and a-f"};
static const Rule LIMIT_INTEGER = {"6.1.12", "6.1.13", "Integers are between -2147483648 and 2147483647"};
static const Rule LIMIT_REAL_1 = {"6.1.12", nullptr, "Real numbers are between -32767 and 32767"};
static const Rule LIMIT_REAL_2 = {nullptr, "6.1.13", "Real numbers fit in single precision"};
static const Rule LIMIT_STRING_1 = {"6.1.12", nullptr, "Strings have at most 65535 bytes"};
static const Rule LIMIT_STRING_2 = {nullptr, "6.1.13", "Strings have at most 32767 bytes"};
static const Rule LIMIT_NAME = {"6.1.12", "6.1.13", "Names have at most 127 bytes"};

void CheckToken(Checker &checker, const Token &token, int object_id, int page) {
	switch (token.kind) {
	case Token::Integer:
		if (token.Number() > 2147483647.0 || token.Number() < -2147483648.0) {
			checker.Broken(LIMIT_INTEGER, token.text.substr(0, 40), object_id, page);
		}
		break;
	case Token::Real: {
		const double size = std::fabs(token.Number());
		if (size > 32767) {
			checker.Broken(LIMIT_REAL_1, token.text.substr(0, 40), object_id, page);
		}
		if (size > 3.403e38 || (size != 0 && size < 1.175e-38)) {
			checker.Broken(LIMIT_REAL_2, token.text.substr(0, 40), object_id, page);
		}
		break;
	}
	case Token::Name:
		if (token.text.size() > 127) {
			checker.Broken(LIMIT_NAME, std::to_string(token.text.size()) + " bytes", object_id, page);
		}
		break;
	case Token::HexString:
		if (token.hex_digits % 2 != 0) {
			checker.Broken(HEX_EVEN, std::to_string(token.hex_digits) + " digits", object_id, page);
		}
		if (!token.only_hex) {
			checker.Broken(HEX_DIGITS, "another character", object_id, page);
		}
		// fall through: it is also a string
	case Token::String:
		if (token.text.size() > 65535) {
			checker.Broken(LIMIT_STRING_1, std::to_string(token.text.size()) + " bytes", object_id, page);
		}
		if (token.text.size() > 32767) {
			checker.Broken(LIMIT_STRING_2, std::to_string(token.text.size()) + " bytes", object_id, page);
		}
		break;
	default:
		break;
	}
}

} // namespace pdf_pdfa
