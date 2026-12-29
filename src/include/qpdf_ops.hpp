//===--------------------------------------------------------------------===//
// qpdf_ops.hpp — plain-C++ interface to the qpdf-backed document operations.
//
// TRANSLATION-UNIT ISOLATION: qpdf headers require C++17, but DuckDB drives
// the extension build at whatever standard it uses itself (-std=c++11 on the
// Linux registry CI). Compiling ANY duckdb header at C++17 against a C++11
// libduckdb_static is an ODR violation: duckdb's `static constexpr` members
// (e.g. FileFlags::FILE_FLAGS_READ) get out-of-line definitions in the C++11
// archive AND implicitly-inline definitions in a C++17 TU — `ld` then fails
// with "multiple definition of duckdb::FileFlags::FILE_FLAGS_READ".
//
// The fix: the sources that use qpdf (qpdf_*.cpp and others, listed in
// CMakeLists.txt) are C++17 TUs and include qpdf + the standard library ONLY —
// no duckdb headers, no poppler.
// This header is the boundary: plain std types in, plain std types out, no
// qpdf types, no duckdb types. The callers compile at DuckDB's own
// standard and never see a qpdf header.
//
// Error contract: every function reports failure by throwing an exception
// derived from std::exception: DocumentError when the document itself cannot be
// used, else qpdf's own QPDFExc or a std::runtime_error. ThrowPdfError in
// pdf_input.hpp turns all of them into duckdb exceptions.
//
// Passwords may be empty. A document that was encrypted stays so, with the same
// passwords, except after Decrypt, Repair and WriteRedactedPages.
//===--------------------------------------------------------------------===//
#pragma once

#include "signature_details.hpp"

#include <cstdint>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace pdf_qpdf {

// A document that cannot be used, whatever was asked of it.
struct DocumentError : public std::runtime_error {
	enum class Reason { UNREADABLE, WRONG_PASSWORD, NO_PAGES, TOO_LARGE, IMAGE_TOO_LARGE, TOO_DEEP };
	DocumentError(Reason reason, std::string path)
	    : std::runtime_error(Describe(reason)), reason(reason), path(std::move(path)) {
	}
	static const char *Describe(Reason reason) {
		switch (reason) {
		case Reason::TOO_LARGE:
			return "it has a stream that unpacks to more than 512 MB";
		case Reason::IMAGE_TOO_LARGE:
			return "it has a picture that unpacks to more than 1 GB";
		case Reason::TOO_DEEP:
			return "its objects are nested more than 1000 levels deep";
		default:
			return "the document cannot be read";
		}
	}
	Reason reason;
	std::string path; // empty when the document was opened from memory
};

// Called once when the extension loads: else qpdf prints its warnings to stderr.
void DiscardQpdfMessages();
// The same, for how much qpdf unpacks of one stream; see qpdf_guard.hpp.
void LimitQpdf();

// Readers take the document's bytes, not a path: the caller owns file access and
// reads through DuckDB's filesystem, so every reader works on https:// and s3://
// as well as local paths. Writers take paths, because qpdf streams the source
// lazily into the output file it writes.

// Concatenates the inputs' pages in list order into `output`.
// The caller validates that inputs exist and the output directory exists.
// `password` opens those that are encrypted; the output is encrypted like the first of them.
void Merge(const std::vector<std::string> &inputs, const std::string &output, const std::string &password);

// Adds `degrees` (a multiple of 90, validated by the caller) to the existing
// rotation of the selected pages. When all_pages is false, pages_spec is a
// qpdf-style numeric range ('1-3,7' / 'z' = last / 'r2' = second-to-last);
// malformed / out-of-range specs throw with qpdf's own descriptive message.
void Rotate(const std::string &input, const std::string &output, int degrees, bool all_pages,
            const std::string &pages_spec, const std::string &password);

