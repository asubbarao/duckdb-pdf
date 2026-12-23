// pdf_merge, pdf_pages, pdf_stamp and pdf_rewrite, on qpdf.
#pragma once

#include "pdf_common.hpp"

namespace duckdb {
namespace pdf {

// pdf_rotate(input, output, degrees[, pages]) -> VARCHAR (the output path).
// degrees must be a multiple of 90 (added to each page's existing rotation);
// pages is 'all' (default) or a qpdf-style numeric range like '1-3,7' /
// 'z' (last page) / 'r2' (second-to-last).
string PdfRotateImpl(const string &input, const string &output, int32_t degrees, const string &pages_spec);

string PdfCompressImpl(const string &input, const string &output);

// pdf_encrypt(input, output, user_password[, owner_password]) -> VARCHAR.
// AES-256 (R6) — the only password scheme the PDF 2.0 spec still endorses;
// qpdf's built-in native crypto provider implements it, so no external
// crypto library is needed. All permissions are allowed; an empty owner
// password falls back to the user password.
string PdfEncryptImpl(const string &input, const string &output, const string &user_password,
                      const string &owner_password);

// pdf_decrypt(input, output, password) -> VARCHAR. Opens with the password
// (user or owner) and writes an unencrypted copy. A wrong password surfaces
// qpdf's "invalid password" as an InvalidInput error.
string PdfDecryptImpl(const string &input, const string &output, const string &password);

// pdf_pages(input, output, ranges) -> VARCHAR. Extracts the page subset
// selected by a qpdf-style numeric range ('1-3,7' / 'z' = last / 'r2' =
// second-to-last) into a new document, in range order (repeats allowed).
string PdfPagesImpl(const string &input, const string &output, const string &ranges);

// pdf_watermark(input, output, text[, opacity]) -> VARCHAR (the output path).
// Stamps `text` as a large diagonal gray watermark, on top of every page's
// content, as real (selectable) Helvetica text. `opacity` is the fill alpha,
// default 0.30, and must be in (0, 1].
string PdfWatermarkImpl(const string &input, const string &output, const string &text, double opacity);

// pdf_bates(input, output, prefix, start_number) -> VARCHAR (the output path).
// Bates numbering: stamps prefix + a zero-padded (min 6 digits) sequential
// number at the bottom-right of each page as real Helvetica text.
string PdfBatesImpl(const string &input, const string &output, const string &prefix, int64_t start_number);

} // namespace pdf
} // namespace duckdb
