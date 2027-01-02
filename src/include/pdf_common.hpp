// Shared by every module: the Poppler lock, UTF-8 and vector output helpers.
#pragma once

#include "duckdb.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/error_data.hpp"
#include "duckdb/common/file_system.hpp"
#include "duckdb/common/multi_file/multi_file_function.hpp"
#include "duckdb/common/multi_file/base_file_reader.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/types/blob.hpp"
#include "duckdb/common/types/date.hpp"
#include "duckdb/common/types/time.hpp"
#include "duckdb/common/types/timestamp.hpp"
#include "duckdb/common/types/uuid.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/function/copy_function.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/settings.hpp"
#include "duckdb/main/client_context_file_opener.hpp"
#include "duckdb/common/mutex.hpp"
#include "duckdb/execution/expression_executor_state.hpp"
#include "duckdb/parallel/task_scheduler.hpp"
#include "duckdb/parallel/callback_async_task.hpp"
#include "duckdb/storage/buffer_manager.hpp"

// poppler-cpp — text extraction + page rendering + metadata
#include <poppler-document.h>
#include <poppler-destination.h>
#include <poppler-embedded-file.h>
#include <poppler-font.h>
#include <poppler-page.h>
#include <poppler-page-renderer.h>
#include <poppler-image.h>
#include <poppler-toc.h>
#include <poppler-version.h>

// Bundled base-14 fonts + Poppler's messages (C++20 TUs — no private poppler
// headers in this C++11 DuckDB TU). See base14_fonts.hpp.
#include "base14_fonts.hpp"

// qpdf — document-level operations (pdf_merge / pdf_split / pdf_pages).
// Content-preserving structural transforms; no rasterization, no poppler.
// The qpdf implementation lives in C++17 translation units of its own
// (qpdf_*.cpp) because qpdf headers require C++17 while this TU must build
// at whatever standard DuckDB drives (C++11 on the Linux registry CI) — see
// qpdf_ops.hpp for the ODR story. Only the plain-std-types interface is
// visible here; NO qpdf header may be included in this file.
#include "qpdf_ops.hpp"
#include "pdf_interrupt.hpp"
#include "pdf_memory.hpp"

// tesseract + leptonica — OCR for scanned / image-only PDFs. Isolated into
// ocr_ops.cpp (mirrors the qpdf TU isolation): this file never includes
// <tesseract/*> or <leptonica/*>. Poppler renders here and hands the raw
// bitmap to pdf_ocr::Recognize* (zero-copy
// pixel path). TessBaseAPI lives as a thread_local inside ocr_ops — Init once
// per worker thread / language, Clear between pages (not per-row re-Init).
#include "ocr_ops.hpp"
#include "utf8proc.hpp"
// Apple Vision barcode detection (image_barcodes); plain std types only.
#include "vision_ocr.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <utility>
#include <vector>