// Writes one single-page PDF per page as <output_dir>/<stem>_p<N>.pdf
// (N zero-padded to the page-count width); appends (page, file) per emitted
// file. The caller validates input/output_dir and computes the stem.
void Split(const std::string &input, const std::string &output_dir, const std::string &stem,
           const std::string &password, std::vector<std::pair<int, std::string>> &emitted);

// Structural optimization only: object streams, stream recompression, and
// linearization ("fast web view"). Image data is carried over as-is.
void Compress(const std::string &input, const std::string &output, const std::string &password);

// A text-only PDF of one page, or an empty path for none.
struct TextLayer {
	std::string path;
	// Clockwise degrees the page was turned before its text was read.
	int rotation = 0;
};

// Appends each text layer to the corresponding source page, turned back to the way the
// page was scanned, copying its font resources into the source document.
void AddTextLayers(const std::string &input, const std::string &output, const std::vector<TextLayer> &layers,
                   const std::string &password);

// AES-256 (R6) with all permissions allowed; the caller has already resolved
// an empty owner password to the user password.
void Encrypt(const std::string &input, const std::string &output, const std::string &user_password,
             const std::string &owner_password);

// Opens with the password (user or owner) and writes an unencrypted copy.
void Decrypt(const std::string &input, const std::string &output, const std::string &password);

// Extracts the page subset selected by a qpdf-style numeric range into a new
// document, in range order (repeats allowed — repeated pages are shallow-copied
// because copyForeignObject caches per source object).
void Pages(const std::string &input, const std::string &output, const std::string &ranges, const std::string &password);

// Extracts each page range in `ranges` (1-based, inclusive [first, last])
// into its own output PDF at <output_dir>/<stem>_doc<K>.pdf (K 1-based,
// zero-padded to ranges.size()'s digit width); appends each written path to
// `emitted`, in range order. Used by pdf_split(mode := 'blank'): the caller (poppler
// side, split_pdf.cpp) detects blank-page separators and computes the
// content-page ranges; this function only does the qpdf extraction, exactly
// like Split above but for arbitrary multi-page ranges instead of one page
// each. The caller validates input/output_dir and computes stem/ranges; an
// out-of-bounds or empty range throws (via the error contract).
void SplitRanges(const std::string &input, const std::string &output_dir, const std::string &stem,
                 const std::vector<std::pair<int, int>> &ranges, const std::string &password,
                 std::vector<std::string> &emitted);

// One entry per AcroForm field. `type` is qpdf's raw field type name
// ('/Tx', '/Btn', ...) — the caller maps it to display text.
struct FormField {
	bool has_page = false; // false = field has no widget annotation on any page
	int page = 0;          // 1-based when has_page
	std::string name;      // fully qualified field name
	std::string type;      // raw qpdf field type name
	bool has_value = false;
	std::string value;
	bool is_required = false;
};
std::vector<FormField> ReadFormFields(const std::string &pdf_bytes, const std::string &password);

// A value for a form field, as text: a state name, true or false for check boxes and radio groups. Empty clears it.
struct FormValue {
	std::string name; // fully qualified
	std::string text; // UTF-8
};

// Writes a copy of `input` with the fields set and drawn. `flatten` turns every field into page content.
// Throws for unknown names and invalid values, listing the valid ones, and for signed documents.
void FillForm(const std::string &input, const std::string &output, const std::vector<FormValue> &values, bool flatten,
              const std::string &password);

// One entry per page annotation. `subtype` is qpdf's raw name ('/Link', ...);
// uri is populated for Link annotations with an /A /URI action.
struct Annotation {
	int page = 0; // 1-based
	std::string subtype;
	bool has_contents = false;
	std::string contents;
	bool has_uri = false;
	std::string uri;
	double rect_x0 = 0, rect_y0 = 0, rect_x1 = 0, rect_y1 = 0;
};
std::vector<Annotation> ReadAnnotations(const std::string &pdf_bytes, const std::string &password);

