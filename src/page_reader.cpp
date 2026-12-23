// The words of a page, read through Poppler's private API in one pass (C++20 TU).
//
// MUST NOT include duckdb.hpp, for the reason given in poppler_private_ops.cpp.

#include "page_reader.hpp"

#include "Object.h"
#include "PDFDoc.h"
#include "Page.h"
#include "Stream.h"
#include "TextOutputDev.h"
#include "XRef.h"
#include "goo/GooString.h"

#include <deque>
#include <optional>
#include <set>
#include <type_traits>
#include <utility>

namespace duckdb {
namespace pdf_page {

namespace {

// Fonts beyond this many decompressed bytes per document are left to Poppler, which
// decompresses them on every page they appear on.
constexpr size_t MAX_KEPT_STREAM_BYTES = 64 * 1024 * 1024;

std::optional<GooString> OptionalPassword(const std::string &password) {
	return password.empty() ? std::optional<GooString>() : std::optional<GooString>(GooString(password));
}

// Object takes a raw Stream pointer up to Poppler 25 and a unique_ptr after it.
template <class OBJECT = Object>
OBJECT StreamObject(std::unique_ptr<MemStream> stream) {
	if constexpr (std::is_constructible_v<OBJECT, std::unique_ptr<Stream>>) {
		return OBJECT(std::unique_ptr<Stream>(std::move(stream)));
	} else {
		return OBJECT(static_cast<Stream *>(stream.release()));
	}
}

// getText returns an owned GooString pointer up to Poppler 25 and a unique_ptr to a
// std::string after it.
std::string TakeText(std::unique_ptr<std::string> text) {
	return text ? *text : std::string();
}
std::string TakeText(GooString *text) {
	std::unique_ptr<GooString> owned(text);
	return owned ? owned->toStr() : std::string();
}

// The list changed from get(i) to a vector in Poppler 25.
template <class LIST, class FUNCTION>
void ForEachWord(LIST &list, FUNCTION function) {
	if constexpr (requires { list.getWords(); }) {
		for (const TextWord *word : list.getWords()) {
			function(*word);
		}
	} else {
		for (int i = 0; i < list.getLength(); i++) {
			function(*list.get(i));
		}
	}
}

} // namespace

struct PageReader::State {
	std::deque<std::vector<unsigned char>> kept; // backs the streams put into the document
	size_t kept_bytes = 0;
	std::set<int> visited; // object numbers of the fonts, forms and streams already seen
	PDFDoc doc;

	State(const std::string &bytes, const std::string &password)
	    : doc(new MemStream(bytes.data(), 0, static_cast<Goffset>(bytes.size()), Object::null()),
	          OptionalPassword(password), OptionalPassword(password)) {
	}

	// Replace the stream object `holder[key]` refers to by its decompressed bytes, in
	// memory only, so that Poppler reads it without decompressing it again.
	void KeepDecompressed(const Object &holder, const char *key) {
		const Object &reference = holder.dictLookupNF(key);
		if (!reference.isRef() || !visited.insert(reference.getRefNum()).second) {
			return;
		}
		Object compressed = reference.fetch(doc.getXRef());
		if (!compressed.isStream() || kept_bytes >= MAX_KEPT_STREAM_BYTES) {
			return;
		}
		kept.push_back(compressed.getStream()->toUnsignedChars());
		const auto &bytes = kept.back();
		kept_bytes += bytes.size();
		Object plain = StreamObject(std::make_unique<MemStream>(reinterpret_cast<const char *>(bytes.data()), 0,
		                                                        static_cast<Goffset>(bytes.size()),
		                                                        compressed.getStream()->getDictObject()->copy()));
		doc.getXRef()->setModifiedObject(&plain, reference.getRef());
	}

	void KeepFont(const Object &font) {
		KeepDecompressed(font, "ToUnicode");
		// Poppler reads the font file itself only for the encoding of a Type 1 font.
		Object descriptor = font.dictLookup("FontDescriptor");
		if (font.dictLookup("Subtype").isName("Type1") && descriptor.isDict()) {
			KeepDecompressed(descriptor, "FontFile");
			KeepDecompressed(descriptor, "FontFile3");
		}
	}

	void KeepFonts(Dict *resources, int depth = 0) {
		if (!resources || depth > 8) {
			return;
		}
		Object fonts = resources->lookup("Font");
		for (int i = 0; fonts.isDict() && i < fonts.dictGetLength(); i++) {
			const Object &reference = fonts.dictGetValNF(i);
			if (reference.isRef() && !visited.insert(reference.getRefNum()).second) {
				continue;
			}
			Object font = fonts.dictGetVal(i);
			if (font.isDict()) {
				KeepFont(font);
			}
		}
		Object forms = resources->lookup("XObject");
		for (int i = 0; forms.isDict() && i < forms.dictGetLength(); i++) {
			const Object &reference = forms.dictGetValNF(i);
			if (!reference.isRef() || !visited.insert(reference.getRefNum()).second) {
				continue;
			}
			Object form = forms.dictGetVal(i);
			if (form.isStream() && form.streamGetDict()->lookup("Subtype").isName("Form")) {
				Object nested = form.streamGetDict()->lookup("Resources");
				KeepFonts(nested.isDict() ? nested.getDict() : nullptr, depth + 1);
			}
		}
	}
};

PageReader::PageReader(const std::string &bytes, const std::string &password) : bytes(bytes), password(password) {
}

PageReader::~PageReader() = default;

PageReader::State &PageReader::Open() {
	if (!state) {
		state = std::make_unique<State>(bytes, password);
	}
	return *state;
}

bool PageReader::HasPageLabels() {
	auto &doc = Open().doc;
	if (!doc.isOk()) {
		return false;
	}
	Object catalog = doc.getXRef()->getCatalog();
	return catalog.isDict() && catalog.dictLookup("PageLabels").isDict();
}

std::vector<Word> PageReader::Words(int page_index) {
	std::vector<Word> words;
	auto &doc = Open().doc;
	Page *page = doc.isOk() ? doc.getPage(page_index + 1) : nullptr;
	if (!page) {
		return words;
	}
	state->KeepFonts(page->getResourceDict());
	// The same settings as poppler-cpp's page::text_list(): reading order, 72 dpi, no
	// extra rotation.
	TextOutputDev output(nullptr, /*physLayout=*/false, /*fixedPitch=*/0, /*rawOrder=*/false, /*append=*/false);
	doc.displayPageSlice(&output, page_index + 1, 72, 72, /*rotate=*/0, /*useMediaBox=*/false, /*crop=*/false,
	                     /*printing=*/false, -1, -1, -1, -1);
	auto list = output.makeWordList();
	if (!list) {
		return words;
	}
	ForEachWord(*list, [&](const TextWord &source) {
		Word word;
		word.text = TakeText(source.getText());
		source.getBBox(&word.x0, &word.y0, &word.x1, &word.y1);
		word.font_size = source.getFontSize();
		word.rotation = source.getRotation();
		word.has_space_after = source.hasSpaceAfter();
		if (source.getLength() > 0) {
			if (const GooString *name = source.getFontName(0)) {
				word.font_name = name->toStr();
			}
		}
		words.push_back(std::move(word));
	});
	return words;
}

} // namespace pdf_page
} // namespace duckdb
