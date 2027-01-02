// Poppler's private API changes with most of its releases. What page_reader.cpp and page_drawing.cpp need of it in a
// form that compiles with Poppler 26.01, which releases are built with, and 26.12, which Homebrew installs. C++20 TU.
#pragma once

#include "Object.h" // brings Array.h and Dict.h, and has to come before them
#include "Stream.h"
#include "goo/GooString.h"

#include <array>
#include <memory>
#include <optional>
#include <string>
#include <type_traits>
#include <utility>

namespace duckdb {
namespace pdf_page {

// An object that owns an array, a dictionary or a stream. It took a raw pointer, and takes a unique_ptr now.
template <class CONTENT, class OBJECT = Object>
OBJECT Holding(std::unique_ptr<CONTENT> content) {
	if constexpr (std::is_constructible_v<OBJECT, std::unique_ptr<CONTENT>>) {
		return OBJECT(std::move(content));
	} else {
		return OBJECT(content.release());
	}
}

template <class OBJECT = Object>
OBJECT NameObject(const char *name) {
	if constexpr (requires { OBJECT::name(name); }) {
		return OBJECT::name(name);
	} else {
		return OBJECT(objName, name);
	}
}

// Text was a GooString behind a pointer, and is a std::string now.
inline std::string TextOf(const GooString *text) {
	return text ? text->toStr() : std::string();
}
inline std::string TextOf(const std::string &text) {
	return text;
}

// The bytes of a document, which must outlive it, in what the constructor of `DOCUMENT` takes.
template <class DOCUMENT>
auto DocumentStream(const std::string &bytes) {
	auto stream = std::make_unique<MemStream>(bytes.data(), 0, static_cast<Goffset>(bytes.size()), Object::null());
	if constexpr (std::is_constructible_v<DOCUMENT, std::unique_ptr<BaseStream>>) {
		return std::unique_ptr<BaseStream>(std::move(stream));
	} else {
		return static_cast<BaseStream *>(stream.release());
	}
}

inline std::optional<GooString> OptionalPassword(const std::string &password) {
	return password.empty() ? std::optional<GooString>() : std::optional<GooString>(GooString(password));
}

} // namespace pdf_page
} // namespace duckdb
