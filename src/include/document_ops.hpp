// pdf_merge, pdf_pages, pdf_stamp and pdf_rewrite, on qpdf.
#pragma once

#include "pdf_common.hpp"

namespace duckdb {
namespace pdf {

// Every function opens encrypted inputs with `password`, which may be empty, and its
// output stays encrypted unless it says otherwise.

// pdf_merge -> VARCHAR (the output path). Concatenates the inputs' pages in list order.
string PdfMergeImpl(const vector<string> &inputs, const string &output, const string &password);

// pdf_pages with rotate -> VARCHAR (the output path). `ranges` selects pages as in
// PdfPagesImpl; without it all of them are kept. degrees must be a multiple of 90, and is added to
// each page's existing rotation. pages_spec, 'all' or a range, counts the pages of the output.
string PdfRotateImpl(const string &input, const string &output, const string *ranges, int32_t degrees,
                     const string &pages_spec, const string &password);

string PdfCompressImpl(const string &input, const string &output, const string &password);

// pdf_rewrite(mode: 'encrypt') -> VARCHAR.
// AES-256 (R6) — the only password scheme the PDF 2.0 spec still endorses;
// qpdf's built-in native crypto provider implements it, so no external
// crypto library is needed. All permissions are allowed; an empty owner
// password falls back to the user password.
string PdfEncryptImpl(const string &input, const string &output, const string &user_password,
                      const string &owner_password);

// pdf_rewrite(mode: 'decrypt') -> VARCHAR. Opens with the password
// (user or owner) and writes an unencrypted copy.
string PdfDecryptImpl(const string &input, const string &output, const string &password);

// pdf_pages(input, output, ranges) -> VARCHAR. Extracts the page subset
// selected by a qpdf-style numeric range ('1-3,7' / 'z' = last / 'r2' =
// second-to-last) into a new document, in range order (repeats allowed).
string PdfPagesImpl(const string &input, const string &output, const string &ranges, const string &password);

// pdf_stamp(mode: 'watermark') -> VARCHAR (the output path).
// Stamps `text` as a large diagonal gray watermark, on top of every page's
// content, as real (selectable) Helvetica text. `opacity` is the fill alpha,
// default 0.30, and must be in (0, 1].
string PdfWatermarkImpl(const string &input, const string &output, const string &text, double opacity,
                        const string &password);

// pdf_stamp(mode: 'bates') -> VARCHAR (the output path).
// Bates numbering: stamps prefix + a zero-padded (min 6 digits) sequential
// number at the bottom-right of each page as real Helvetica text.
string PdfBatesImpl(const string &input, const string &output, const string &prefix, int64_t start_number,
                    const string &password);

} // namespace pdf
} // namespace duckdb
