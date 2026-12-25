// Reads the tables scripts/pack_cmaps.py packs, whose docstring describes the format.

#include "cjk_cmaps.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <map>
#include <memory>
#include <mutex>
#include <vector>
#include <zlib.h>

extern const unsigned char PDF_PACKED_CMAPS[];
extern const size_t PDF_PACKED_CMAPS_SIZE;

namespace duckdb {
namespace pdf_page {

namespace {

struct CodeRange {
	int bytes; // in a code
	uint32_t low, high;
	uint32_t value; // of `low`; the codes after it count up from there
};

class Unpacker {
public:
	Unpacker(const unsigned char *data, size_t size) : at(data), end(data + size) {
	}

	uint32_t Number() {
		uint32_t number = 0;
		for (int shift = 0; at < end && shift < 35; shift += 7) {
			const unsigned char byte = *at++;
			number |= static_cast<uint32_t>(byte & 127) << shift;
			if (byte < 128) {
				break;
			}
		}
		return number;
	}

	std::string Text(size_t length) {
		length = std::min(length, static_cast<size_t>(end - at));
		std::string text(reinterpret_cast<const char *>(at), length);
		at += length;
		return text;
	}

	uint32_t Word() {
		uint32_t word = 0;
		for (int shift = 0; at < end && shift < 32; shift += 8) {
			word |= static_cast<uint32_t>(*at++) << shift;
		}
		return word;
	}

	std::vector<CodeRange> Ranges() {
		std::vector<CodeRange> ranges;
		for (int bytes = 1; bytes <= 4; bytes++) {
			uint32_t code = 0, value = 0;
			for (uint32_t left = Number(); left > 0 && at < end; left--) {
				CodeRange range;
				range.bytes = bytes;
				range.low = code + Number();
				range.high = code = range.low + Number();
				const uint32_t step = Number();
				range.value = value + ((step >> 1) ^ (0u - (step & 1)));
				value = range.value + range.high - range.low;
				ranges.push_back(range);
			}
		}
		return ranges;
	}

	bool Done() const {
		return at >= end;
	}

private:
	const unsigned char *at, *end;
};

struct PackedCMap {
	std::string name;
	size_t base; // one more than the index of the map this one changes; 0 for none
	std::vector<CodeRange> ranges;
};

struct Collection {
	std::string name;
	std::string packed;
	size_t size = 0;
	std::vector<PackedCMap> cmaps;      // empty until used
	std::vector<uint32_t> character_of; // of each glyph; 0 where there is none

	void Unpack() {
		if (!cmaps.empty()) {
			return;
		}
		std::vector<unsigned char> data(size);
		uLongf written = static_cast<uLongf>(size);
		if (uncompress(data.data(), &written, reinterpret_cast<const Bytef *>(packed.data()),
		               static_cast<uLong>(packed.size())) != Z_OK) {
			return;
		}
		Unpacker unpacker(data.data(), written);
		for (uint32_t left = unpacker.Number(); left > 0; left--) {
			PackedCMap cmap;
			cmap.name = unpacker.Text(unpacker.Number());
			cmap.base = std::min<size_t>(unpacker.Number(), cmaps.size());
			cmap.ranges = unpacker.Ranges();
			cmaps.push_back(std::move(cmap));
		}
		for (const auto &range : unpacker.Ranges()) {
			if (range.high > 0xFFFF) {
				continue;
			}
			character_of.resize(std::max<size_t>(character_of.size(), range.high + 1));
			for (uint32_t glyph = range.low; glyph <= range.high; glyph++) {
				character_of[glyph] = range.value + glyph - range.low;
			}
		}
	}

