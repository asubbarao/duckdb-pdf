// Bounds for files that are made to exhaust memory or the stack, or that are damaged in such a way.
// Only for files compiled as C++17 without duckdb headers; see qpdf_ops.hpp.
#pragma once

#include "pdf_memory.hpp"

#include <qpdf/QPDFObjGen.hh>
#include <qpdf/QPDFObjectHandle.hh>
#include <qpdf/QPDFPageObjectHelper.hh>

#include <stdexcept>
#include <string>

namespace pdf_qpdf {

// The most that qpdf unpacks of one stream. Pictures can be larger than what is read as a whole.
// Writers copy a stream beyond this as it is.
constexpr unsigned long long MAX_UNPACKED = 1ULL << 30;

// The unpacked bytes of a stream that is needed as a whole: page content, a font, a profile. A few
// kilobytes can unpack to gigabytes, so there is a limit, far above what such streams have.
// Throws a DocumentError beyond it, and a std::runtime_error when the stream cannot be decoded.
// A stream whose filters fail or are unknown.
struct DamagedStream : public std::runtime_error {
	using std::runtime_error::runtime_error;
};

class StreamData {
public:
	explicit StreamData(QPDFObjectHandle stream);
	const std::string &Bytes() const {
		return bytes;
	}

private:
	std::string bytes;
	pdf_memory::Reservation memory;
};

// Holds the memory that qpdf takes to split the content of a page or form into tokens, for which it
// copies the content. Throws as StreamData does, except that damaged content is no error.
class ContentMemory {
public:
	explicit ContentMemory(QPDFPageObjectHelper &page_or_form);

private:
	pdf_memory::Reservation memory;
};

// qpdf walks the page tree, and what an object refers to when it copies it, by recursion. These
// throw a DocumentError, which names `path`, where that would exhaust the stack.
void CheckPageTree(QPDF &doc, const std::string &path);
// `seen` are the objects that were copied into the same document before.
void CheckNesting(QPDFObjectHandle copied, QPDFObjGen::set &seen, const std::string &path);

} // namespace pdf_qpdf
