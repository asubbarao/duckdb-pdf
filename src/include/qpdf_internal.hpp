// What the qpdf sources share. Only for files compiled as C++17 without duckdb headers; see qpdf_ops.hpp.
#pragma once

#include <string>
#include <vector>

class QPDF;
class QPDFObjectHandle;
class QPDFPageObjectHelper;
class QPDFWriter;

namespace pdf_qpdf {

// Opens a document from memory, which must outlive `doc`, or from a file. They throw DocumentError.
void OpenQpdfBytes(QPDF &doc, const std::string &pdf_bytes, const std::string &password);
void OpenQpdfFile(QPDF &doc, const std::string &path, const std::string &password);
// The same, but the file is open only while something is read from it.
void OpenQpdfFileOnDemand(QPDF &doc, const std::string &path, const std::string &password);

// The pages of the document at `path`, of which there is at least one: else DocumentError.
std::vector<QPDFPageObjectHelper> PagesOf(QPDF &doc, const std::string &path);

// The items of an array, or none when it is something else.
std::vector<QPDFObjectHandle> ArrayItems(QPDFObjectHandle array);
// The same for an entry that may hold a single item without an array around it.
std::vector<QPDFObjectHandle> Items(QPDFObjectHandle value);

// A new stream with `data` compressed.
QPDFObjectHandle NewDeflatedStream(QPDF &doc, const std::string &data);

// The page numbers that a range such as '1-3,7' or 'z-1' selects, in its order. Throws when it is not a range, leads
// past the last page or selects nothing.
std::vector<int> PageRange(const std::string &range, int page_count);

// `original` with the given objects of `doc`, the same document changed in memory, appended as an incremental update.
// Those with a number that is new to the file are added, and others replaced. The bytes before stay as they are.
std::string AppendUpdate(const std::string &original, QPDF &doc, const std::vector<QPDFObjectHandle> &objects);

// Writes the output of `writer`, and stops when the query is cancelled.
void WriteOutput(QPDFWriter &writer);

// Writes the document, with streams, object streams and encryption as in the source.
void WriteDocument(QPDF &doc, const std::string &output);

// Escapes a byte string for use inside a PDF literal string `( ... )`.
std::string EscapePdfLiteral(const std::string &s);

// A number for a content stream, where exponents are illegal.
std::string Num(double v);

} // namespace pdf_qpdf