	// The map called `name` with the maps it builds on, the first of them first.
	std::vector<const PackedCMap *> Find(const std::string &name) const {
		std::vector<const PackedCMap *> found;
		for (size_t i = 0; i < cmaps.size() && found.empty(); i++) {
			if (cmaps[i].name == name) {
				for (size_t index = i + 1; index > 0; index = cmaps[index - 1].base) {
					found.insert(found.begin(), &cmaps[index - 1]);
				}
			}
		}
		return found;
	}
};

void AppendHex(std::string &text, uint32_t code, int bytes) {
	static const char DIGITS[] = "0123456789ABCDEF";
	text += '<';
	for (int digit = 2 * bytes - 1; digit >= 0; digit--) {
		text += DIGITS[code >> (4 * digit) & 15];
	}
	text += '>';
}

// A character as UTF-16 has it in one number, of two or four bytes.
uint32_t Utf16(uint32_t character) {
	if (character < 0x10000) {
		return character;
	}
	return (0xD800 + ((character - 0x10000) >> 10)) << 16 | (0xDC00 + ((character - 0x10000) & 0x3FF));
}

int Utf16Bytes(uint32_t character) {
	return character < 0x10000 ? 2 : 4;
}

struct WrittenCMaps {
	std::string encoding, to_unicode;
};

class ToUnicodeWriter {
public:
	void Add(uint32_t code, int bytes, uint32_t character) {
		if (code > 0xFFFF || character == 0) {
			return; // Poppler takes codes of two bytes at most
		}
		AppendHex(text, code, bytes);
		AppendHex(text, Utf16(character), Utf16Bytes(character));
		text += '\n';
	}
	std::string Take() {
		return "1 beginbfchar\n" + text + "endbfchar\n";
	}

private:
	std::string text;
};

std::string ReadIdentity(const Collection &collection) {
	ToUnicodeWriter writer;
	for (size_t glyph = 0; glyph < collection.character_of.size(); glyph++) {
		writer.Add(static_cast<uint32_t>(glyph), 2, collection.character_of[glyph]);
	}
	return writer.Take();
}

WrittenCMaps Write(const Collection &collection, const std::vector<const PackedCMap *> &cmaps, bool vertical) {
	const bool by_character = cmaps.back()->name.compare(0, 3, "Uni") == 0;
	WrittenCMaps written;
	written.encoding = vertical ? "/WMode 1 def\n1 begincidrange\n" : "1 begincidrange\n";
	std::map<std::pair<int, uint32_t>, uint32_t> characters;
	for (const auto *cmap : cmaps) {
		for (const auto &range : cmap->ranges) {
			const int bytes = by_character ? Utf16Bytes(range.low) : range.bytes;
			AppendHex(written.encoding, by_character ? Utf16(range.low) : range.low, bytes);
			AppendHex(written.encoding, by_character ? Utf16(range.high) : range.high, bytes);
			// A code that a map takes out of the one it builds on has no glyph from here on.
			for (uint32_t code = range.low; code <= range.high; code++) {
				const uint32_t glyph = range.value + code - range.low;
				characters[{bytes, code}] = by_character                             ? code
				                            : glyph < collection.character_of.size() ? collection.character_of[glyph]
				                                                                     : 0;
			}
			written.encoding += std::to_string(range.value) + "\n";
		}
	}
	written.encoding += "endcidrange\n";
	ToUnicodeWriter writer;
	for (const auto &entry : characters) {
		writer.Add(entry.first.second, entry.first.first, entry.second);
	}
	written.to_unicode = writer.Take();
	return written;
}

std::vector<Collection> OpenCollections() {
	std::vector<Collection> collections;
	Unpacker unpacker(PDF_PACKED_CMAPS, PDF_PACKED_CMAPS_SIZE);
	while (!unpacker.Done()) {
		Collection collection;
		collection.name = unpacker.Text(unpacker.Number());
		collection.size = unpacker.Word();
		collection.packed = unpacker.Text(unpacker.Word());
		collections.push_back(std::move(collection));
	}
	return collections;
}

bool EndsWith(const std::string &text, const std::string &end) {
	return text.size() >= end.size() && text.compare(text.size() - end.size(), end.size(), end) == 0;
}

} // namespace

FontCMaps FindFontCMaps(const std::string &collection_name, const std::string &encoding) {
	static std::mutex lock;
	static std::vector<Collection> collections = OpenCollections();
	static std::map<std::string, std::unique_ptr<WrittenCMaps>> written; // by collection and encoding

	std::lock_guard<std::mutex> guard(lock);
	FontCMaps result;
	auto known = [&](const std::string &key) {
		auto found = written.find(key);
		if (found == written.end()) {
			return false;
		}
		result.encoding = found->second->encoding.empty() ? nullptr : &found->second->encoding;
		result.to_unicode = found->second->to_unicode.empty() ? nullptr : &found->second->to_unicode;
		return true;
	};

	if (encoding == "Identity-H" || encoding == "Identity-V") {
		const std::string key = collection_name + "/Identity";
		if (known(key)) {
			return result;
		}
		for (auto &collection : collections) {
			if (collection.name == collection_name) {
				collection.Unpack();
				written[key].reset(new WrittenCMaps {std::string(), ReadIdentity(collection)});
				known(key);
			}
		}
		return result;
	}

	if (known(encoding)) {
		return result;
	}
	// UCS2 and UTF16 write the same characters.
	std::string unicode_name = encoding;
	for (const char *form : {"UCS2", "UTF16"}) {
		const size_t at = unicode_name.find(form);
		if (unicode_name.compare(0, 3, "Uni") == 0 && at != std::string::npos) {
			unicode_name.replace(at, std::string(form).size(), "UTF32");
		}
	}
	// The name tells the collection; some files state another one next to it.
	for (auto &collection : collections) {
		collection.Unpack();
		auto cmaps = collection.Find(encoding);
		if (cmaps.empty()) {
			cmaps = collection.Find(unicode_name);
		}
		if (!cmaps.empty()) {
			written[encoding].reset(new WrittenCMaps(Write(collection, cmaps, EndsWith(encoding, "V"))));
			known(encoding);
			break;
		}
	}
	return result;
}

} // namespace pdf_page
} // namespace duckdb
