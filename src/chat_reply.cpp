#include "chat_reply.hpp"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <stdexcept>

namespace pdf_ocr {

std::string JsonText(const std::string &text) {
	std::string out = "\"";
	for (const char c : text) {
		if (c == '"' || c == '\\') {
			out += '\\';
			out += c;
		} else if (static_cast<unsigned char>(c) < 0x20) {
			char escape[8];
			std::snprintf(escape, sizeof escape, "\\u%04x", static_cast<unsigned>(c));
			out += escape;
		} else {
			out += c;
		}
	}
	return out + "\"";
}

static std::string FromJsonText(const std::string &json, size_t at) {
	std::string out;
	const auto unit = [&](size_t digits) {
		return digits + 4 <= json.size()
		           ? static_cast<uint32_t>(std::strtoul(json.substr(digits, 4).c_str(), nullptr, 16))
		           : 0xFFFDU;
	};
	for (size_t i = at; i < json.size(); i++) {
		if (json[i] == '"') {
			return out;
		}
		if (json[i] != '\\') {
			out += json[i];
			continue;
		}
		if (++i == json.size()) {
			break;
		}
		switch (json[i]) {
		case 'n':
			out += '\n';
			break;
		case 't':
			out += '\t';
			break;
		case 'r':
		case 'b':
		case 'f':
			break;
		case 'u': {
			uint32_t c = unit(i + 1);
			i += 4;
			if (c >= 0xD800 && c < 0xDC00 && json.compare(i + 1, 2, "\\u") == 0) {
				c = 0x10000 + ((c - 0xD800) << 10) + (unit(i + 3) - 0xDC00);
				i += 6;
			}
			if (c < 0x80) {
				out += static_cast<char>(c);
			} else if (c < 0x800) {
				out += static_cast<char>(0xC0 | (c >> 6));
				out += static_cast<char>(0x80 | (c & 0x3F));
			} else if (c < 0x10000) {
				out += static_cast<char>(0xE0 | (c >> 12));
				out += static_cast<char>(0x80 | ((c >> 6) & 0x3F));
				out += static_cast<char>(0x80 | (c & 0x3F));
			} else {
				out += static_cast<char>(0xF0 | ((c >> 18) & 7));
				out += static_cast<char>(0x80 | ((c >> 12) & 0x3F));
				out += static_cast<char>(0x80 | ((c >> 6) & 0x3F));
				out += static_cast<char>(0x80 | (c & 0x3F));
			}
			break;
		}
		default:
			out += json[i];
		}
	}
	throw std::runtime_error("the reply breaks off");
}

// Where the value of `key` starts after `from`, or npos. Quotes inside a text are escaped, so that
// a page which shows such a key cannot be taken for one.
static size_t ValueOf(const std::string &json, const std::string &key, size_t from) {
	const size_t name = from == std::string::npos ? from : json.find("\"" + key + "\"", from);
	const size_t colon = name == std::string::npos ? name : json.find(':', name + key.size() + 2);
	return colon == std::string::npos ? colon : json.find_first_not_of(" \t\r\n", colon + 1);
}

std::string TextOfChatReply(const std::string &reply, bool &is_cut) {
	const size_t choices = ValueOf(reply, "choices", 0);
	const size_t content = ValueOf(reply, "content", ValueOf(reply, "message", choices));
	if (content == std::string::npos || reply[content] != '"') {
		throw std::runtime_error("the reply holds no text: " + reply.substr(0, 300));
	}
	const size_t reason = ValueOf(reply, "finish_reason", choices);
	is_cut = reason != std::string::npos && reply.compare(reason, 8, "\"length\"") == 0;
	return FromJsonText(reply, content + 1);
}

} // namespace pdf_ocr