// One 1-based physical page per outline item in qpdf's depth-first order;
// zero means that the item's destination could not be resolved.
std::vector<int> ReadOutlinePages(const std::string &pdf_bytes, const std::string &password);

struct StructureElement {
	int ord = 0;
	int depth = 0;
	int parent_ord = 0; // zero means SQL NULL
	int page = 0;       // 1-based; zero means SQL NULL
	std::string tag;
	std::string role;
	bool has_alt = false;
	std::string alt;
	bool has_actual_text = false;
	std::string actual_text;
	bool has_lang = false;
	std::string lang;
	std::vector<int> mcids;
};

// One structure element in depth-first document order. Malformed or cyclic
// descendants are skipped after the readable prefix has been collected.
std::vector<StructureElement> ReadStructure(const std::string &pdf_bytes, const std::string &password);

// One entry per filled AcroForm /Sig field (empty/unsigned signature fields
// are skipped). Detection metadata plus OpenSSL CMS verification of the
// detached PKCS#7/CMS blob (/Contents) over the /ByteRange spans.
//
// Empty-string means SQL NULL for subfilter / signer_name / reason / location
// / signing_time_raw. `signing_time_raw` is the raw PDF /M date string
// (D:YYYYMMDD...) which the caller parses into a TIMESTAMP. `has_verified`
// distinguishes a real CMS true/false result from "no /Contents blob", in
// which case `verified` stays undefined and the caller emits NULL.
struct SignatureInfo {
	std::string field_name;         // fully qualified field name
	std::string subfilter;          // /SubFilter display text ('' = NULL)
	std::string signing_time_raw;   // raw /M date string ('' = NULL)
	std::string signer_name;        // /Name, else CMS signer CN ('' = NULL)
	std::string reason;             // /Reason ('' = NULL)
	std::string location;           // /Location ('' = NULL)
	bool covers_whole_file = false; // ByteRange starts at 0 and ends at EOF
	bool has_verified = false;      // false = no /Contents → verified is NULL
	bool verified = false;          // CMS_verify result when has_verified
	std::string certification;      // what a certifying signature allows ('' = NULL)
	int64_t signed_until = 0;       // where the last signed bytes end; 0 when the ByteRange is unusable
	SignatureDetails details;
};
// `password` may be empty (unencrypted / owner-open). A wrong password or
// unreadable document surfaces via the error contract (thrown std::exception).
// `trust` holds trusted certificates in PEM; see signature_details.hpp.
std::vector<SignatureInfo> ReadSignatures(const std::string &pdf_bytes, const std::string &password,
                                          const std::string &trust = std::string());

// One object that a revision added, changed or removed.
struct RevisionChange {
	int revision_index = 0;
	std::string change; // added, changed, removed
	std::string kind;
	int page = 0;          // 0 = NULL
	std::string name;      // of a form field, property, font or attachment ('' = NULL)
	std::string old_value; // of a form field, property, comment or link ('' = NULL)
	std::string new_value;
	int object_id = 0;
	bool after_signature = false; // the document was signed before this revision
};
// `revision_ends` are the offsets where each revision of the file ends, oldest first.
std::vector<RevisionChange> ReadChanges(const std::string &pdf_bytes, const std::vector<int64_t> &revision_ends,
                                        const std::string &password);

// Stamps `text` as a large diagonal (45°) gray watermark centered on every
// page, on TOP of existing content (a fresh Helvetica text run appended to each
// page's content stream, drawn through an ExtGState alpha). Because extractors
// cannot regroup glyphs laid along a 45° baseline, an invisible (render mode 3)
// horizontal copy of the same text is also stamped so the watermark round-trips
// through the extracted text layer. `opacity` is the fill/stroke alpha
// (0 < opacity <= 1, validated by the caller). Each page is stamped as it is
// shown: cropped, turned and in its own size.
void Watermark(const std::string &input, const std::string &output, const std::string &text, double opacity,
               const std::string &password);

