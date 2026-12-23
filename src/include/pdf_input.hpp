// Getting a PDF into memory: access checks, file lists, bytes and opened documents.
#pragma once

#include "pdf_common.hpp"

namespace duckdb {
namespace pdf {

//===--------------------------------------------------------------------===//
// Apply the same allowed-path policy used by DuckDB's filesystem before
// entering native libraries that open local paths themselves.
void PdfCheckAccess(ClientContext &context, const string &path, FileType type = FileType::FILE_TYPE_REGULAR);

void PdfCheckProcessAccess(ClientContext &context);

void PdfCheckPairArgs(ClientContext &context, DataChunk &args);

// Poppler word boxes and rendered pixels follow the rotated display page.
std::pair<double, double> PageDisplayDimensions(poppler::page &page);

vector<string> ResolveFiles(ClientContext &context, const string &pattern);

// Raw filesystem access; native multi-file readers invoke this on the engine's
// open-ahead pool before the CPU extraction stage begins.
void ReadPdfHandleBytes(ClientContext &context, FileHandle &handle, const string &path, int64_t size, string &out);

struct PdfNativeInput {
	ClientContext *context = nullptr;
	string path;
	string bytes;
	std::exception_ptr error;
	bool file_exists = true;
};

extern thread_local const PdfNativeInput *native_pdf_input;

struct ScopedPdfNativeInput {
	explicit ScopedPdfNativeInput(const PdfNativeInput &input) : previous(native_pdf_input) {
		native_pdf_input = &input;
	}
	~ScopedPdfNativeInput() {
		native_pdf_input = previous;
	}
	const PdfNativeInput *previous;
};

void ReadAllBytes(ClientContext &context, const string &path, string &out);

// Input side of every qpdf-backed reader: one filesystem (DuckDB's, so URLs and
// object stores work) and one missing-file message, named for the SQL function
// the user called.
void ReadPdfInput(ClientContext &context, const char *fn, const string &path, string &bytes);

unique_ptr<poppler::document> LoadDoc(const string &bytes, const string &password, const string &path);

// Holds a poppler document and its VFS-backed byte buffer. load_from_raw_data
// requires the buffer to remain valid for the document lifetime; C++ destroys
// members in reverse declaration order, so `bytes` is declared first (lives
// longer) and `doc` second (torn down first). No temp-file materialization —
// paths resolve through DuckDB FileSystem (local, s3://, etc.).
struct PdfDocHandle {
	string bytes;
	unique_ptr<poppler::document> doc;
};

// Open a document for a scalar render function, matching pdf_to_text's error
// style (InvalidInputException for missing/corrupt, encrypted-without-password).
// Bytes come from DuckDB VFS; Poppler loads from the in-memory buffer only.
PdfDocHandle LoadRenderDoc(const string &fn, const string &path, ClientContext &ctx);

} // namespace pdf
} // namespace duckdb