namespace duckdb {
namespace pdf {

//===--------------------------------------------------------------------===//
// Shared helpers
//===--------------------------------------------------------------------===//
// The values `layout` accepts. 'auto' is not a poppler mode: it is the geometry
// engine (see "Page layout over positioned words"), and it is the default
// because it is the only one of the four that knows a page can have columns.
bool LayoutIsAuto(const string &s);

// Rejecting an unrecognised value is the whole point. Falling back to a default
// here used to make `layout := true` (which casts to the string 'true') and any
// typo silently produce the wrong text on multi-column pages, with no signal.
void ValidateLayout(const string &s, const string &function);

poppler::page::text_layout_enum LayoutFromString(const string &s, bool parse_tables, const string &function);

// poppler is not thread-safe across independent documents ON WINDOWS
// (observed: intermittent hard process crashes on Windows CI when concurrent
// multi-doc parse/extract ran unlocked). On macOS/Linux, workers own their
// documents and PopplerDocGuard allows concurrent page access.
//
// Opening is no exception: Poppler counts the users of its global parameters under a
// lock of its own, and the bundled fonts are registered once, before LoadDoc returns
// its first document. The mutex is recursive so that Windows helpers can safely call
// other guarded helpers (render, then encode).
//
// Windows MaxThreads may be >1: workers own private documents; PopplerDocGuard
// and LoadDoc keep Poppler calls serialized. Do NOT drop the Windows guard
// without re-proving multi-doc safety on CI.
std::recursive_mutex &PopplerMutex();

// Platform switch for parallel scan page work: POSIX runs per-document poppler
// calls lock-free (private doc); Windows takes PopplerMutex for the enclosing
// scope so multi-thread scan never re-enters the unlocked multi-doc crash path.
// Declaring a guard is a no-op on POSIX.
struct PopplerDocGuard {
#ifdef _WIN32
	std::lock_guard<std::recursive_mutex> lock {PopplerMutex()};
#else
	PopplerDocGuard() {
	} // user-provided ctor: a declared-but-"unused" guard never warns
#endif
};

// Counts what the sources without DuckDB reserve on this thread against the memory limit.
struct MemoryScope : public pdf_memory::Scope {
	explicit MemoryScope(ClientContext &context)
	    : pdf_memory::Scope(
	          [&context](size_t size) { BufferManager::GetBufferManager(context).ReserveMemory(size); },
	          [&context](size_t size) { BufferManager::GetBufferManager(context).FreeReservedMemory(size); }) {
	}
};

// Makes pdf_interrupt::Check on this thread stop when the query of `context` is cancelled,
// and counts memory for that query.
struct InterruptScope : public pdf_interrupt::Scope {
	explicit InterruptScope(ClientContext &context)
	    : pdf_interrupt::Scope([&context]() { context.BlockingInterruptCheck(); }), memory(context) {
	}

private:
	MemoryScope memory;
};

string UStringToUtf8(const poppler::ustring &u);

// A page's text with "\n" line ends on every platform: poppler ends lines with "\r\n" on Windows.
string PopplerPageText(const poppler::page &page, poppler::page::text_layout_enum layout);

// Character measurements count code points: std::string::size() is bytes, which
// overstates accented, symbol and non-Latin text and shrinks every width ratio.
int64_t Utf8CodepointCount(const string &text);

// DuckDB requires UTF-8 of a VARCHAR, but names in a PDF, such as those of fonts and tags, can
// hold any bytes. Those that are not UTF-8 are read as Latin-1, which most of the other writers use.
string ValidUtf8(const string &text);

// Direct DataChunk writers — allocate strings in DuckDB's vector heap (no Value intermediate).
void OutString(Vector &v, idx_t row, const string &s);

void OutStringNull(Vector &v, idx_t row);

// NULL for an empty string, or for one that is not `known`.
void OutStringOrNull(Vector &v, idx_t row, const string &s);
void OutStringOrNull(Vector &v, idx_t row, const string &s, bool known);

void OutInt32(Vector &v, idx_t row, int32_t x);

void OutInt32OrNull(Vector &v, idx_t row, int32_t x, bool known);

void OutInt64(Vector &v, idx_t row, int64_t x);

void OutDouble(Vector &v, idx_t row, double x);

void OutBool(Vector &v, idx_t row, bool x);

void OutDoubleNull(Vector &v, idx_t row);

void OutInt32Null(Vector &v, idx_t row);

void OutInt64Null(Vector &v, idx_t row);

// BLOB column: same heap path as scalar pdf_render (not AddString — binary-safe).
void OutBlob(Vector &v, idx_t row, const string &bytes);

// Empty string -> NULL TIMESTAMP (poppler unset dates are <= 0).
void OutDateOrNull(Vector &v, idx_t row, time_t t);

// Poppler (and OCR) often leave trailing form-feeds / CR / spaces on page text.
// Trim once at the product boundary so callers and tests do not re-trim every query.
string TrimPdfPageText(string s);

double Median(std::vector<double> v);

// 'a', 'b', 'c' for a message that lists what an argument can be.
string QuotedList(const vector<string> &items);

} // namespace pdf
} // namespace duckdb