// Bates numbering: stamps `prefix` followed by a zero-padded (min 6 digits)
// sequential number (start_number, start_number+1, ...) at the bottom-right of
// each page as real Helvetica text.
void Bates(const std::string &input, const std::string &output, const std::string &prefix, long long start_number,
           const std::string &password);

//===--------------------------------------------------------------------===//
// pdf_sign — create a PKCS#7/CMS detached digital signature (the inverse of
// ReadSignatures). qpdf builds an AcroForm /Sig field with a /ByteRange and a
// fixed-width /Contents hex placeholder and writes the document to an in-memory
// buffer; the ByteRange is then patched in place, the two spans
// are hashed and signed with OpenSSL CMS_sign (detached, DER, PEM cert+key), and
// the DER is hex-encoded into the /Contents hole before the final bytes are
// written to `output`. The result verifies through ReadSignatures with
// covers_whole_file = true and verified = true.
//
// `cert_path` / `key_path` are PEM files (X.509 certificate, PKCS#8/PKCS#1
// private key). `key_password` decrypts an encrypted key ('' = unencrypted).
// `reason` / `location` / `signer_name` populate the /Reason /Location /Name
// dictionary keys ('' = omit). `field_name` names the /Sig field ('' = the first Signature<N> that is not signed).
// Returns its name. `password` opens an encrypted input ('' = none).
//
// A document that is signed already keeps its bytes, so that its signatures stay valid: the new one is appended as an
// incremental update. Throws when a signature that exists forbids that, or when the document is encrypted as well.
//
// `certify` is '' or what may change after this first signature: no_changes, form_filling or comments. `timestamp`
// asks a time stamp authority to confirm when the signature was made; empty for none.
//
// Throws std::runtime_error on: unreadable cert/key, wrong key_password, a CMS
// signing failure, or a DER blob larger than the /Contents placeholder.
std::string SignDetached(const std::string &input, const std::string &output, const std::string &cert_path,
                         const std::string &key_path, const std::string &key_password, const std::string &reason,
                         const std::string &location, const std::string &signer_name, const std::string &field_name,
                         const std::string &password, const std::string &certify = std::string(),
                         const TimestampRequest &timestamp = nullptr);

struct RedactGeometry {
	double x0 = 0, y0 = 0, x1 = 0, y1 = 0;
	int rotation = 0;
};
std::vector<RedactGeometry> ReadRedactGeometry(const std::string &input, const std::string &password);

// A string a page draws, split into its glyphs, for taking some of them out.
struct RedactedGlyph {
	size_t bytes = 0;
	double advance = 0.0; // the number that moves as far in a TJ array
	bool is_removed = false;
};
struct RedactedString {
	std::string bytes;
	std::vector<RedactedGlyph> glyphs;
};

// A black box, in the page's own coordinates.
struct RedactBar {
	double x = 0, y = 0, w = 0, h = 0;
};

enum class RedactMethod { IMAGE, TEXT };

// One output page for pdf_redact. With RedactMethod::TEXT the page stays as it is, less
// the removed glyphs of `strings`, and `bars` are painted over it. With IMAGE, the page is REPLACED
// by an image-only page whose sole content is a single DeviceRGB image XObject
// (8 bits/component) drawn to fill a MediaBox of `media_w` x `media_h` points —
// there is no text object left on the page, so text under the redaction boxes
// becomes permanently unextractable. `rgb` holds width*height*3 bytes, row-major,
// TOP-DOWN (row 0 is the visual top of the page), already flipped/painted by the
// caller. When `redacted` is false the page stays as it is.
struct RebuiltPage {
	bool redacted = false;
	RedactMethod method = RedactMethod::IMAGE;
	std::vector<RedactedString> strings; // every string of the page, in drawing order (TEXT only)
	std::vector<RedactBar> bars;         // (TEXT only)
	int width = 0;                       // raster pixel width  (redacted pages only)
	int height = 0;                      // raster pixel height (redacted pages only)
	double media_w = 0;                  // target MediaBox width in points  (redacted pages only)
	double media_h = 0;                  // target MediaBox height in points (redacted pages only)
	std::string rgb;                     // width*height*3 packed RGB bytes  (redacted pages only)
};

