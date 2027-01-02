// Getting a PDF into memory: access checks, file lists, bytes and opened documents.
#pragma once

#include "memory_reservation.hpp"
#include "page_reader.hpp"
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

// Whether the call has ignore_errors := true: files that cannot be opened are skipped.
bool IgnoresErrors(const TableFunctionBindInput &input);

// The files named by the first argument of a reader: a path or glob, or a list of them.
// Throws when one names no file.
vector<string> ResolveFiles(ClientContext &context, const TableFunctionBindInput &input);

// Throws when an argument is NULL. Every table function calls this before it reads its arguments.
void CheckNoNullArguments(const TableFunctionBindInput &input);

// Raw filesystem access; native multi-file readers invoke this on the engine's
// open-ahead pool before the CPU extraction stage begins.
void ReadPdfHandleBytes(ClientContext &context, FileHandle &handle, const string &path, int64_t size, string &out);

struct PdfNativeInput {
	ClientContext *context = nullptr;
	string path;
	string bytes;
	std::exception_ptr error;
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

// A file in memory, counted against memory_limit.
struct FileBytes {
	string bytes;
	MemoryReservation memory;
};

// The bytes of a file, without a copy where the native reader already holds them; it keeps
// them until its scan ends. Otherwise they are read into `storage`.
const string &BorrowAllBytes(ClientContext &context, const string &path, FileBytes &storage);
// The same, not counted against memory_limit.
const string &BorrowAllBytes(ClientContext &context, const string &path, string &storage);

// Turns an exception from the qpdf sources (see qpdf_ops.hpp) into the duckdb exception
// that LoadDoc throws for the same problem. Exceptions of duckdb pass through.
// `path` is for functions that read a single document, `function` the name the user called.
[[noreturn]] void ThrowPdfError(const string &function, const string &path, const std::exception &error);

// One page of an open document. Rendering and page properties go through poppler-cpp,
// which this points to; its words come from the document's page reader.
class PdfPage {
public:
	PdfPage() = default;
	PdfPage(unique_ptr<poppler::page> page, shared_ptr<pdf_page::PageReader> reader, int index)
	    : page(std::move(page)), reader(std::move(reader)), index(index) {
	}
	poppler::page *operator->() const {
		return page.get();
	}
	poppler::page &operator*() const {
		return *page;
	}
	poppler::page *get() const {
		return page.get();
	}
	explicit operator bool() const {
		return page != nullptr;
	}
	std::vector<pdf_page::Word> Words() const {
		return reader->Words(index);
	}
	const std::vector<pdf_page::Rule> &Rules() const {
		return reader->Rules(index);
	}
	const std::vector<pdf_page::Dot> &Dots() const {
		return reader->Dots(index);
	}
	size_t LetterShapes() const {
		return reader->LetterShapes(index);
	}
	bool ShowsMoreThanText() const {
		return reader->ShowsMoreThanText(index);
	}
	double ScanDotsPerInch() const {
		return reader->ScanDotsPerInch(index);
	}

private:
	unique_ptr<poppler::page> page;
	shared_ptr<pdf_page::PageReader> reader;
	int index = 0;
};

// An open document. It borrows the bytes it was opened from, and one thread at a time
// may use it.
class PdfDocument {
public:
	PdfDocument() = default;
	PdfDocument(unique_ptr<poppler::document> document, const string &bytes, const string &password)
	    : document(std::move(document)), reader(make_shared_ptr<pdf_page::PageReader>(bytes, password)) {
	}
	poppler::document *operator->() const {
		return document.get();
	}
	poppler::document &operator*() const {
		return *document;
	}
	explicit operator bool() const {
		return document != nullptr;
	}
	// Every loop over pages comes through here, so all of them stop when the query is cancelled.
	PdfPage Page(int index) const {
		pdf_interrupt::Check();
		return PdfPage(unique_ptr<poppler::page>(document->create_page(index)), reader, index);
	}
	bool HasPageLabels() const {
		return reader->HasPageLabels();
	}
	void Close() {
		reader.reset();
		document.reset();
		repaired.reset();
	}

	// Keeps the bytes it was opened from, where these are not those of the file.
	void KeepBytes(unique_ptr<string> bytes) {
		repaired = std::move(bytes);
	}
	bool IsRepaired() const {
		return repaired != nullptr;
	}

private:
	unique_ptr<string> repaired;
	unique_ptr<poppler::document> document;
	shared_ptr<pdf_page::PageReader> reader;
};

// A file that Poppler cannot open is repaired in memory with qpdf first.
// Throws when it is not a readable PDF. `function` is the name the user called, for errors.
PdfDocument LoadDoc(const string &function, const string &bytes, const string &password, const string &path);

} // namespace pdf
} // namespace duckdb
