// What the qpdf sources share. Only for files compiled as C++17 without duckdb headers; see qpdf_ops.hpp.
#pragma once

#include <string>
#include <vector>

class QPDF;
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

// Writes the output of `writer`, and stops when the query is cancelled.
void WriteOutput(QPDFWriter &writer);

// Writes the document, with streams, object streams and encryption as in the source.
void WriteDocument(QPDF &doc, const std::string &output);

// Escapes a byte string for use inside a PDF literal string `( ... )`.
std::string EscapePdfLiteral(const std::string &s);

// A number for a content stream, where exponents are illegal.
std::string Num(double v);

} // namespace pdf_qpdf