// Compose `output` from `input` with the redacted pages (see RebuiltPage), and without what could repeat the removed
// text anywhere else in the document (see qpdf_redact_rest.hpp). `pages.size()` MUST equal the input's
// page count (the caller enforces this). `password` may be empty (unencrypted / owner-open). The caller validates paths
// and that input != output; a bad password or unreadable file surfaces via the error contract (thrown std::exception).
// When a page cannot be redacted with TEXT, nothing is written, and all such pages are
// returned with the reason.
struct PageFailure {
	size_t page = 0; // from 0
	std::string reason;
};
std::vector<PageFailure> WriteRedactedPages(const std::string &input, const std::string &output,
                                            const std::vector<RebuiltPage> &pages, const std::string &password);

//===--------------------------------------------------------------------===//
// Structure / encryption / repair / JSON — high-value qpdf inspection surface
// that poppler-cpp does not expose (xref table, encryption method bits, object
// counts, linearization check, JSON structure dump,
// repair). Plain-std types only; caller maps to DuckDB columns.
//===--------------------------------------------------------------------===//

// One-row document census from the qpdf object model (not poppler).
struct DocumentStats {
	bool is_linearized = false;
	// true when isLinearized() && checkLinearization() reported no issues.
	// For non-linearized files this stays false (there is nothing to check).
	bool linearized_ok = false;
	int page_count = 0;
	// Approximate indirect-object count (qpdf::getObjectCount).
	int64_t object_count = 0;
	// Xref table census from getXRefTable().
	int64_t xref_total = 0;
	int64_t xref_free = 0;         // type 0
	int64_t xref_uncompressed = 0; // type 1
	int64_t xref_compressed = 0;   // type 2 (object streams)
	// Encryption dictionary summary. When !is_encrypted the method strings are
	// "none" and R/P/V are 0.
	bool is_encrypted = false;
	int enc_R = 0;             // revision
	int enc_P = 0;             // permissions bitfield as stored
	int enc_V = 0;             // algorithm version
	std::string stream_method; // "none" | "unknown" | "rc4" | "aes" | "aesv3"
	std::string string_method;
	std::string file_method;
	bool owner_password_matched = false;
	bool user_password_matched = false;
	// Permission helpers (meaningful when encrypted; true when unencrypted).
	bool allow_accessibility = true;
	bool allow_extract = true;
	bool allow_print_low = true;
	bool allow_print_high = true;
	bool allow_modify_assembly = true;
	bool allow_modify_form = true;
	bool allow_modify_annotation = true;
	bool allow_modify_other = true;
	bool allow_modify_all = true;
	// Warning count drained from qpdf after open (dangling refs etc.).
	int64_t warning_count = 0;
};

// Opens the document with an optional password and returns the census above.
// Wrong password / unreadable document throws via the error contract.
DocumentStats InspectDocument(const std::string &pdf_bytes, const std::string &password);

// Dumps the document as qpdf JSON (version 2 by default). Stream *payloads* are
// omitted (qpdf_sj_none) so the result is a structural map suitable for SQL
// inspection, not a multi-megabyte re-encoding of every image. `password` may
// be empty. Throws on open/write failure.
std::string WriteJson(const std::string &pdf_bytes, const std::string &password, int json_version = 2);

// Best-effort structural repair: a new table of objects, and no references to
// objects that do not exist. Writes a new file at `output`. Does not attempt OCR
// or raster rebuilds. Password may be empty.
void Repair(const std::string &input, const std::string &output, const std::string &password);
// The bytes of a document that only qpdf can open, written anew for other readers. Still encrypted.
std::string RepairedBytes(const std::string &pdf_bytes, const std::string &password);

} // namespace pdf_qpdf
