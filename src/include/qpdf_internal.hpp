// What the qpdf sources share. Only for files compiled as C++17 without duckdb headers; see qpdf_ops.hpp.
#pragma once

#include <mutex>
#include <string>

class QPDF;

namespace pdf_qpdf {

// Every whole qpdf operation runs under this lock.
std::recursive_mutex &QpdfMutex();

// Opens a document from memory; `name` is only the label in qpdf's error messages.
void OpenQpdfBytes(QPDF &doc, const char *name, const std::string &pdf_bytes, const std::string &password);

// Escapes a byte string for use inside a PDF literal string `( ... )`.
std::string EscapePdfLiteral(const std::string &s);

// A number for a content stream, where exponents are illegal.
std::string Num(double v);

} // namespace pdf_qpdf
