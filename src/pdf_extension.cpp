#include "pdf_office_conversion.hpp"
#ifdef __APPLE__
#include <CoreServices/CoreServices.h>
#endif
#define DUCKDB_EXTENSION_MAIN

#include "pdf_extension.hpp"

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
#include "pdf_function_docs.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/settings.hpp"
#include "duckdb/main/client_context_file_opener.hpp"
#include "duckdb/common/mutex.hpp"
#include "duckdb/execution/expression_executor_state.hpp"
#include "duckdb/parallel/task_scheduler.hpp"
#include "duckdb/parallel/callback_async_task.hpp"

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

// Bundled URW base-14 fonts + setErrorCallback (C++20 TUs — no private poppler
// headers in this C++11 DuckDB TU). See base14_fonts.hpp.
#include "base14_fonts.hpp"

// libharu — native PDF writer (C API) for write_pdf. No external processes.
#include <hpdf.h>

// qpdf — document-level operations (pdf_merge / pdf_split / pdf_rotate).
// Content-preserving structural transforms; no rasterization, no poppler.
// The qpdf implementation lives in its own C++17 translation unit
// (qpdf_ops.cpp) because qpdf headers require C++17 while this TU must build
// at whatever standard DuckDB drives (C++11 on the Linux registry CI) — see
// qpdf_ops.hpp for the ODR story. Only the plain-std-types interface is
// visible here; NO qpdf header may be included in this file.
#include "qpdf_ops.hpp"

// tesseract + leptonica — OCR for scanned / image-only PDFs. Isolated into
// ocr_ops.cpp (mirrors the qpdf TU isolation): this file never includes
// <tesseract/*> or <leptonica/*>. Poppler renders here and hands the raw
// bitmap to pdf_ocr::Recognize* (zero-copy
// pixel path). TessBaseAPI lives as a thread_local inside ocr_ops — Init once
// per worker thread / language, Clear between pages (not per-row re-Init).
#include "ocr_ops.hpp"
#include "utf8proc.hpp"
#include "winansi.hpp"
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

// Process spawn + PATH probing for runtime Office converters (to_pdf).
#ifdef _WIN32
#include <io.h>
#include <process.h>
#include <direct.h>
#include <fcntl.h>
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
// DuckDB's FileSystem::CreateDirectory is not the Win32 API macro.
#ifdef CreateDirectory
#undef CreateDirectory
#endif
#define popen  _popen
#define pclose _pclose
#else
#include <unistd.h>
#include <sys/wait.h>
#include <poll.h>
#include <signal.h>
#include <ftw.h>
#endif

namespace duckdb {

//===--------------------------------------------------------------------===//
// Shared helpers
//===--------------------------------------------------------------------===//
// The values `layout` accepts. 'auto' is not a poppler mode: it is the geometry
// engine (see "Page layout over positioned words"), and it is the default
// because it is the only one of the four that knows a page can have columns.
static bool LayoutIsAuto(const string &s) {
	return StringUtil::Lower(s) == "auto";
}

// Rejecting an unrecognised value is the whole point. Falling back to a default
// here used to make `layout := true` (which casts to the string 'true') and any
// typo silently produce the wrong text on multi-column pages, with no signal.
static void ValidateLayout(const string &s) {
	auto l = StringUtil::Lower(s);
	if (l != "auto" && l != "physical" && l != "reading" && l != "raw") {
		throw InvalidInputException("read_pdf: layout must be one of ['auto', 'physical', 'reading', 'raw'], not '%s'",
		                            s);
	}
}

static poppler::page::text_layout_enum LayoutFromString(const string &s, bool parse_tables) {
	if (parse_tables) {
		// physical layout preserves column alignment — the portable approximation of
		// poppler core's table mode (true cell extraction is a core-engine follow-up).
		return poppler::page::physical_layout;
	}
	ValidateLayout(s);
	auto l = StringUtil::Lower(s);
	if (l == "physical") {
		return poppler::page::physical_layout;
	}
	if (l == "raw") {
		return poppler::page::raw_order_layout;
	}
	// 'auto' never gets here — callers test LayoutIsAuto first and run the
	// geometry engine. It maps to 'reading' so a caller that has no word list
	// still returns text rather than nothing.
	return poppler::page::non_raw_non_physical_layout; // 'reading'
}

// poppler is not thread-safe across independent documents ON WINDOWS
// (observed: intermittent hard process crashes on Windows CI when concurrent
// multi-doc parse/extract ran unlocked). On macOS/Linux, workers own their
// documents and PopplerDocGuard allows concurrent page access.
//
// Document OPEN (LoadDoc) stays globally locked on every platform: it initializes
// globalParams and registers bundled fonts. Rasterization can run unlocked on
// macOS/Linux when each worker owns its document; Windows keeps the guard because
// concurrent multi-document Poppler use crashed in CI. The mutex is recursive so
// Windows helpers can safely call other guarded helpers (DocToSvg → render).
//
// Windows MaxThreads may be >1: workers own private documents; PopplerDocGuard
// and LoadDoc keep Poppler calls serialized. Do NOT drop the Windows guard
// without re-proving multi-doc safety on CI.
static std::recursive_mutex &PopplerMutex() {
	static std::recursive_mutex m;
	return m;
}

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

static string UStringToUtf8(const poppler::ustring &u) {
	poppler::byte_array b = u.to_utf8();
	return string(b.begin(), b.end());
}

// A page's text with "\n" line ends on every platform: poppler ends lines with "\r\n" on Windows.
static string PopplerPageText(const poppler::page &page, poppler::page::text_layout_enum layout) {
	const string text = UStringToUtf8(page.text(poppler::rectf(), layout));
	string out;
	out.reserve(text.size());
	for (size_t i = 0; i < text.size(); i++) {
		if (text[i] == '\r' && i + 1 < text.size() && text[i + 1] == '\n') {
			continue;
		}
		out.push_back(text[i]);
	}
	return out;
}

// Character measurements count code points: std::string::size() is bytes, which
// overstates accented, symbol and non-Latin text and shrinks every width ratio.
static int64_t Utf8CodepointCount(const string &text) {
	int64_t count = 0;
	for (unsigned char c : text) {
		if ((c & 0xC0) != 0x80) {
			count++;
		}
	}
	return count;
}

// Direct DataChunk writers — allocate strings in DuckDB's vector heap (no Value intermediate).
static void OutString(Vector &v, idx_t row, const string &s) {
	FlatVector::GetDataMutable<string_t>(v)[row] = StringVector::AddString(v, s);
}
static void OutStringNull(Vector &v, idx_t row) {
	FlatVector::SetNull(v, row, true);
}
static void OutStringOrNull(Vector &v, idx_t row, const string &s) {
	if (s.empty()) {
		OutStringNull(v, row);
	} else {
		OutString(v, row, s);
	}
}
static void OutInt32(Vector &v, idx_t row, int32_t x) {
	FlatVector::GetDataMutable<int32_t>(v)[row] = x;
}
static void OutInt64(Vector &v, idx_t row, int64_t x) {
	FlatVector::GetDataMutable<int64_t>(v)[row] = x;
}
static void OutDouble(Vector &v, idx_t row, double x) {
	FlatVector::GetDataMutable<double>(v)[row] = x;
}
static void OutBool(Vector &v, idx_t row, bool x) {
	FlatVector::GetDataMutable<bool>(v)[row] = x;
}
static void OutDoubleNull(Vector &v, idx_t row) {
	FlatVector::SetNull(v, row, true);
}
static void OutInt32Null(Vector &v, idx_t row) {
	FlatVector::SetNull(v, row, true);
}
static void OutInt64Null(Vector &v, idx_t row) {
	FlatVector::SetNull(v, row, true);
}
static void OutTimestamp(Vector &v, idx_t row, timestamp_t t) {
	FlatVector::GetDataMutable<timestamp_t>(v)[row] = t;
}
static void OutTimestampNull(Vector &v, idx_t row) {
	FlatVector::SetNull(v, row, true);
}
// BLOB column: same heap path as scalar pdf_to_png (not AddString — binary-safe).
static void OutBlob(Vector &v, idx_t row, const string &bytes) {
	FlatVector::GetDataMutable<string_t>(v)[row] =
	    StringVector::AddStringOrBlob(v, string_t(bytes.data(), static_cast<uint32_t>(bytes.size())));
}
// Empty string -> NULL TIMESTAMP (poppler unset dates are <= 0).
static void OutDateOrNull(Vector &v, idx_t row, time_t t) {
	if (t <= 0) {
		OutTimestampNull(v, row);
	} else {
		OutTimestamp(v, row, Timestamp::FromEpochSeconds((int64_t)t));
	}
}

// Poppler (and OCR) often leave trailing form-feeds / CR / spaces on page text.
// Trim once at the product boundary so callers and tests do not re-trim every query.
static string TrimPdfPageText(string s) {
	size_t start = 0;
	while (start < s.size()) {
		const unsigned char c = static_cast<unsigned char>(s[start]);
		if (c != ' ' && c != '\t' && c != '\n' && c != '\r' && c != '\f' && c != '\v') {
			break;
		}
		start++;
	}
	size_t end = s.size();
	while (end > start) {
		const unsigned char c = static_cast<unsigned char>(s[end - 1]);
		if (c != ' ' && c != '\t' && c != '\n' && c != '\r' && c != '\f' && c != '\v') {
			break;
		}
		end--;
	}
	if (start == 0 && end == s.size()) {
		return s;
	}
	return s.substr(start, end - start);
}

static string TempDir();

//===--------------------------------------------------------------------===//
// Table reconstruction (geometry over positioned words + optional ruling lines)
//
// Words come from poppler-cpp page::text_list() (or OCR). poppler-cpp does not
// expose path/graphics operators, so lattice (ruled) tables are recovered by
// parsing the page content stream with qpdf (already a hard dependency) for
// axis-aligned stroke segments and rectangles. That qpdf parse lives in the
// isolated C++17 translation unit (qpdf_ops.cpp) and returns raw RuledSegment
// values; ALL of the geometry below — including turning those segments into
// clustered rule positions — is pure std/poppler math with no qpdf types.
//
// Strategy:
//  1. LATTICE (preferred when present): vertical/horizontal stroke rules become
//     the authoritative column/row separators.
//  2. STREAM / whitespace (fallback): provisional per-row cells + a *global*
//     column model that votes on both left (xMin) and right (xMax) alignment so
//     right- / decimal-aligned numeric columns are not shattered.
//  3. MULTI-LINE CELLS: continuation rows (sparse rows continuing a previous
//     cell) are merged; the regularity gate is looser than the old "identical
//     filled-count majority" check while still rejecting body prose.
//===--------------------------------------------------------------------===//
struct PdfWord {
	double xMin = 0.0;
	double yMin = 0.0;
	double xMax = 0.0;
	double yMax = 0.0;
	double font_size = 0.0;
	string text;
};

struct RulingLines {
	std::vector<double> v_rules; // vertical rule x positions (sorted)
	std::vector<double> h_rules; // horizontal rule y positions (sorted)
	bool Usable() const {
		return v_rules.size() >= 3 && h_rules.size() >= 3; // outer box + ≥1 internal
	}
};

static double Median(std::vector<double> v) {
	if (v.empty()) {
		return 0.0;
	}
	std::sort(v.begin(), v.end());
	size_t m = v.size() / 2;
	if (v.size() % 2 == 1) {
		return v[m];
	}
	return 0.5 * (v[m - 1] + v[m]);
}

// Cluster 1-D positions that fall within `tol` of an existing cluster centroid.
// Returns sorted cluster centroids.
static std::vector<double> Cluster1D(std::vector<double> vals, double tol) {
	std::vector<double> centers;
	if (vals.empty()) {
		return centers;
	}
	std::sort(vals.begin(), vals.end());
	std::vector<double> bucket;
	for (double v : vals) {
		if (bucket.empty() || (v - bucket.back()) <= tol) {
			bucket.push_back(v);
		} else {
			centers.push_back(Median(bucket));
			bucket.clear();
			bucket.push_back(v);
		}
	}
	if (!bucket.empty()) {
		centers.push_back(Median(bucket));
	}
	return centers;
}

//===--------------------------------------------------------------------===//
// Page layout over positioned words
//
// Reading order is a geometric fact, not a rendering hint. Words arrive from
// page::text_list() (or OCR) with bounding boxes, and everything a reader needs
// — which column a word sits in, which line, and what order the lines go in —
// follows from those boxes. This is the single implementation: read_pdf,
// read_pdf_words, read_pdf_lines, read_pdf_elements and pdf_to_markdown all
// group words through it, so they cannot disagree about what a line is.
//
// Poppler's own text modes stay reachable through `layout` because they answer
// different questions: 'physical' pads with spaces to imitate the printed page,
// 'raw' reports content-stream order. Neither of them knows what a column is.
//===--------------------------------------------------------------------===//
struct LayoutWord {
	double x0 = 0.0;
	double y0 = 0.0;
	double x1 = 0.0;
	double y1 = 0.0;
	double font_size = 0.0; // 0 when unknown (OCR); only used to spot display type
	// poppler text_box::rotation(): quarter turns, 0 for upright text. OCR words are 0.
	int rotation = 0;
	string text;
};

struct MergedTextBox {
	double x0 = 0.0;
	double y0 = 0.0;
	double x1 = 0.0;
	double y1 = 0.0;
	string text;
	string font_name;
	double font_size = 0.0;
	bool has_font = false;
	bool has_space_after = true;
	int rotation = 0;
};

// Where a word sits along the direction its line is read, so that sorting a line's
// words by this key reads them in order. Upright text runs left to right; a quarter
// turn runs top to bottom (1) or bottom to top (3), and upside-down text right to left.
// Sorting a turned line by x0 instead, which every caller used to do, gives an
// arbitrary order: all its words share one x.
static double LayoutReadingKey(int rotation, double x0, double y0, double x1, double y1) {
	switch (rotation & 3) {
	case 1:
		return y0;
	case 2:
		return -x1;
	case 3:
		return -y1;
	default:
		return x0;
	}
}

static double LayoutReadingKey(const LayoutWord &w) {
	return LayoutReadingKey(w.rotation, w.x0, w.y0, w.x1, w.y1);
}

// A word joins a line when it overlaps that line vertically by at least this
// fraction of the shorter of the two heights.
static constexpr double LAYOUT_LINE_OVERLAP_MIN_RATIO = 0.5;

// Two boxes on one line that touch within this fraction of the shorter box height
// are one word when poppler says no space follows the first. A ligature run and the
// rest of its word overlap by a small fraction of the type size (0.2pt at 12.75pt),
// while a real word space is about a quarter of it; scaling by height keeps the
// test the same from footnote to display type, including boxes with no font info.
static constexpr double LAYOUT_JOIN_MAX_GAP_RATIO = 0.1;

// Poppler reports a ligature run, or a superscript such as "26" + "th", as separate
// boxes and the extension would join them with a space. Merge them back into one word.
static std::vector<MergedTextBox> MergeSpacelessBoxes(std::vector<poppler::text_box> boxes) {
	std::vector<MergedTextBox> merged;
	merged.reserve(boxes.size());
	for (auto &box : boxes) {
		string text = UStringToUtf8(box.text());
		if (!pdf_ocr::HasGlyphs(text)) {
			continue;
		}
		auto r = box.bbox();
		MergedTextBox current;
		current.x0 = r.x();
		current.y0 = r.y();
		current.x1 = r.x() + r.width();
		current.y1 = r.y() + r.height();
		current.text = std::move(text);
		current.has_font = box.has_font_info();
		if (current.has_font) {
			current.font_name = box.get_font_name();
			current.font_size = box.get_font_size();
		}
		current.has_space_after = box.has_space_after();
		current.rotation = box.rotation();
		if (!merged.empty()) {
			auto &previous = merged.back();
			double gap = current.x0 - previous.x1;
			double overlap = MinValue<double>(current.y1, previous.y1) - MaxValue<double>(current.y0, previous.y0);
			double shorter = MinValue<double>(current.y1 - current.y0, previous.y1 - previous.y0);
			bool same_line = shorter > 0.0 && overlap >= LAYOUT_LINE_OVERLAP_MIN_RATIO * shorter;
			// The gap test is horizontal, so it only describes two upright boxes.
			if (current.rotation == 0 && previous.rotation == 0 && !previous.has_space_after && same_line &&
			    std::fabs(gap) < LAYOUT_JOIN_MAX_GAP_RATIO * shorter) {
				previous.text += current.text;
				previous.x0 = MinValue<double>(previous.x0, current.x0);
				previous.y0 = MinValue<double>(previous.y0, current.y0);
				previous.x1 = MaxValue<double>(previous.x1, current.x1);
				previous.y1 = MaxValue<double>(previous.y1, current.y1);
				previous.has_space_after = current.has_space_after; // a word of three runs keeps merging
				continue;
			}
		}
		merged.push_back(std::move(current));
	}
	return merged;
}

// A candidate gutter must be this many median character widths wide, measured
// in the units the page itself chose rather than in absolute points.
static constexpr double LAYOUT_GUTTER_MIN_CHARS = 3.0;
// ...and every column a gutter produces must be at least this fraction of the
// page wide. This is what separates a column boundary from the regular gaps
// inside a table: on the DuckDB Friendly SQL calendar the prose/grid gutter is
// 53.8pt and leaves columns 42% and 40% of the page wide, while the gaps
// between weekday columns are 20.6pt and would leave columns 3% wide.
static constexpr double LAYOUT_BAND_MIN_WIDTH_RATIO = 0.12;
// ...and wide enough to hold a line of text, measured in the page's own
// characters. A page fraction alone is not enough, because a small page can
// carry a narrow table whose cell columns are a large fraction of it:
// test/data/table.pdf splits Item | Qty | Price into bands 34% and 47% of the
// page, but only 12 characters wide. Real reading columns are far wider — the
// calendar's are 65 characters, a two-column paper's around 45.
static constexpr double LAYOUT_BAND_MIN_CHARS = 20.0;
// Pages with less text than this are never split.
static constexpr size_t LAYOUT_MIN_WORDS_TO_SPLIT = 12;
static constexpr size_t LAYOUT_MAX_BANDS = 8;
// A fallback edge must recur on three words; the affected paper pages have
// hundreds of aligned body edges, while figure/table edges are shorter runs.
static constexpr size_t LAYOUT_MIN_GUTTER_EDGE_SUPPORT = 3;
// A fallback gutter needs 20 words on each side; the paper has hundreds per
// body column, while the markdown fixture's right-side table has only ten.
static constexpr size_t LAYOUT_MIN_GUTTER_SIDE_WORDS = 20;
// Poppler's repeated column edges vary by less than 1.5pt in the measured
// paper, so this tolerance ignores that jitter without merging adjacent cells.
static constexpr double LAYOUT_GUTTER_EDGE_TOLERANCE = 1.5;
// A fallback gutter may be crossed only by lines that carry little of the page's text:
// at most this fraction of all words may sit on a line the corridor crosses. Figure
// labels and titles crossing a real gutter are a handful of words per line, whereas
// full-width prose above or beside a figure or table is most of the page's words, and
// cutting there would slice each of those lines in two. Each side also needs this many
// lines of its own.
static constexpr double LAYOUT_GUTTER_MAX_CROSSING_WORD_RATIO = 0.2;
static constexpr size_t LAYOUT_MIN_GUTTER_SIDE_LINES = 8;
// A full-width figure and its caption over two columns put more than that on crossing
// lines: 21%, 22% and 35% of the words on pages 11, 6 and 10 of arXiv 2610.39302, which
// the limit above read as one column, fusing the columns line by line. So does a
// single-column page holding a two-column table — the DuckDB documentation's
// Function | Description tables cross 20-50% too — and cutting that one reads every
// name before every description. Up to this ceiling, a corridor is accepted only when
// what it separates looks like reading columns rather than table columns.
static constexpr double LAYOUT_GUTTER_MAX_CROSSING_WORD_RATIO_FOR_COLUMNS = 0.5;
// Reading columns are set to one width: the narrower side is at least this fraction of
// the wider (0.94-0.99 on the arXiv pages above). A table's cell boundary falls wherever
// its content puts it (median 0.42 over the 155 documentation and blog pages it split).
static constexpr double LAYOUT_COLUMN_MIN_WIDTH_RATIO = 0.8;
// ...and hold prose: the median line on the sparser side carries at least this many
// words (6-9 on the arXiv pages; table cells and code carry 1-4 on every page above
// that passes the width test).
static constexpr double LAYOUT_COLUMN_MIN_MEDIAN_WORDS = 5.0;
// ...and are both filled: the side with fewer lines has at least this fraction of the
// other's (0.87-0.98 on the arXiv pages). A wide table split down the middle beside code
// fills one side only: DuckDB blog page 603 has 10 table rows on the right against 41
// lines on the left, and passes the two tests above because its cells are word-dense.
static constexpr double LAYOUT_COLUMN_MIN_LINE_RATIO = 0.5;
// ...and are both words: on the side with fewer, at least this fraction of the words are
// alphabetic (LayoutIsAlphabeticWord). Prose columns score 0.80-0.96 (arXiv pages 6, 10
// and 11, a two-column job description in a school-district loss-run exhibit). A carrier
// loss-run table split between its policy and date cells and its dollar amounts passes
// the three tests above, with six cells a row on both halves of the full table, but
// scores 0.25 at most: cells like `08/15/2024`, `D350147` and `$217,183` are not words.
static constexpr double LAYOUT_COLUMN_MIN_ALPHABETIC_RATIO = 0.5;
// A word of letters, with hyphens or apostrophes inside it and punctuation at its
// edges, as prose is made of. Any byte of a multi-byte UTF-8 sequence counts as a
// letter, so accented and non-Latin words count; digits, `$`, `/` and `_` do not.
static bool LayoutIsAlphabeticWord(const string &text) {
	static const char *edge_punctuation = ".,;:()[]{}\"!?*";
	size_t begin = 0;
	size_t end = text.size();
	while (begin < end && strchr(edge_punctuation, text[begin]) != nullptr) {
		begin++;
	}
	while (end > begin && strchr(edge_punctuation, text[end - 1]) != nullptr) {
		end--;
	}
	if (begin == end) {
		return false;
	}
	for (size_t i = begin; i < end; i++) {
		const auto c = static_cast<unsigned char>(text[i]);
		const bool letter = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c >= 0x80;
		if (!letter && c != '-' && c != '\'') {
			return false;
		}
	}
	return true;
}
// LayoutLineIds is defined after the band code that calls it.
// `spanning_lines`, when given, receives one flag per line id (index id - 1):
// whether that line crosses a column gutter.
static std::vector<int32_t> LayoutLineIds(std::vector<LayoutWord> words, std::vector<int32_t> &bands,
                                          const std::vector<std::pair<double, double>> &gutters = {},
                                          std::vector<bool> *spanning_lines = nullptr);
// Words set this much larger than the body font are display type — titles and
// banners, which routinely straddle a gutter. They get no vote on where the
// gutters are, but they are still placed in a band afterwards.
static constexpr double LAYOUT_DISPLAY_FONT_RATIO = 1.6;

static double LayoutMedianCharWidth(const std::vector<LayoutWord> &words) {
	std::vector<double> widths;
	widths.reserve(words.size());
	for (const auto &w : words) {
		if (!w.text.empty() && w.x1 > w.x0) {
			widths.push_back((w.x1 - w.x0) / static_cast<double>(Utf8CodepointCount(w.text)));
		}
	}
	return Median(std::move(widths));
}

// Keep the existing page-wide candidates first; the vertical-run fallback below
// is only needed when spanning content makes those candidates unusable.
static std::vector<std::pair<double, double>> LayoutGutters(const std::vector<LayoutWord> &words, double min_width) {
	std::vector<std::pair<double, double>> spans;
	spans.reserve(words.size());
	for (const auto &w : words) {
		spans.emplace_back(w.x0, w.x1);
	}
	std::sort(spans.begin(), spans.end());
	std::vector<std::pair<double, double>> gutters;
	if (spans.empty()) {
		return gutters;
	}
	double run_max = spans.front().second;
	for (size_t i = 1; i < spans.size(); i++) {
		if (spans[i].first - run_max >= min_width) {
			gutters.emplace_back(run_max, spans[i].first);
		}
		run_max = MaxValue<double>(run_max, spans[i].second);
	}
	return gutters;
}

// Find edge pairs whose corridor stays clear across the longest vertical run.
// A spanning word blocks only its own y-range rather than the whole page.
static std::vector<std::pair<double, double>> LayoutGuttersByVerticalRun(const std::vector<LayoutWord> &words,
                                                                         double min_width, double page_left,
                                                                         double page_right, double min_band) {
	struct EdgeCluster {
		double position;
		size_t count;
	};
	const double edge_tol = LAYOUT_GUTTER_EDGE_TOLERANCE;
	auto cluster_edges = [&](bool right_edges) {
		std::vector<double> positions;
		positions.reserve(words.size());
		for (const auto &word : words) {
			positions.push_back(right_edges ? word.x1 : word.x0);
		}
		std::sort(positions.begin(), positions.end());
		std::vector<EdgeCluster> clusters;
		for (double position : positions) {
			if (clusters.empty() || position - clusters.back().position > edge_tol) {
				clusters.push_back({position, 1});
			} else {
				clusters.back().position =
				    (clusters.back().position * static_cast<double>(clusters.back().count) + position) /
				    static_cast<double>(clusters.back().count + 1);
				clusters.back().count++;
			}
		}
		return clusters;
	};
	auto left_edges = cluster_edges(true);
	auto right_edges = cluster_edges(false);
	struct Candidate {
		double first;
		double second;
		size_t side_lines; // lines that sit wholly on one side of the corridor
	};
	std::vector<Candidate> candidates;
	// Lines are grouped without regard to columns, so a line of two-column text is
	// one line with words on both sides of the corridor.
	std::vector<int32_t> no_bands(words.size(), 0);
	const auto line_of = LayoutLineIds(words, no_bands);
	int32_t n_lines = 0;
	for (int32_t l : line_of) {
		n_lines = MaxValue<int32_t>(n_lines, l);
	}
	std::vector<size_t> words_on_line(static_cast<size_t>(n_lines) + 1, 0);
	for (int32_t l : line_of) {
		words_on_line[static_cast<size_t>(l)]++;
	}
	std::vector<char> alphabetic(words.size(), 0);
	for (size_t i = 0; i < words.size(); i++) {
		alphabetic[i] = LayoutIsAlphabeticWord(words[i].text);
	}
	for (const auto &left : left_edges) {
		if (left.count < LAYOUT_MIN_GUTTER_EDGE_SUPPORT) {
			continue;
		}
		for (const auto &right : right_edges) {
			if (right.count < LAYOUT_MIN_GUTTER_EDGE_SUPPORT || right.position - left.position < min_width) {
				continue;
			}
			const double midpoint = 0.5 * (left.position + right.position);
			if (midpoint - page_left < min_band || page_right - midpoint < min_band) {
				continue;
			}
			size_t left_words = 0;
			size_t right_words = 0;
			for (const auto &word : words) {
				left_words += word.x1 <= left.position + edge_tol;
				right_words += word.x0 >= right.position - edge_tol;
			}
			if (left_words < LAYOUT_MIN_GUTTER_SIDE_WORDS || right_words < LAYOUT_MIN_GUTTER_SIDE_WORDS) {
				continue;
			}
			// A gutter has text on both sides of it, at the same heights, on most lines.
			// Blank space alone is not evidence: the empty middle of a figure is clear
			// too, and cutting there would slice every full-width prose line in two.
			std::vector<size_t> left_words_on(static_cast<size_t>(n_lines) + 1, 0);
			std::vector<size_t> right_words_on(static_cast<size_t>(n_lines) + 1, 0);
			std::vector<size_t> left_alphabetic_on(static_cast<size_t>(n_lines) + 1, 0);
			std::vector<size_t> right_alphabetic_on(static_cast<size_t>(n_lines) + 1, 0);
			std::vector<char> crosses(static_cast<size_t>(n_lines) + 1, 0);
			for (size_t i = 0; i < words.size(); i++) {
				const auto &word = words[i];
				const size_t l = static_cast<size_t>(line_of[i]);
				if (word.x1 <= left.position + edge_tol) {
					left_words_on[l]++;
					left_alphabetic_on[l] += alphabetic[i];
				} else if (word.x0 >= right.position - edge_tol) {
					right_words_on[l]++;
					right_alphabetic_on[l] += alphabetic[i];
				} else {
					crosses[l] = 1;
				}
			}
			size_t crossing_words = 0;
			std::vector<double> left_line_words;
			std::vector<double> right_line_words;
			size_t left_side_words = 0;
			size_t right_side_words = 0;
			size_t left_side_alphabetic = 0;
			size_t right_side_alphabetic = 0;
			for (size_t l = 1; l <= static_cast<size_t>(n_lines); l++) {
				if (crosses[l]) {
					crossing_words += words_on_line[l];
					continue;
				}
				if (left_words_on[l] > 0) {
					left_line_words.push_back(static_cast<double>(left_words_on[l]));
					left_side_words += left_words_on[l];
					left_side_alphabetic += left_alphabetic_on[l];
				}
				if (right_words_on[l] > 0) {
					right_line_words.push_back(static_cast<double>(right_words_on[l]));
					right_side_words += right_words_on[l];
					right_side_alphabetic += right_alphabetic_on[l];
				}
			}
			const size_t left_lines = left_line_words.size();
			const size_t right_lines = right_line_words.size();
			if (left_lines < LAYOUT_MIN_GUTTER_SIDE_LINES || right_lines < LAYOUT_MIN_GUTTER_SIDE_LINES) {
				continue;
			}
			const double crossing_ratio = static_cast<double>(crossing_words) / static_cast<double>(words.size());
			if (crossing_ratio > LAYOUT_GUTTER_MAX_CROSSING_WORD_RATIO_FOR_COLUMNS) {
				continue;
			}
			if (crossing_ratio > LAYOUT_GUTTER_MAX_CROSSING_WORD_RATIO) {
				const double left_width = midpoint - page_left;
				const double right_width = page_right - midpoint;
				const double width_ratio =
				    MinValue<double>(left_width, right_width) / MaxValue<double>(left_width, right_width);
				const double sparser_median =
				    MinValue<double>(Median(std::move(left_line_words)), Median(std::move(right_line_words)));
				const double line_ratio = static_cast<double>(MinValue<size_t>(left_lines, right_lines)) /
				                          static_cast<double>(MaxValue<size_t>(left_lines, right_lines));
				// Both sides hold at least LAYOUT_MIN_GUTTER_SIDE_LINES lines of words here.
				const double alphabetic_ratio = MinValue<double>(
				    static_cast<double>(left_side_alphabetic) / static_cast<double>(left_side_words),
				    static_cast<double>(right_side_alphabetic) / static_cast<double>(right_side_words));
				if (width_ratio < LAYOUT_COLUMN_MIN_WIDTH_RATIO || sparser_median < LAYOUT_COLUMN_MIN_MEDIAN_WORDS ||
				    line_ratio < LAYOUT_COLUMN_MIN_LINE_RATIO ||
				    alphabetic_ratio < LAYOUT_COLUMN_MIN_ALPHABETIC_RATIO) {
					continue;
				}
			}
			candidates.push_back({left.position, right.position, left_lines + right_lines});
		}
	}
	if (candidates.empty()) {
		return {};
	}
	Candidate best = candidates.front();
	for (const auto &candidate : candidates) {
		if (candidate.side_lines > best.side_lines || (candidate.side_lines == best.side_lines &&
		                                               candidate.second - candidate.first > best.second - best.first)) {
			best = candidate;
		}
	}
	return {{best.first, best.second}};
}

// The rotation every word on the page shares, or 0 when the page is upright or
// mixes rotations (its turned words are margin stamps and axis labels, not the body).
static int LayoutPageRotation(const std::vector<LayoutWord> &words) {
	const int rotation = words.empty() ? 0 : words.front().rotation & 3;
	for (const auto &w : words) {
		if ((w.rotation & 3) != rotation) {
			return 0;
		}
	}
	return rotation;
}

// Map a fully turned page's words into reading coordinates: the frame the text
// reads in, where the band axis runs across the columns and the line axis down
// the lines. The copies are upright in that frame by construction, so their
// rotation is cleared; the order is unchanged, so band and line ids index the
// original words.
static std::vector<LayoutWord> LayoutToReadingCoords(const std::vector<LayoutWord> &words, int rotation) {
	std::vector<LayoutWord> reading = words;
	for (auto &w : reading) {
		const double x0 = w.x0, y0 = w.y0, x1 = w.x1, y1 = w.y1;
		switch (rotation) {
		case 1: // quarter turn: columns separate in y, lines stack in -x
			w.x0 = y0;
			w.x1 = y1;
			w.y0 = -x1;
			w.y1 = -x0;
			break;
		case 2: // upside down: both axes mirror
			w.x0 = -x1;
			w.x1 = -x0;
			w.y0 = -y1;
			w.y1 = -y0;
			break;
		default: // 270: columns separate in -y, lines stack in x
			w.x0 = -y1;
			w.x1 = -y0;
			w.y0 = x0;
			w.y1 = x1;
			break;
		}
		w.rotation = 0;
	}
	return reading;
}

// Split a page into reading columns. Returns a 0-based band id per input word,
// parallel to `words`; an all-zero result means one column.
//
// A fully turned page — every word the same nonzero rotation — reads in a
// rotated frame: its columns separate along the display axis the upright code
// never looks at (a /Rotate 90 two-column page's columns are 157pt apart in y,
// not x), so the body-word filter below would find nothing and the page would
// read row-major, and upside-down even fuse the two columns into one line
// (rotation 2 groups by y-overlap). Map such a page into reading coordinates
// first — the band axis runs across the columns in reading order, the line
// axis down the lines in reading order — and run the same analysis there. The
// copies are upright in that frame by construction, so their rotation is
// cleared; the band ids index the original words, so they map straight back.
// Gutters are not passed through in reading coordinates: the callers' spanning
// test only looks at upright fragments, and a fully turned page has none.
//
// The band floor is 12% of the page width, so it must be measured in the
// frame the analysis runs in: the reading width for a fully turned page —
// the display height on a quarter turn, the display width upside down —
// not the display width the callers pass for upright pages. A ledger page
// (1224pt media width) split at /Rotate 90/270 but not at 0/180, and a
// small-type letter page did the opposite, because the floor was computed
// against 792pt in one case and 612/1224pt in the other.
static std::vector<int32_t> LayoutColumnBands(const std::vector<LayoutWord> &words, double page_width,
                                              double page_height,
                                              std::vector<std::pair<double, double>> *accepted_gutters = nullptr) {
	std::vector<int32_t> band_of(words.size(), 0);
	if (accepted_gutters) {
		accepted_gutters->clear();
	}
	if (words.size() < LAYOUT_MIN_WORDS_TO_SPLIT || page_width <= 0.0) {
		return band_of;
	}
	const int rotation = LayoutPageRotation(words);
	if (rotation != 0) {
		std::vector<LayoutWord> reading = LayoutToReadingCoords(words, rotation);
		// The recursive analysis runs in reading coordinates, so its band
		// floor needs the reading width: the display height on a quarter
		// turn (the page is that wide in the reading frame), the display
		// width upside down (same dimensions either way). Without this the
		// floor is 12% of the display width and the split decision flips
		// with the page's rotation.
		double reading_width = page_width;
		if (page_height > 0.0 && (rotation == 1 || rotation == 3)) {
			reading_width = page_height;
		}
		return LayoutColumnBands(reading, reading_width, 0.0, nullptr);
	}
	std::vector<double> sizes;
	for (const auto &w : words) {
		if (w.font_size > 0.0) {
			sizes.push_back(w.font_size);
		}
	}
	const double body = Median(std::move(sizes));
	std::vector<LayoutWord> body_words;
	body_words.reserve(words.size());
	for (const auto &w : words) {
		// Turned text (a margin stamp, an axis label) is not body text either: its box
		// runs across lines, so it would join lines that never meet in the fallback's
		// page-wide grouping and inflate the words a corridor appears to cross.
		if (w.rotation == 0 && (body <= 0.0 || w.font_size <= 0.0 || w.font_size <= LAYOUT_DISPLAY_FONT_RATIO * body)) {
			body_words.push_back(w);
		}
	}
	if (body_words.size() < LAYOUT_MIN_WORDS_TO_SPLIT) {
		return band_of;
	}
	const double char_width = LayoutMedianCharWidth(body_words);
	const double min_gutter = MaxValue<double>(LAYOUT_GUTTER_MIN_CHARS * char_width, 1.0);
	double left = body_words.front().x0;
	double right = body_words.front().x1;
	for (const auto &w : body_words) {
		left = MinValue<double>(left, w.x0);
		right = MaxValue<double>(right, w.x1);
	}
	// Corridors of the same width are one phenomenon — a table's cell pitch, or
	// the gutters of an N-column layout — so they are accepted or rejected as a
	// class. Judging them one at a time does not work: three of the DuckDB
	// calendar's seven 20.6pt cell gaps sit far enough apart to pass the
	// band-width test individually, which chops its date grid into four columns.
	const double width_tol = MaxValue<double>(1.5, 0.25 * char_width);
	const double min_band =
	    MaxValue<double>(LAYOUT_BAND_MIN_WIDTH_RATIO * page_width, LAYOUT_BAND_MIN_CHARS * char_width);
	auto choose_gutters = [&](const std::vector<std::pair<double, double>> &candidates) {
		std::vector<double> class_width; // representative width per class
		std::vector<std::vector<std::pair<double, double>>> class_gutters;
		for (const auto &g : candidates) {
			const double w = g.second - g.first;
			size_t at = class_width.size();
			for (size_t i = 0; i < class_width.size(); i++) {
				if (std::fabs(class_width[i] - w) <= width_tol) {
					at = i;
					break;
				}
			}
			if (at == class_width.size()) {
				class_width.push_back(w);
				class_gutters.emplace_back();
			}
			class_gutters[at].push_back(g);
		}
		std::vector<std::pair<double, double>> gutters;
		std::vector<size_t> by_width(class_width.size());
		for (size_t i = 0; i < by_width.size(); i++) {
			by_width[i] = i;
		}
		std::sort(by_width.begin(), by_width.end(),
		          [&](size_t a, size_t b) { return class_width[a] > class_width[b]; });

		// Widest class first, and take a class only while every column it leaves
		// behind is still wide enough to be a column rather than a cell.
		for (size_t ci : by_width) {
			const auto &members = class_gutters[ci];
			if (gutters.size() + members.size() + 1 > LAYOUT_MAX_BANDS) {
				continue;
			}
			auto trial = gutters;
			trial.insert(trial.end(), members.begin(), members.end());
			std::sort(trial.begin(), trial.end(),
			          [](const std::pair<double, double> &a, const std::pair<double, double> &b) {
				          return 0.5 * (a.first + a.second) < 0.5 * (b.first + b.second);
			          });
			bool ok = true;
			double prev = left;
			for (const auto &g : trial) {
				double c = 0.5 * (g.first + g.second);
				if (c - prev < min_band) {
					ok = false;
					break;
				}
				prev = c;
			}
			if (ok && right - prev >= min_band) {
				gutters = std::move(trial);
			}
		}
		return gutters;
	};

	// A page-wide sweep can leave only figure/table corridors. Retry with the
	// longest line-spanning runs before concluding that the page is one column.
	auto gutters = choose_gutters(LayoutGutters(body_words, min_gutter));
	if (gutters.empty()) {
		gutters = choose_gutters(LayoutGuttersByVerticalRun(body_words, min_gutter, left, right, min_band));
	}
	if (gutters.empty()) {
		return band_of;
	}
	if (accepted_gutters) {
		*accepted_gutters = gutters;
	}
	for (size_t i = 0; i < words.size(); i++) {
		const double mid = 0.5 * (words[i].x0 + words[i].x1);
		int32_t band = 0;
		for (const auto &g : gutters) {
			double c = 0.5 * (g.first + g.second);
			if (mid > c) {
				band++;
			}
		}
		band_of[i] = band;
	}
	return band_of;
}

// 1-based line ids in reading order: columns left to right, lines top to bottom
// within a column. Parallel to `words`.
static std::vector<int32_t> LayoutLineIds(std::vector<LayoutWord> words, std::vector<int32_t> &bands,
                                          const std::vector<std::pair<double, double>> &gutters,
                                          std::vector<bool> *spanning_lines) {
	std::vector<int32_t> line_of(words.size(), 0);
	if (words.empty()) {
		return line_of;
	}
	// A fully turned page groups its lines in the frame it reads in, not the
	// display frame: the bands already come from reading coordinates, but the
	// grouping below ran on the display boxes, so a quarter-turned row split
	// into one line per column while the upright page merged it
	// (pdf_text_rotated_pages.test:106). Map the words first — rotation
	// cleared, so the upright grouping applies — and the line ids still index
	// the original words, as the bands do. Mixed-rotation pages are untouched:
	// their turned words are margin stamps and axis labels, not the body.
	const int rotation = LayoutPageRotation(words);
	if (rotation != 0) {
		words = LayoutToReadingCoords(words, rotation);
	}
	struct LineGroup {
		std::vector<size_t> members;
		int32_t band;
		double y0;
		double y1;
		bool spanning;
		bool rotated; // a line of turned text (rotation != 0)
		double x0;
		double x1;
	};
	std::vector<size_t> order(words.size());
	for (size_t i = 0; i < order.size(); i++) {
		order[i] = i;
	}
	std::sort(order.begin(), order.end(), [&](size_t a, size_t b) {
		if (bands[a] != bands[b]) {
			return bands[a] < bands[b];
		}
		if (words[a].y0 != words[b].y0) {
			return words[a].y0 < words[b].y0;
		}
		return words[a].x0 < words[b].x0;
	});
	// Turned text never joins an upright line. Its box runs across the lines it sits
	// beside — arXiv's vertical margin stamp is 20pt wide and 20-56pt tall beside 13pt
	// lines of the abstract — and a line grows to cover every word it takes in, so one
	// stamp word used to swallow the next three to five lines and interleave their words.
	std::vector<LineGroup> fragments;
	std::vector<size_t> turned;
	for (size_t idx : order) {
		const auto &w = words[idx];
		if (w.rotation != 0) {
			turned.push_back(idx);
			continue;
		}
		bool joined = !fragments.empty() && bands[idx] == fragments.back().band;
		if (joined) {
			const auto &fragment = fragments.back();
			const double overlap = MinValue<double>(w.y1, fragment.y1) - MaxValue<double>(w.y0, fragment.y0);
			const double shorter = MinValue<double>(w.y1 - w.y0, fragment.y1 - fragment.y0);
			joined = shorter > 0.0 && overlap >= LAYOUT_LINE_OVERLAP_MIN_RATIO * shorter;
		}
		if (joined) {
			auto &fragment = fragments.back();
			fragment.members.push_back(idx);
			fragment.y0 = MinValue<double>(fragment.y0, w.y0);
			fragment.y1 = MaxValue<double>(fragment.y1, w.y1);
			fragment.x0 = MinValue<double>(fragment.x0, w.x0);
			fragment.x1 = MaxValue<double>(fragment.x1, w.x1);
		} else {
			fragments.push_back({{idx}, bands[idx], w.y0, w.y1, false, false, w.x0, w.x1});
		}
	}
	// A line of turned text is the same test turned with it: words of one rotation in
	// one band whose boxes overlap across the direction they are read. Upside-down
	// text (rotation 2) runs horizontally, so it groups by height like upright text;
	// quarter-turned text (1, 3) runs vertically, so it groups by column. And two
	// vertical runs that share an x but sit far apart along the reading direction
	// are two lines, not one — a rotated two-column page maps both columns onto the
	// same x — so a quarter-turned word also has to sit next to the line it joins:
	// no further along the reading direction than its own width (about one em).
	std::sort(turned.begin(), turned.end(), [&](size_t a, size_t b) {
		if (bands[a] != bands[b]) {
			return bands[a] < bands[b];
		}
		if (words[a].rotation != words[b].rotation) {
			return words[a].rotation < words[b].rotation;
		}
		if (words[a].rotation == 2) {
			if (words[a].y0 != words[b].y0) {
				return words[a].y0 < words[b].y0;
			}
		} else if (words[a].x0 != words[b].x0) {
			return words[a].x0 < words[b].x0;
		}
		return LayoutReadingKey(words[a]) < LayoutReadingKey(words[b]);
	});
	const size_t first_turned_fragment = fragments.size();
	for (size_t idx : turned) {
		const auto &w = words[idx];
		bool joined = fragments.size() > first_turned_fragment && bands[idx] == fragments.back().band &&
		              w.rotation == words[fragments.back().members.front()].rotation;
		if (joined) {
			const auto &fragment = fragments.back();
			if (w.rotation == 2) {
				const double overlap = MinValue<double>(w.y1, fragment.y1) - MaxValue<double>(w.y0, fragment.y0);
				const double shorter = MinValue<double>(w.y1 - w.y0, fragment.y1 - fragment.y0);
				joined = shorter > 0.0 && overlap >= LAYOUT_LINE_OVERLAP_MIN_RATIO * shorter;
			} else {
				const double overlap = MinValue<double>(w.x1, fragment.x1) - MaxValue<double>(w.x0, fragment.x0);
				const double narrower = MinValue<double>(w.x1 - w.x0, fragment.x1 - fragment.x0);
				joined = narrower > 0.0 && overlap >= LAYOUT_LINE_OVERLAP_MIN_RATIO * narrower;
				if (joined) {
					// Reading direction is top to bottom for 1, bottom to top for 3.
					const double gap = w.rotation == 1 ? w.y0 - fragment.y1 : fragment.y0 - w.y1;
					joined = gap <= w.x1 - w.x0;
				}
			}
		}
		if (joined) {
			auto &fragment = fragments.back();
			fragment.members.push_back(idx);
			fragment.y0 = MinValue<double>(fragment.y0, w.y0);
			fragment.y1 = MaxValue<double>(fragment.y1, w.y1);
			fragment.x0 = MinValue<double>(fragment.x0, w.x0);
			fragment.x1 = MaxValue<double>(fragment.x1, w.x1);
		} else {
			fragments.push_back({{idx}, bands[idx], w.y0, w.y1, false, true, w.x0, w.x1});
		}
	}
	for (auto &fragment : fragments) {
		if (fragment.rotated) {
			continue;
		}
		for (size_t idx : fragment.members) {
			for (const auto &gutter : gutters) {
				if (words[idx].x0 < gutter.second - LAYOUT_GUTTER_EDGE_TOLERANCE &&
				    words[idx].x1 > gutter.first + LAYOUT_GUTTER_EDGE_TOLERANCE) {
					fragment.spanning = true;
					break;
				}
			}
			if (fragment.spanning) {
				break;
			}
		}
	}
	std::vector<LineGroup> groups;
	std::vector<bool> consumed(fragments.size(), false);
	auto overlaps = [](const LineGroup &a, const LineGroup &b) {
		const double overlap = MinValue<double>(a.y1, b.y1) - MaxValue<double>(a.y0, b.y0);
		const double shorter = MinValue<double>(a.y1 - a.y0, b.y1 - b.y0);
		return shorter > 0.0 && overlap >= LAYOUT_LINE_OVERLAP_MIN_RATIO * shorter;
	};
	const double max_span_gap = MaxValue<double>(6.0, 1.5 * LayoutMedianCharWidth(words));
	auto connects = [&](const LineGroup &a, const LineGroup &b) {
		if (a.band == b.band) {
			return false;
		}
		const auto &left_group = a.band < b.band ? a : b;
		const auto &right_group = a.band < b.band ? b : a;
		double left_end = left_group.members.empty() ? 0.0 : words[left_group.members.front()].x1;
		for (size_t idx : left_group.members) {
			left_end = MaxValue<double>(left_end, words[idx].x1);
		}
		double right_start = right_group.members.empty() ? 0.0 : words[right_group.members.front()].x0;
		for (size_t idx : right_group.members) {
			right_start = MinValue<double>(right_start, words[idx].x0);
		}
		return right_start - left_end <= max_span_gap;
	};
	for (size_t i = 0; i < fragments.size(); i++) {
		if (consumed[i]) {
			continue;
		}
		bool merge = fragments[i].spanning;
		if (!merge && !fragments[i].rotated) {
			for (size_t j = 0; j < fragments.size(); j++) {
				if (fragments[j].spanning && overlaps(fragments[i], fragments[j])) {
					merge = true;
					break;
				}
			}
		}
		LineGroup group = fragments[i];
		consumed[i] = true;
		if (merge) {
			bool changed = true;
			while (changed) {
				changed = false;
				for (size_t j = 0; j < fragments.size(); j++) {
					if (consumed[j] || fragments[j].rotated || !overlaps(group, fragments[j]) ||
					    !connects(group, fragments[j])) {
						continue;
					}
					group.members.insert(group.members.end(), fragments[j].members.begin(), fragments[j].members.end());
					group.y0 = MinValue<double>(group.y0, fragments[j].y0);
					group.y1 = MaxValue<double>(group.y1, fragments[j].y1);
					consumed[j] = true;
					changed = true;
				}
			}
			group.spanning = false;
			for (size_t member : group.members) {
				if (bands[member] != group.band) {
					group.spanning = true;
					break;
				}
			}
		}
		groups.push_back(std::move(group));
	}
	std::vector<size_t> spanning_groups;
	for (size_t i = 0; i < groups.size(); i++) {
		if (groups[i].spanning) {
			spanning_groups.push_back(i);
		}
	}
	std::sort(spanning_groups.begin(), spanning_groups.end(),
	          [&](size_t a, size_t b) { return groups[a].y0 < groups[b].y0; });
	auto spanning_rank = [&](size_t group_index) {
		for (size_t rank = 0; rank < spanning_groups.size(); rank++) {
			if (spanning_groups[rank] == group_index) {
				return rank;
			}
		}
		return spanning_groups.size();
	};
	std::vector<size_t> group_order(groups.size());
	for (size_t i = 0; i < group_order.size(); i++) {
		group_order[i] = i;
	}
	std::sort(group_order.begin(), group_order.end(), [&](size_t a, size_t b) {
		// Turned text is its own flow — margin stamps, axis labels, a sideways table
		// header — read after the page's upright text. Within it, lines follow the
		// direction the page turns: a quarter turn's columns run right to left (1)
		// or left to right (3), and upside-down lines run bottom to top (2).
		// Within one column the order follows the reading key.
		if (groups[a].rotated != groups[b].rotated) {
			return !groups[a].rotated;
		}
		if (groups[a].rotated) {
			if (groups[a].band != groups[b].band) {
				return groups[a].band < groups[b].band;
			}
			const int ra = words[groups[a].members.front()].rotation;
			const int rb = words[groups[b].members.front()].rotation;
			if (ra != rb) {
				return ra < rb;
			}
			if (ra == 2) {
				if (groups[a].y0 != groups[b].y0) {
					return groups[a].y0 > groups[b].y0;
				}
				return groups[a].x1 > groups[b].x1;
			}
			if (groups[a].x0 != groups[b].x0) {
				return ra == 1 ? groups[a].x0 > groups[b].x0 : groups[a].x0 < groups[b].x0;
			}
			return ra == 1 ? groups[a].y0 < groups[b].y0 : groups[a].y1 > groups[b].y1;
		}
		auto section = [&](size_t group_index) {
			if (groups[group_index].spanning) {
				return spanning_rank(group_index);
			}
			size_t result = 0;
			for (size_t span : spanning_groups) {
				result += groups[span].y0 <= groups[group_index].y0;
			}
			return result;
		};
		const size_t section_a = section(a);
		const size_t section_b = section(b);
		if (section_a != section_b) {
			return section_a < section_b;
		}
		if (groups[a].spanning != groups[b].spanning) {
			return !groups[a].spanning;
		}
		if (!groups[a].spanning && groups[a].band != groups[b].band) {
			return groups[a].band < groups[b].band;
		}
		return groups[a].y0 < groups[b].y0;
	});
	for (const auto &group : groups) {
		if (!group.spanning || group.members.empty()) {
			continue;
		}
		int32_t band = bands[group.members.front()];
		for (size_t idx : group.members) {
			band = MinValue<int32_t>(band, bands[idx]);
		}
		for (size_t idx : group.members) {
			bands[idx] = band;
		}
	}
	int32_t line_no = 0;
	for (size_t group_index : group_order) {
		line_no++;
		for (size_t idx : groups[group_index].members) {
			line_of[idx] = line_no;
		}
		if (spanning_lines) {
			spanning_lines->push_back(groups[group_index].spanning);
		}
	}
	return line_of;
}

// Byte length of an end-of-line hyphen that the linked poppler's 'reading' text
// removes when the line continues. Before 26.05 that is '-' alone; from 26.05 it
// is also the soft hyphen and the characters its default
// EndOfLineHyphenMode::RemoveAll treats as hyphens (TextOutputDev isHyphenChar).
static size_t TrailingLineHyphenBytes(const string &line) {
#if POPPLER_VERSION_MAJOR > 26 || (POPPLER_VERSION_MAJOR == 26 && POPPLER_VERSION_MINOR >= 5)
	static const char *const HYPHENS[] = {"-", "\xC2\xAD", "\xE2\x80\x90", "\xEF\xB9\xA3", "\xEF\xBC\x8D"};
#else
	static const char *const HYPHENS[] = {"-"};
#endif
	for (const char *hyphen : HYPHENS) {
		if (StringUtil::EndsWith(line, hyphen)) {
			return strlen(hyphen);
		}
	}
	return 0;
}

// The page as text, one line per geometric line, columns in reading order.
// A line ending in a hyphen is joined to the next line of the same column with
// the hyphen dropped, as poppler does within a text flow; the last line of a
// column or of the page keeps its hyphen, as there. read_pdf_words is untouched.
static string LayoutPageText(const std::vector<LayoutWord> &words, double page_width, double page_height) {
	if (words.empty()) {
		return string();
	}
	std::vector<std::pair<double, double>> gutters;
	auto bands = LayoutColumnBands(words, page_width, page_height, &gutters);
	std::vector<bool> spanning;
	auto lines = LayoutLineIds(words, bands, gutters, &spanning);
	int32_t max_line = 0;
	for (int32_t l : lines) {
		max_line = MaxValue<int32_t>(max_line, l);
	}
	if (max_line <= 0) {
		return string();
	}
	std::vector<std::vector<size_t>> by_line(static_cast<size_t>(max_line));
	for (size_t i = 0; i < words.size(); i++) {
		if (lines[i] > 0) {
			by_line[static_cast<size_t>(lines[i] - 1)].push_back(i);
		}
	}
	string out;
	bool continues = false;
	for (size_t l = 0; l < by_line.size(); l++) {
		auto &idxs = by_line[l];
		std::sort(idxs.begin(), idxs.end(),
		          [&](size_t a, size_t b) { return LayoutReadingKey(words[a]) < LayoutReadingKey(words[b]); });
		if (!out.empty() && !continues) {
			out += "\n";
		}
		string line;
		for (size_t k = 0; k < idxs.size(); k++) {
			if (k > 0) {
				line += " ";
			}
			line += words[idxs[k]].text;
		}
		// Every line id has at least one word, so its band is that of any member;
		// spanning lines share one band and form their own flow.
		const bool same_flow = l + 1 < by_line.size() && !idxs.empty() && !by_line[l + 1].empty() &&
		                       spanning[l] == spanning[l + 1] && bands[idxs.front()] == bands[by_line[l + 1].front()] &&
		                       words[idxs.front()].rotation == words[by_line[l + 1].front()].rotation;
		const size_t hyphen = same_flow ? TrailingLineHyphenBytes(line) : 0;
		continues = hyphen > 0;
		line.resize(line.size() - hyphen);
		out += line;
	}
	return out;
}

// poppler text_list() -> the layout engine's word grain. Boxes that carry no
// glyphs are dropped so they cannot anchor a phantom line.
static std::vector<LayoutWord> LayoutWordsFromBoxes(const std::vector<MergedTextBox> &boxes) {
	std::vector<LayoutWord> words;
	words.reserve(boxes.size());
	for (const auto &b : boxes) {
		LayoutWord w;
		w.x0 = b.x0;
		w.y0 = b.y0;
		w.x1 = b.x1;
		w.y1 = b.y1;
		w.font_size = b.has_font ? b.font_size : 0.0;
		w.rotation = b.rotation;
		w.text = b.text;
		words.push_back(std::move(w));
	}
	return words;
}

// Geometry consumer for the qpdf-collected ruling segments — no qpdf here.
// Converts raw stroke segments on one page (0-based `page_index0`) into
// clustered vertical/horizontal rule positions in poppler text_list space
// (top-down y). qpdf reports segments in PDF user space (origin bottom-left);
// horizontal rules are flipped with y' = page_height - y so they share the word
// coordinate system. Segments below a minimum length (tick marks / fragments)
// are ignored, and rules within 1.5pt are merged. This is exactly the geometry
// the old inline ExtractRulingLines performed after the qpdf content parse.
static RulingLines RulesForPage(const std::vector<pdf_qpdf::RuledSegment> &segments, int page_index0) {
	RulingLines rules;
	int target_page = page_index0 + 1;
	std::vector<double> v_raw, h_raw;
	for (const auto &seg : segments) {
		if (seg.page != target_page) {
			continue;
		}
		double x0 = seg.x0, y0 = seg.y0, x1 = seg.x1, y1 = seg.y1;
		double dx = std::fabs(x1 - x0), dy = std::fabs(y1 - y0);
		double len = std::sqrt(dx * dx + dy * dy);
		if (len < 8.0) {
			continue; // ignore tick marks / short fragments
		}
		if (dx <= 1.5 || dx * 20 < dy) {
			// vertical — x unchanged
			v_raw.push_back(0.5 * (x0 + x1));
		} else if (dy <= 1.5 || dy * 20 < dx) {
			// horizontal — flip y into poppler text_list space
			double y_pdf = 0.5 * (y0 + y1);
			h_raw.push_back(seg.page_height - y_pdf);
		}
	}
	rules.v_rules = Cluster1D(std::move(v_raw), 1.5);
	rules.h_rules = Cluster1D(std::move(h_raw), 1.5);
	return rules;
}

struct ProvCell {
	double xMin = 0, xMax = 0, yMin = 0, yMax = 0;
	double baseline = 0;
	double font_size = 0;
	string text;
	size_t row = 0;
	size_t baseline_count = 0;
	size_t font_count = 0;
	bool starts_with_bullet = false;
};

static bool ElemIsListMarkerLine(const string &line_text);

// Dotted leaders are navigation typography, not repeated table cell content.
static bool HasDottedLeader(const string &text) {
	int run = 0;
	for (char c : text) {
		run = c == '.' ? run + 1 : 0;
		if (run >= 5) {
			return true;
		}
	}
	return false;
}

// Group words of one geometric row into provisional cells by small x-gaps.
static std::vector<ProvCell> GroupRowIntoCells(std::vector<PdfWord> row, double gap_tol, size_t row_idx) {
	std::vector<ProvCell> cells;
	if (row.empty()) {
		return cells;
	}
	std::sort(row.begin(), row.end(), [](const PdfWord &a, const PdfWord &b) { return a.xMin < b.xMin; });
	ProvCell cur;
	cur.xMin = row[0].xMin;
	cur.xMax = row[0].xMax;
	cur.yMin = row[0].yMin;
	cur.yMax = row[0].yMax;
	cur.baseline = row[0].yMax;
	cur.baseline_count = 1;
	if (row[0].font_size > 0) {
		cur.font_size = row[0].font_size;
		cur.font_count = 1;
	}
	cur.text = row[0].text;
	cur.row = row_idx;
	for (size_t i = 1; i < row.size(); ++i) {
		double gap = row[i].xMin - cur.xMax;
		if (gap <= gap_tol) {
			if (!cur.text.empty()) {
				cur.text.push_back(' ');
			}
			cur.text += row[i].text;
			cur.xMax = std::max(cur.xMax, row[i].xMax);
			cur.xMin = std::min(cur.xMin, row[i].xMin);
			cur.yMin = std::min(cur.yMin, row[i].yMin);
			cur.yMax = std::max(cur.yMax, row[i].yMax);
			cur.baseline = (cur.baseline * static_cast<double>(cur.baseline_count) + row[i].yMax) /
			               static_cast<double>(cur.baseline_count + 1);
			cur.baseline_count++;
			if (row[i].font_size > 0) {
				cur.font_size = (cur.font_size * static_cast<double>(cur.font_count) + row[i].font_size) /
				                static_cast<double>(cur.font_count + 1);
				cur.font_count++;
			}
		} else {
			cur.starts_with_bullet = ElemIsListMarkerLine(cur.text);
			cells.push_back(std::move(cur));
			cur = ProvCell {};
			cur.xMin = row[i].xMin;
			cur.xMax = row[i].xMax;
			cur.yMin = row[i].yMin;
			cur.yMax = row[i].yMax;
			cur.baseline = row[i].yMax;
			cur.baseline_count = 1;
			if (row[i].font_size > 0) {
				cur.font_size = row[i].font_size;
				cur.font_count = 1;
			}
			cur.text = row[i].text;
			cur.row = row_idx;
		}
	}
	cur.starts_with_bullet = ElemIsListMarkerLine(cur.text);
	cells.push_back(std::move(cur));
	return cells;
}

// Build a global column model from provisional cells by left- AND right-edge
// recurrence across rows. Returns sorted column center x positions.
static std::vector<double> DetectColumnsGlobal(const std::vector<std::vector<ProvCell>> &row_cells, double col_tol) {
	const size_t n_rows = row_cells.size();
	if (n_rows == 0) {
		return {};
	}

	// Vote for alignment positions (xMin left, xMax right) that recur across rows.
	// Key is quantized x; value is set of row indices that voted.
	std::map<long, std::set<size_t>> left_votes;
	std::map<long, std::set<size_t>> right_votes;
	auto quant = [&](double x) -> long {
		return static_cast<long>(std::llround(x / std::max(col_tol, 0.5)));
	};

	for (size_t r = 0; r < n_rows; ++r) {
		for (const auto &c : row_cells[r]) {
			left_votes[quant(c.xMin)].insert(r);
			right_votes[quant(c.xMax)].insert(r);
		}
	}

	int min_support = std::max(2, static_cast<int>(std::ceil(0.35 * static_cast<double>(n_rows))));

	// Collect supported edge positions (de-quantize to mean of raw edges near key)
	std::vector<double> supported_edges;
	auto collect = [&](const std::map<long, std::set<size_t>> &votes, bool is_left) {
		for (const auto &kv : votes) {
			if (static_cast<int>(kv.second.size()) < min_support) {
				continue;
			}
			// average the actual edges for cells that voted this bucket
			std::vector<double> xs;
			for (size_t r : kv.second) {
				for (const auto &c : row_cells[r]) {
					long q = is_left ? quant(c.xMin) : quant(c.xMax);
					if (q == kv.first) {
						xs.push_back(is_left ? c.xMin : c.xMax);
					}
				}
			}
			if (!xs.empty()) {
				supported_edges.push_back(Median(xs));
			}
		}
	};
	collect(left_votes, true);
	collect(right_votes, false);

	// Also always include cell midpoints that co-occur in many rows (center-aligned)
	std::map<long, std::set<size_t>> mid_votes;
	for (size_t r = 0; r < n_rows; ++r) {
		for (const auto &c : row_cells[r]) {
			mid_votes[quant(0.5 * (c.xMin + c.xMax))].insert(r);
		}
	}
	for (const auto &kv : mid_votes) {
		if (static_cast<int>(kv.second.size()) < min_support) {
			continue;
		}
		std::vector<double> xs;
		for (size_t r : kv.second) {
			for (const auto &c : row_cells[r]) {
				double mid = 0.5 * (c.xMin + c.xMax);
				if (quant(mid) == kv.first) {
					xs.push_back(mid);
				}
			}
		}
		if (!xs.empty()) {
			supported_edges.push_back(Median(xs));
		}
	}

	if (supported_edges.empty()) {
		// Fallback: use modal per-row cell midpoints from rows with modal cell count
		std::map<int, int> count_hist;
		for (const auto &rc : row_cells) {
			count_hist[static_cast<int>(rc.size())]++;
		}
		int modal_n = 0, modal_c = 0;
		for (const auto &kv : count_hist) {
			if (kv.second > modal_c && kv.first >= 2) {
				modal_c = kv.second;
				modal_n = kv.first;
			}
		}
		if (modal_n < 2) {
			return {};
		}
		std::vector<std::vector<double>> col_mids(static_cast<size_t>(modal_n));
		for (const auto &rc : row_cells) {
			if (static_cast<int>(rc.size()) != modal_n) {
				continue;
			}
			for (int i = 0; i < modal_n; ++i) {
				col_mids[static_cast<size_t>(i)].push_back(
				    0.5 * (rc[static_cast<size_t>(i)].xMin + rc[static_cast<size_t>(i)].xMax));
			}
		}
		std::vector<double> cols;
		for (auto &m : col_mids) {
			if (!m.empty()) {
				cols.push_back(Median(m));
			}
		}
		return cols;
	}

	// Cluster supported edges into column anchors. Edges that are close belong
	// to the same column (left+right of a narrow column, or left-only/right-only).
	// Then derive one center per column from provisional cells matching that anchor.
	auto edge_clusters = Cluster1D(supported_edges, col_tol * 1.5);

	// Assign each provisional cell to nearest edge-cluster by min(|xMin-e|,|xMax-e|,|mid-e|).
	// Columns are the clusters that receive cells from ≥ min_support rows.
	std::vector<std::set<size_t>> cluster_rows(edge_clusters.size());
	std::vector<std::vector<double>> cluster_mids(edge_clusters.size());
	for (size_t r = 0; r < n_rows; ++r) {
		// Greedy L→R assignment so two cells in one row don't share a column.
		std::vector<bool> used(edge_clusters.size(), false);
		std::vector<ProvCell> cells = row_cells[r];
		std::sort(cells.begin(), cells.end(), [](const ProvCell &a, const ProvCell &b) { return a.xMin < b.xMin; });
		for (const auto &c : cells) {
			double mid = 0.5 * (c.xMin + c.xMax);
			size_t best = edge_clusters.size();
			double best_d = 1e300;
			for (size_t k = 0; k < edge_clusters.size(); ++k) {
				if (used[k]) {
					continue;
				}
				double e = edge_clusters[k];
				double d = std::min({std::fabs(c.xMin - e), std::fabs(c.xMax - e), std::fabs(mid - e)});
				// Prefer columns to the right as we scan L→R only when distances tie-ish
				if (d < best_d - 1e-6 ||
				    (std::fabs(d - best_d) < 1e-6 && (best == edge_clusters.size() || e > edge_clusters[best]))) {
					// actually prefer smaller e for L→R stability
					if (d < best_d) {
						best_d = d;
						best = k;
					}
				}
			}
			// Accept only if reasonably close (wide numeric columns: right edge may be far from left)
			double width = std::max(c.xMax - c.xMin, col_tol);
			if (best < edge_clusters.size() && best_d <= std::max(col_tol * 2.5, width * 0.6)) {
				used[best] = true;
				cluster_rows[best].insert(r);
				cluster_mids[best].push_back(mid);
			}
		}
	}

	std::vector<double> cols;
	for (size_t k = 0; k < edge_clusters.size(); ++k) {
		if (static_cast<int>(cluster_rows[k].size()) >= min_support && !cluster_mids[k].empty()) {
			cols.push_back(Median(cluster_mids[k]));
		}
	}
	std::sort(cols.begin(), cols.end());
	// Final merge of columns that ended up nearly identical
	return Cluster1D(cols, col_tol);
}

// Assign a provisional cell to a global column by left/right/center alignment.
static size_t AssignCellToColumn(const ProvCell &c, const std::vector<double> &col_centers, double col_tol) {
	double mid = 0.5 * (c.xMin + c.xMax);
	size_t best = 0;
	double best_score = 1e300;
	for (size_t k = 0; k < col_centers.size(); ++k) {
		double center = col_centers[k];
		// score: best of left-align, right-align, center-align distance
		double d = std::min({std::fabs(c.xMin - center), std::fabs(c.xMax - center), std::fabs(mid - center)});
		// Also score by how well the cell "covers" the column center
		if (c.xMin - col_tol <= center && center <= c.xMax + col_tol) {
			d = std::min(d, 0.25 * std::fabs(mid - center));
		}
		if (d < best_score) {
			best_score = d;
			best = k;
		}
	}
	return best;
}

static void MergeContinuationCells(std::vector<std::vector<ProvCell>> &grid, bool allow_dense_continuation = false) {
	if (grid.size() < 2) {
		return;
	}
	std::vector<std::vector<ProvCell>> out;
	out.reserve(grid.size());
	out.push_back(grid[0]);
	for (size_t i = 1; i < grid.size(); ++i) {
		const auto &prev = out.back();
		const auto &cur = grid[i];
		if (prev.size() != cur.size() || cur.empty()) {
			out.push_back(cur);
			continue;
		}
		int filled_cur = 0, filled_prev = 0;
		int shared_nonempty = 0;
		int only_cur = 0;
		for (size_t c = 0; c < cur.size(); ++c) {
			bool pc = !prev[c].text.empty();
			bool cc = !cur[c].text.empty();
			filled_prev += pc;
			filled_cur += cc;
			shared_nonempty += pc && cc;
			only_cur += !pc && cc;
		}
		bool sparse_enough =
		    allow_dense_continuation ? filled_cur < filled_prev : filled_cur <= std::max(1, filled_prev / 2);
		bool is_cont = filled_cur > 0 && filled_cur < filled_prev && shared_nonempty >= filled_cur && only_cur == 0 &&
		               sparse_enough;
		if (!is_cont) {
			out.push_back(cur);
			continue;
		}
		for (size_t c = 0; c < cur.size(); ++c) {
			if (cur[c].text.empty()) {
				continue;
			}
			if (!out.back()[c].text.empty()) {
				out.back()[c].text.push_back(' ');
			}
			out.back()[c].text += cur[c].text;
			out.back()[c].xMin = std::min(out.back()[c].xMin, cur[c].xMin);
			out.back()[c].xMax = std::max(out.back()[c].xMax, cur[c].xMax);
			out.back()[c].yMin = std::min(out.back()[c].yMin, cur[c].yMin);
			out.back()[c].yMax = std::max(out.back()[c].yMax, cur[c].yMax);
			out.back()[c].starts_with_bullet = out.back()[c].starts_with_bullet || cur[c].starts_with_bullet;
		}
	}
	grid = std::move(out);
}

// A stream table repeats geometry and typography across rows; cards repeat those
// properties only inside each independent stack, so their assembled rows diverge.
static bool PassesTabularGate(const std::vector<std::vector<string>> &grid,
                              const std::vector<std::vector<ProvCell>> *evidence, double edge_tol, bool lattice) {
	if (grid.size() < 3) {
		return false;
	}
	if (grid.front().size() < 2) {
		return false;
	}
	std::vector<int> filled_per_row;
	filled_per_row.reserve(grid.size());
	int total_filled = 0;
	for (const auto &row : grid) {
		int filled = 0;
		for (const auto &cell : row) {
			if (!cell.empty()) {
				filled++;
			}
		}
		filled_per_row.push_back(filled);
		total_filled += filled;
	}
	int modal_filled = 0;
	int modal_count = 0;
	for (size_t i = 0; i < filled_per_row.size(); ++i) {
		int c = 0;
		for (size_t j = 0; j < filled_per_row.size(); ++j) {
			if (filled_per_row[j] == filled_per_row[i]) {
				c++;
			}
		}
		if (c > modal_count) {
			modal_count = c;
			modal_filled = filled_per_row[i];
		}
	}
	// Near-modal: rows whose filled count is within 1 of modal (spanning/merged cells)
	int near_modal = 0;
	for (int f : filled_per_row) {
		if (std::abs(f - modal_filled) <= 1 && f >= 2) {
			near_modal++;
		}
	}
	double modal_fraction = static_cast<double>(modal_count) / static_cast<double>(grid.size());
	double near_fraction = static_cast<double>(near_modal) / static_cast<double>(grid.size());
	double density = static_cast<double>(total_filled) / static_cast<double>(grid.size() * grid.front().size());

	if (lattice) {
		// Rules already prove structure; only reject nearly empty grids.
		return modal_filled >= 1 && density >= 0.15 && grid.size() >= 2;
	}
	if (!evidence || evidence->size() != grid.size() || modal_filled < 2) {
		return false;
	}
	// Real tables keep a stable number of populated cells, with only a minority
	// of rows needing the one-cell tolerance for sparse continuations.
	if (density < 0.25) {
		return false;
	}

	std::vector<double> cell_heights;
	std::vector<double> font_sizes;
	for (const auto &row : *evidence) {
		for (const auto &cell : row) {
			if (cell.text.empty()) {
				continue;
			}
			cell_heights.push_back(cell.yMax - cell.yMin);
			if (cell.font_count > 0) {
				font_sizes.push_back(cell.font_size);
			}
			if (cell.starts_with_bullet || HasDottedLeader(cell.text)) {
				return false;
			}
		}
	}
	// 0.35 of the type size covers Poppler baseline jitter while separating card pitches.
	const double baseline_tol = std::max(2.0, 0.35 * (font_sizes.empty() ? Median(cell_heights) : Median(font_sizes)));
	int baseline_rows = 0;
	int baseline_matches = 0;
	for (const auto &row : *evidence) {
		std::vector<double> baselines;
		for (const auto &cell : row) {
			if (!cell.text.empty()) {
				baselines.push_back(cell.baseline);
			}
		}
		if (baselines.size() < 2) {
			continue;
		}
		baseline_rows++;
		if (*std::max_element(baselines.begin(), baselines.end()) -
		        *std::min_element(baselines.begin(), baselines.end()) <=
		    baseline_tol) {
			baseline_matches++;
		}
	}
	// Three rows and 75% agreement distinguish a repeated table baseline from coincidental overlaps.
	bool baseline_bad = baseline_rows < 3 || baseline_matches * 4 < baseline_rows * 3;

	// At least three rows must support a repeated left or right edge for each
	// column; this excludes accidental columns assembled from unrelated blocks.
	// 40% support keeps sparse month columns while requiring repeated geometry in ordinary tables.
	const int min_edge_support = std::max(2, static_cast<int>(std::ceil(0.4 * grid.size())));
	int recurring_columns = 0;
	int center_recurring_columns = 0;
	for (size_t c = 0; c < grid.front().size(); ++c) {
		std::vector<double> left_edges, right_edges, centers;
		for (const auto &row : *evidence) {
			if (!row[c].text.empty()) {
				left_edges.push_back(row[c].xMin);
				right_edges.push_back(row[c].xMax);
				centers.push_back(0.5 * (row[c].xMin + row[c].xMax));
			}
		}
		if (static_cast<int>(left_edges.size()) < min_edge_support) {
			continue;
		}
		auto recurring = [&](const std::vector<double> &edges) {
			double anchor = Median(edges);
			int matches = 0;
			for (double edge : edges) {
				matches += std::fabs(edge - anchor) <= edge_tol;
			}
			// 70% recurrence tolerates a wrapped or sparse cell without accepting random edges.
			return matches >= static_cast<int>(std::ceil(0.7 * static_cast<double>(edges.size())));
		};
		bool left_recurring = recurring(left_edges);
		bool right_recurring = recurring(right_edges);
		bool center_recurring = recurring(centers);
		if (left_recurring || right_recurring || center_recurring) {
			recurring_columns++;
		}
		center_recurring_columns += center_recurring;
	}
	// A majority of recurring columns is enough when one column is a spanning label.
	if (recurring_columns < std::max(2, static_cast<int>(std::ceil(0.6 * grid.front().size()))) &&
	    center_recurring_columns < std::max(2, static_cast<int>(std::ceil(0.4 * grid.front().size())))) {
		return false;
	}
	// Centered month cells need only two stable lanes because adjacent prose occupies one lane.
	bool centered_grid =
	    center_recurring_columns >= std::max(2, static_cast<int>(std::ceil(0.4 * grid.front().size())));
	if (baseline_bad && !centered_grid) {
		return false;
	}
	// 60% exact or 80% near-modal rows reject irregular assembled stacks.
	if (!centered_grid && modal_fraction < 0.6 && near_fraction < 0.8) {
		return false;
	}

	// A header may differ from the body by row, but cells in one row should
	// share a type size; 14pt card headings beside 10pt bullets must fail.
	int font_rows = 0;
	int uniform_font_rows = 0;
	for (const auto &row : *evidence) {
		std::vector<double> row_fonts;
		for (const auto &cell : row) {
			if (!cell.text.empty() && cell.font_count > 0) {
				row_fonts.push_back(cell.font_size);
			}
		}
		if (row_fonts.size() < 2) {
			continue;
		}
		font_rows++;
		double min_font = *std::min_element(row_fonts.begin(), row_fonts.end());
		double max_font = *std::max_element(row_fonts.begin(), row_fonts.end());
		uniform_font_rows += min_font > 0 && max_font / min_font <= 1.2;
	}
	// 20% size spread and 75% row agreement separate 14pt card headings from 10pt bullets.
	if (font_rows > 0 && uniform_font_rows * 4 < font_rows * 3 && !centered_grid) {
		return false;
	}
	return true;
}

// Lattice reconstruction: rules define row/column bands.
static std::vector<std::vector<string>> ReconstructLatticeGrid(const std::vector<PdfWord> &page_words,
                                                               const RulingLines &rules) {
	std::vector<std::vector<string>> grid;
	if (!rules.Usable() || page_words.empty()) {
		return grid;
	}
	// Bands between consecutive rules. n rules => n-1 bands.
	const size_t ncols = rules.v_rules.size() - 1;
	const size_t nrows = rules.h_rules.size() - 1;
	if (ncols < 2 || nrows < 2) {
		return grid;
	}

	// h_rules are in poppler text_list space (top-down y, sorted ascending):
	// band 0 is the topmost row band.
	std::vector<std::vector<string>> bands(nrows, std::vector<string>(ncols));
	std::vector<std::vector<std::vector<PdfWord>>> band_words(nrows, std::vector<std::vector<PdfWord>>(ncols));

	auto col_of = [&](double x) -> int {
		for (size_t i = 0; i + 1 < rules.v_rules.size(); ++i) {
			if (x >= rules.v_rules[i] - 0.5 && x < rules.v_rules[i + 1] + 0.5) {
				return static_cast<int>(i);
			}
		}
		return -1;
	};
	auto row_of = [&](double y) -> int {
		for (size_t i = 0; i + 1 < rules.h_rules.size(); ++i) {
			if (y >= rules.h_rules[i] - 0.5 && y < rules.h_rules[i + 1] + 0.5) {
				return static_cast<int>(i);
			}
		}
		return -1;
	};

	for (const auto &w : page_words) {
		double my = 0.5 * (w.yMin + w.yMax);
		int r = row_of(my);
		if (r < 0)
			continue; // A title outside the ruled rows is not table content.
		// Decorative strokes can supply apparent column boundaries through a
		// paragraph. A real separator must not cut through a word's glyph box.
		for (size_t i = 1; i + 1 < rules.v_rules.size(); ++i) {
			if (w.xMin < rules.v_rules[i] - 1.0 && w.xMax > rules.v_rules[i] + 1.0) {
				return {};
			}
		}
		double mx = 0.5 * (w.xMin + w.xMax);
		int c = col_of(mx);
		if (c < 0) {
			continue;
		}
		band_words[static_cast<size_t>(r)][static_cast<size_t>(c)].push_back(w);
	}

	for (size_t r = 0; r < nrows; ++r) {
		for (size_t c = 0; c < ncols; ++c) {
			auto &ws = band_words[r][c];
			if (ws.empty()) {
				continue;
			}
			// reading order within cell: top-to-bottom, then left-to-right
			std::sort(ws.begin(), ws.end(), [](const PdfWord &a, const PdfWord &b) {
				if (std::fabs(a.yMin - b.yMin) > 1.0) {
					return a.yMin < b.yMin; // smaller y first (top-down)
				}
				return a.xMin < b.xMin;
			});
			string cell;
			for (auto &w : ws) {
				if (!cell.empty()) {
					cell.push_back(' ');
				}
				cell += w.text;
			}
			bands[r][c] = std::move(cell);
		}
	}

	// Emit top-to-bottom (band 0 = top)
	for (size_t ri = 0; ri < nrows; ++ri) {
		bool any = false;
		for (const auto &cell : bands[ri]) {
			if (!cell.empty()) {
				any = true;
				break;
			}
		}
		if (any) {
			grid.push_back(bands[ri]);
		}
	}
	return grid;
}

// Reconstruct one whitespace-region grid from already clustered provisional cells.
static std::vector<std::vector<string>> ReconstructWhitespaceGrid(const std::vector<std::vector<ProvCell>> &row_cells,
                                                                  double col_tol, bool allow_dense_continuation = false,
                                                                  bool force = false) {
	std::vector<std::vector<string>> grid;
	if (row_cells.empty()) {
		return grid;
	}

	std::vector<double> col_centers = DetectColumnsGlobal(row_cells, col_tol);
	if (col_centers.size() < 2) {
		return grid;
	}

	const size_t ncols = col_centers.size();
	std::vector<std::vector<ProvCell>> cell_grid;
	cell_grid.reserve(row_cells.size());
	for (const auto &source_cells : row_cells) {
		std::vector<ProvCell> cells = source_cells;
		std::vector<ProvCell> line(ncols);
		// Assign L→R so same-row cells never collide on one column when possible
		std::sort(cells.begin(), cells.end(), [](const ProvCell &a, const ProvCell &b) { return a.xMin < b.xMin; });
		std::vector<bool> used(ncols, false);
		for (auto &c : cells) {
			size_t best = 0;
			double best_score = 1e300;
			for (size_t k = 0; k < ncols; ++k) {
				if (used[k]) {
					continue;
				}
				// reuse AssignCellToColumn logic inline with used mask
				double mid = 0.5 * (c.xMin + c.xMax);
				double center = col_centers[k];
				double d = std::min({std::fabs(c.xMin - center), std::fabs(c.xMax - center), std::fabs(mid - center)});
				if (c.xMin - col_tol <= center && center <= c.xMax + col_tol) {
					d = std::min(d, 0.25 * std::fabs(mid - center));
				}
				if (d < best_score) {
					best_score = d;
					best = k;
				}
			}
			// If all columns used, fall back to absolute best including collisions
			if (used[best] || best_score > col_tol * 8) {
				best = AssignCellToColumn(c, col_centers, col_tol);
			}
			used[best] = true;
			if (!line[best].text.empty()) {
				line[best].text.push_back(' ');
				line[best].text += c.text;
				line[best].xMin = std::min(line[best].xMin, c.xMin);
				line[best].xMax = std::max(line[best].xMax, c.xMax);
				line[best].yMin = std::min(line[best].yMin, c.yMin);
				line[best].yMax = std::max(line[best].yMax, c.yMax);
				line[best].starts_with_bullet = line[best].starts_with_bullet || c.starts_with_bullet;
			} else {
				line[best] = c;
			}
		}
		cell_grid.push_back(std::move(line));
	}

	MergeContinuationCells(cell_grid, allow_dense_continuation);
	for (const auto &cells : cell_grid) {
		std::vector<string> line;
		line.reserve(cells.size());
		for (const auto &cell : cells) {
			line.push_back(cell.text);
		}
		grid.push_back(std::move(line));
	}
	if (!force && !PassesTabularGate(grid, &cell_grid, col_tol * 1.5, /*lattice=*/false)) {
		grid.clear();
	}
	return grid;
}

// Reconstruct one page's words into a grid of text cells. Returns an empty grid
// for non-tabular pages (prose, single column/row, irregular cell counts).
// When `rules` is non-null and usable, lattice separators are authoritative.
static std::vector<std::vector<string>> ReconstructPageGrid(std::vector<PdfWord> page_words,
                                                            const RulingLines *rules = nullptr,
                                                            bool allow_dense_continuation = false, bool force = false) {
	std::vector<std::vector<string>> grid;
	if (page_words.size() < 2) {
		return grid;
	}

	// --- lattice path ---
	if (rules && rules->Usable()) {
		grid = ReconstructLatticeGrid(page_words, *rules);
		// A horizontal rule defines a row boundary, including sparse rows.
		if (!PassesTabularGate(grid, nullptr, 0.0, /*lattice=*/true)) {
			grid.clear();
		}
		if (!grid.empty()) {
			return grid;
		}
		// fall through to whitespace if lattice produced nothing usable
	}

	// --- median line height / char width ---
	std::vector<double> heights;
	std::vector<double> widths;
	heights.reserve(page_words.size());
	for (const auto &w : page_words) {
		double h = w.yMax - w.yMin;
		if (h > 0) {
			heights.push_back(h);
		}
		double ww = w.xMax - w.xMin;
		size_t len = Utf8CodepointCount(w.text);
		if (ww > 0 && len > 0) {
			widths.push_back(ww / static_cast<double>(len));
		}
	}
	double med_h = Median(heights);
	if (med_h <= 0) {
		med_h = 10.0;
	}
	double char_w = Median(widths);
	if (char_w <= 0) {
		char_w = med_h * 0.5;
	}
	double row_tol = med_h * 0.5;
	double col_tol = char_w * 1.5;
	double cell_gap_tol = char_w * 1.8; // words closer than this share a cell

	// --- cluster into rows by yMin ---
	std::sort(page_words.begin(), page_words.end(), [](const PdfWord &a, const PdfWord &b) { return a.yMin < b.yMin; });

	std::vector<std::vector<PdfWord>> rows;
	{
		std::vector<PdfWord> cur;
		double row_anchor = page_words.front().yMin;
		for (auto &w : page_words) {
			if (cur.empty()) {
				cur.push_back(w);
				row_anchor = w.yMin;
			} else if (std::fabs(w.yMin - row_anchor) <= row_tol) {
				cur.push_back(w);
			} else {
				rows.push_back(cur);
				cur.clear();
				cur.push_back(w);
				row_anchor = w.yMin;
			}
		}
		if (!cur.empty()) {
			rows.push_back(cur);
		}
	}

	if (rows.size() < 2) {
		return grid;
	}

	// poppler-cpp text_list bboxes use a top-down y axis on the pages we see
	// (smaller yMin = higher on the page), so ascending yMin is reading order.

	// --- provisional cells per row ---
	std::vector<std::vector<ProvCell>> row_cells;
	row_cells.reserve(rows.size());
	for (size_t r = 0; r < rows.size(); ++r) {
		row_cells.push_back(GroupRowIntoCells(std::move(rows[r]), cell_gap_tol, r));
	}

	return ReconstructWhitespaceGrid(row_cells, col_tol, allow_dense_continuation, force);
}

static bool IsTabularRow(const std::vector<ProvCell> &row, double clear_gap_tol) {
	if (row.size() < 2) {
		return false;
	}
	double largest_gap = 0.0;
	for (size_t c = 1; c < row.size(); ++c) {
		largest_gap = std::max(largest_gap, row[c].xMin - row[c - 1].xMax);
	}
	return largest_gap >= clear_gap_tol;
}

static bool IsTableContinuationRow(const std::vector<ProvCell> &row, const std::vector<std::vector<ProvCell>> &rows,
                                   size_t region_start, size_t row_idx, double col_tol, double clear_gap_tol) {
	if (row.empty() || IsTabularRow(row, clear_gap_tol) || row_idx == region_start) {
		return false;
	}
	const auto &cell = row.front();
	bool matches_nonfirst_column = false;
	size_t tabular_rows = 0;
	for (size_t r = region_start; r < row_idx; ++r) {
		if (!IsTabularRow(rows[r], clear_gap_tol)) {
			continue;
		}
		tabular_rows++;
		if (tabular_rows < 2) {
			continue;
		}
		for (size_t c = 1; c < rows[r].size(); ++c) {
			const auto &table_cell = rows[r][c];
			if (std::fabs(cell.xMin - table_cell.xMin) <= col_tol * 2.0) {
				matches_nonfirst_column = true;
				break;
			}
		}
		if (matches_nonfirst_column) {
			break;
		}
	}
	if (matches_nonfirst_column) {
		return true;
	}
	// A sparse line between two full rows can wrap the first column as well.
	return row_idx + 1 < rows.size() && IsTabularRow(rows[row_idx - 1], clear_gap_tol) &&
	       IsTabularRow(rows[row_idx + 1], clear_gap_tol);
}

// Find independent whitespace tables on a page. Ruled pages stay on the
// existing lattice path; only the borderless path is segmented here.
static std::vector<std::vector<std::vector<string>>>
ReconstructTableGrids(std::vector<PdfWord> page_words, const RulingLines *rules = nullptr, bool force = false) {
	std::vector<std::vector<std::vector<string>>> grids;
	if (rules && rules->Usable()) {
		auto grid = ReconstructPageGrid(page_words, rules, false, force);
		if (!grid.empty()) {
			grids.push_back(std::move(grid));
			return grids;
		}
	}
	if (page_words.size() < 2) {
		return grids;
	}

	std::vector<double> heights;
	std::vector<double> widths;
	heights.reserve(page_words.size());
	widths.reserve(page_words.size());
	for (const auto &w : page_words) {
		double h = w.yMax - w.yMin;
		if (h > 0) {
			heights.push_back(h);
		}
		double ww = w.xMax - w.xMin;
		size_t len = Utf8CodepointCount(w.text);
		if (ww > 0 && len > 0) {
			widths.push_back(ww / static_cast<double>(len));
		}
	}
	double med_h = Median(heights);
	if (med_h <= 0) {
		med_h = 10.0;
	}
	double char_w = Median(widths);
	if (char_w <= 0) {
		char_w = med_h * 0.5;
	}
	double row_tol = med_h * 0.5;
	double col_tol = char_w * 1.5;
	double cell_gap_tol = char_w * 1.8;
	double clear_gap_tol = std::max(10.0, cell_gap_tol * 1.5);

	std::sort(page_words.begin(), page_words.end(), [](const PdfWord &a, const PdfWord &b) { return a.yMin < b.yMin; });
	std::vector<std::vector<PdfWord>> word_rows;
	std::vector<PdfWord> current;
	double row_anchor = page_words.front().yMin;
	for (auto &w : page_words) {
		if (current.empty()) {
			current.push_back(w);
			row_anchor = w.yMin;
		} else if (std::fabs(w.yMin - row_anchor) <= row_tol) {
			current.push_back(w);
		} else {
			word_rows.push_back(std::move(current));
			current.clear();
			current.push_back(w);
			row_anchor = w.yMin;
		}
	}
	if (!current.empty()) {
		word_rows.push_back(std::move(current));
	}

	std::vector<std::vector<ProvCell>> row_cells;
	row_cells.reserve(word_rows.size());
	for (size_t r = 0; r < word_rows.size(); ++r) {
		row_cells.push_back(GroupRowIntoCells(word_rows[r], cell_gap_tol, r));
	}

	for (size_t start = 0; start < row_cells.size();) {
		if (!IsTabularRow(row_cells[start], clear_gap_tol)) {
			start++;
			continue;
		}
		// A section heading can have a large gap but is narrower than the table
		// header immediately below it; do not let it seed the table region.
		if (start + 1 < row_cells.size() && row_cells[start + 1].size() >= row_cells[start].size() + 2) {
			start++;
			continue;
		}
		size_t end = start + 1;
		while (end < row_cells.size()) {
			if (IsTabularRow(row_cells[end], clear_gap_tol) ||
			    IsTableContinuationRow(row_cells[end], row_cells, start, end, col_tol, clear_gap_tol)) {
				end++;
				continue;
			}
			break;
		}
		if (end - start >= 3) {
			std::vector<PdfWord> region_words;
			for (size_t r = start; r < end; ++r) {
				region_words.insert(region_words.end(), word_rows[r].begin(), word_rows[r].end());
			}
			auto grid = ReconstructPageGrid(std::move(region_words), nullptr, true, force);
			if (!grid.empty()) {
				grids.push_back(std::move(grid));
			}
		}
		start = end;
	}
	// A page whose whole layout is one table (a calendar month) has no prose to
	// separate it from, so region segmentation can miss it; keep the whole-page
	// reading as a floor so segmentation only ever adds tables.
	if (grids.empty()) {
		auto grid = ReconstructPageGrid(std::move(page_words), nullptr, false, force);
		if (!grid.empty()) {
			grids.push_back(std::move(grid));
		}
	}
	return grids;
}

//===--------------------------------------------------------------------===//
// OCR bridge — poppler render (this TU) + tesseract/leptonica (ocr_ops TU)
//===--------------------------------------------------------------------===//

static pdf_ocr::ImageFormat PopplerFormatToOcr(poppler::image::format_enum fmt) {
	if (fmt == poppler::image::format_rgb24) {
		return pdf_ocr::ImageFormat::RGB24;
	}
	return pdf_ocr::ImageFormat::ARGB32;
}

//===--------------------------------------------------------------------===//
// Apply the same allowed-path policy used by DuckDB's filesystem before
// entering native libraries that open local paths themselves.
static void PdfCheckAccess(ClientContext &context, const string &path, FileType type = FileType::FILE_TYPE_REGULAR) {
	ClientContextFileOpener opener(context);
	if (!DBConfig::GetConfig(context).CanAccessFile(path, type, &opener)) {
		throw PermissionException("PDF operation cannot access path '%s' under the current external access policy",
		                          path);
	}
}
static void PdfCheckProcessAccess(ClientContext &context) {
	if (!Settings::Get<EnableExternalAccessSetting>(DBConfig::GetConfig(context)))
		throw PermissionException("PDF process and plugin execution requires enable_external_access");
}
static void PdfCheckPairArgs(ClientContext &context, DataChunk &args) {
	for (idx_t row = 0; row < args.size(); ++row) {
		auto input = args.GetValue(0, row), output = args.GetValue(1, row);
		if (!input.IsNull() && !output.IsNull()) {
			PdfCheckAccess(context, StringValue::Get(input));
			PdfCheckAccess(context, StringValue::Get(output));
		}
	}
}

// Common options bag (shared by read_pdf / read_pdf_words)
//===--------------------------------------------------------------------===//
// 0.5 was selected to reject a layer that shares fewer than half its meaningful
// tokens with OCR, while tolerating ordinary OCR tokenization differences.
static constexpr double DEFAULT_OCR_LAYER_AGREEMENT = 0.5;

struct PdfOptions {
	bool force_ocr = false;
	bool auto_ocr = true;
	string ocr_language = "eng";
	int32_t ocr_dpi = 300;
	vector<int32_t> ocr_dpis;
	bool ocr_dpi_was_list = false;
	bool ocr_verify_layer = false;
	double ocr_layer_agreement = DEFAULT_OCR_LAYER_AGREEMENT;
	double ocr_smooth = 0.0;    // tenths of a pixel at 300 DPI; 0 disables descreening
	int32_t ocr_psm = 3;        // PSM_AUTO
	int32_t ocr_oem = 3;        // OEM_DEFAULT
	bool ocr_preprocess = true; // leptonica grayscale/deskew/binarize/despeckle before OCR
	bool ocr_retry = true;      // re-render low-confidence sub-400dpi pages at 2x and keep the better result
	string tessdata_dir;        // optional: directory containing <lang>.traineddata
	// Tess SetVariable map (post-Init) + optional ReadConfigFile path — shared by
	// read_pdf* and tesseract_ocr (see ocr_ops Options::vars / ::config).
	vector<pair<string, string>> ocr_vars;
	string ocr_config;
	string layout = "auto"; // geometry engine; see ValidateLayout for the alternatives
	bool parse_tables = false;
	bool force_tables = false;
	string password;
	int32_t first_page = 1;
	int32_t last_page = -1; // -1 => through end
	// Folder-scan fault isolation: when a glob matches many files, skip the ones
	// that cannot be opened (corrupt / not-a-PDF / encrypted-without-password /
	// truncated) instead of aborting the whole query on the first bad file.
	// Default false preserves the strict "one bad file throws" contract. Skipped
	// files are recoverable in SQL: glob(pattern) EXCEPT SELECT DISTINCT filename.
	bool ignore_errors = false;
	// OCR backend: "tesseract" (linked default) or "external" (plugin C ABI or
	// SQL pdf_page_images → llm pipeline). See ocr_ops.hpp.
	string ocr_backend = "tesseract";
	string ocr_plugin;   // path to shared lib for external backend
	string ocr_endpoint; // reserved; documented handoff only (no shell/HTTP here)
};

// MAP(VARCHAR,VARCHAR) → ordered (key,value) pairs for Tess SetVariable.
static void ParseStringMapValue(const Value &v, vector<pair<string, string>> &out, const char *param_name) {
	if (v.IsNull()) {
		return;
	}
	if (v.type().id() != LogicalTypeId::MAP) {
		throw InvalidInputException("%s must be MAP(VARCHAR, VARCHAR)", param_name);
	}
	for (auto &entry : MapValue::GetChildren(v)) {
		auto &kv = StructValue::GetChildren(entry);
		if (kv.size() < 2 || kv[0].IsNull()) {
			continue;
		}
		string key = StringValue::Get(kv[0]);
		string val = kv[1].IsNull() ? string() : kv[1].ToString();
		out.emplace_back(std::move(key), std::move(val));
	}
}

// pdf_ocr::Options::vars uses std::string pairs (isolation TU); duckdb::string
// is not always the same reference type — copy through std::string.
static void ParseStringMapValueStd(const Value &v, std::vector<std::pair<std::string, std::string>> &out,
                                   const char *param_name) {
	vector<pair<string, string>> tmp;
	ParseStringMapValue(v, tmp, param_name);
	out.clear();
	out.reserve(tmp.size());
	for (auto &p : tmp) {
		out.emplace_back(std::string(p.first), std::string(p.second));
	}
}

static pdf_ocr::Options MakeOcrOptions(const PdfOptions &po, bool best_effort) {
	pdf_ocr::Options o;
	o.language = po.ocr_language;
	o.dpi = po.ocr_dpi;
	o.smooth = po.ocr_smooth;
	o.psm = po.ocr_psm;
	o.oem = po.ocr_oem;
	o.tessdata_dir = po.tessdata_dir;
	o.preprocess = po.ocr_preprocess;
	o.best_effort = best_effort;
	o.backend = pdf_ocr::BackendFromString(po.ocr_backend, "read_pdf");
	o.external_plugin = po.ocr_plugin;
	o.external_endpoint = po.ocr_endpoint;
	o.vars = po.ocr_vars;
	o.config = po.ocr_config;
	return o;
}

// Render a poppler page. POSIX workers render their private documents in parallel;
// Windows retains the global guard. Caller owns the returned poppler::image.
static poppler::image RenderPageForOcr(poppler::page *page, int dpi) {
	PopplerDocGuard poppler_guard;
	PreparePopplerForRendering();
	poppler::page_renderer renderer;
	renderer.set_render_hint(poppler::page_renderer::antialiasing, true);
	renderer.set_render_hint(poppler::page_renderer::text_antialiasing, true);
	return renderer.render_page(page, dpi, dpi);
}

// A scanned page stamped with a page number or Bates label ("Page 50 of 209")
// carries a text layer that holds only the stamp. Asking "does the page have
// any glyphs?" then answers yes, and auto_ocr skips the scan underneath: on a
// 209-page county RFP addendum this hid a carrier's whole loss run. A page is
// read as a scan when its native layer is a handful of small words and the
// rendered page still has ink outside every native word box. A blank back page
// with a stamp has no such ink and keeps its native text; a digital page with
// real text has more words than a stamp — or, on a title slide, fewer words
// but at display size, so the word count alone cannot tell a stamp from a
// title: the stamp's words are small type, the title's are not.
static constexpr size_t STAMP_ONLY_MAX_WORDS = 24;
// A page number or Bates label runs 8–12pt; the DuckCon 6 title slide this
// gate also has to exclude is 24pt at its smallest word.
static constexpr double STAMP_ONLY_MAX_FONT_SIZE = 16.0;
static constexpr int STAMP_PROBE_DPI = 36;
// Five lines of 16pt type on a landscape page ink 0.8% of it at this dpi, so
// the floor sits well below that. A blank back page that is OCR'd anyway costs
// time, not text: OCR replaces the stamp only when it reads more than it.
static constexpr double STAMP_PROBE_MIN_INK = 0.002;
static constexpr size_t STAMP_PROBE_MAX_TEXT_BYTES = 400;

static bool NativeLayerIsAStampOverAScan(poppler::page *page, const std::vector<MergedTextBox> &boxes) {
	if (!page || boxes.empty() || boxes.size() > STAMP_ONLY_MAX_WORDS) {
		return false;
	}
	// Every native word must be small type. Without this a title slide reads as
	// a stamp: ten words, and its background art inks outside every word box.
	for (auto &box : boxes) {
		const double size = box.has_font ? box.font_size : (box.y1 - box.y0);
		if (size > STAMP_ONLY_MAX_FONT_SIZE) {
			return false;
		}
	}
	poppler::image img = RenderPageForOcr(page, STAMP_PROBE_DPI);
	if (!img.is_valid() || img.width() <= 0 || img.height() <= 0) {
		return false;
	}
	const int w = img.width();
	const int h = img.height();
	const auto format = img.format();
	int bytes_per_pixel;
	if (format == poppler::image::format_argb32) {
		bytes_per_pixel = 4;
	} else if (format == poppler::image::format_rgb24) {
		bytes_per_pixel = 3;
	} else if (format == poppler::image::format_gray8) {
		bytes_per_pixel = 1;
	} else {
		return false;
	}
	std::vector<char> inside_native(static_cast<size_t>(w) * static_cast<size_t>(h), 0);
	const double scale = STAMP_PROBE_DPI / 72.0;
	for (auto &b : boxes) {
		const int px0 = std::max(0, static_cast<int>(std::floor(b.x0 * scale)) - 1);
		const int px1 = std::min(w - 1, static_cast<int>(std::ceil(b.x1 * scale)) + 1);
		const int py0 = std::max(0, static_cast<int>(std::floor(b.y0 * scale)) - 1);
		const int py1 = std::min(h - 1, static_cast<int>(std::ceil(b.y1 * scale)) + 1);
		for (int y = py0; y <= py1; y++) {
			for (int x = px0; x <= px1; x++) {
				inside_native[static_cast<size_t>(y) * w + x] = 1;
			}
		}
	}
	const unsigned char *base = reinterpret_cast<const unsigned char *>(img.const_data());
	size_t ink = 0;
	for (int y = 0; y < h; y++) {
		const unsigned char *row = base + static_cast<size_t>(y) * img.bytes_per_row();
		for (int x = 0; x < w; x++) {
			if (inside_native[static_cast<size_t>(y) * w + x]) {
				continue;
			}
			const unsigned char *px = row + static_cast<size_t>(x) * bytes_per_pixel;
			int luminance;
			if (bytes_per_pixel == 1) {
				luminance = px[0];
			} else if (bytes_per_pixel == 4) {
				// argb32 in little-endian memory order is B,G,R,A.
				luminance = (px[2] * 299 + px[1] * 587 + px[0] * 114) / 1000;
			} else {
				luminance = (px[0] * 299 + px[1] * 587 + px[2] * 114) / 1000;
			}
			// At the probe's low dpi a type stroke is a grey pixel, not a black one.
			if (luminance < 192) {
				ink++;
			}
		}
	}
	return static_cast<double>(ink) / (static_cast<double>(w) * h) >= STAMP_PROBE_MIN_INK;
}

// A text layer drawn with fonts that have no Unicode map comes out of poppler
// as control characters and private-use code points: the page looks like text
// but reads as nothing (a Republic Indemnity loss run reads "0917)489\x13*$").
// Real text has none of these, so a layer where at least one glyph in ten is
// one is unreadable and auto_ocr reads the page image instead. The minimum
// below keeps a stray control character or two in a mostly-readable layer from
// triggering OCR; a layer of nothing but such characters is unreadable at any
// size, since there is no readable content to protect.
static constexpr size_t UNREADABLE_MIN_GLYPHS = 20;
static constexpr size_t UNREADABLE_GLYPHS_PER_TEN = 1;

struct GlyphTally {
	size_t readable = 0;
	size_t unreadable = 0;
};

static GlyphTally TallyGlyphs(const string &s) {
	GlyphTally t;
	for (size_t i = 0; i < s.size();) {
		const unsigned char c = static_cast<unsigned char>(s[i]);
		uint32_t cp;
		size_t len;
		if (c < 0x80) {
			cp = c;
			len = 1;
		} else if ((c >> 5) == 0x6 && i + 1 < s.size()) {
			cp = ((c & 0x1Fu) << 6) | (static_cast<unsigned char>(s[i + 1]) & 0x3Fu);
			len = 2;
		} else if ((c >> 4) == 0xE && i + 2 < s.size()) {
			cp = ((c & 0x0Fu) << 12) | ((static_cast<unsigned char>(s[i + 1]) & 0x3Fu) << 6) |
			     (static_cast<unsigned char>(s[i + 2]) & 0x3Fu);
			len = 3;
		} else if ((c >> 3) == 0x1E && i + 3 < s.size()) {
			cp = ((c & 0x07u) << 18) | ((static_cast<unsigned char>(s[i + 1]) & 0x3Fu) << 12) |
			     ((static_cast<unsigned char>(s[i + 2]) & 0x3Fu) << 6) | (static_cast<unsigned char>(s[i + 3]) & 0x3Fu);
			len = 4;
		} else {
			t.unreadable++;
			i++;
			continue;
		}
		i += len;
		if (cp == ' ' || cp == '\t' || cp == '\n' || cp == '\r' || cp == '\f' || cp == '\v') {
			continue;
		}
		if (cp < 0x20 || cp == 0x7F || cp == 0xFFFD || (cp >= 0xE000 && cp <= 0xF8FF)) {
			t.unreadable++;
		} else {
			t.readable++;
		}
	}
	return t;
}

static bool TextLayerIsUnreadable(const GlyphTally &t) {
	const size_t glyphs = t.readable + t.unreadable;
	// A layer of nothing but control characters is unreadable at any size:
	// the OCR-wins guards below keep the native layer whenever OCR reads
	// nothing better, so there is nothing to lose by trying. Without this a
	// short stamp in a broken font over a scan is invisible to both detectors
	// at once: too few glyphs for the minimum here, and too large a point
	// size for the stamp probe's 16pt gate.
	if (glyphs > 0 && t.unreadable == glyphs) {
		return true;
	}
	return glyphs >= UNREADABLE_MIN_GLYPHS && t.unreadable * 10 >= glyphs * UNREADABLE_GLYPHS_PER_TEN;
}

static GlyphTally TallyBoxes(const std::vector<MergedTextBox> &boxes) {
	GlyphTally t;
	for (auto &b : boxes) {
		auto bt = TallyGlyphs(b.text);
		t.readable += bt.readable;
		t.unreadable += bt.unreadable;
	}
	return t;
}

// Words of the native layer a reader could use: none of their glyphs is unreadable.
// OCR replaces a native layer only when it reads more than this.
static size_t ReadableWordCount(const std::vector<MergedTextBox> &boxes) {
	size_t n = 0;
	for (auto &b : boxes) {
		auto t = TallyGlyphs(b.text);
		if (t.readable > 0 && t.unreadable == 0) {
			n++;
		}
	}
	return n;
}

// A short text layer made of dashes, rules, or other stamps is not useful page
// content. Count only whitespace-delimited tokens that contain a Unicode letter
// or number; punctuation-only tokens do not make a layer readable.
static size_t AlphanumericWordCount(const string &text) {
	size_t count = 0;
	bool token_has_alphanumeric = false;
	for (size_t i = 0; i < text.size();) {
		utf8proc_int32_t codepoint;
		const auto *bytes = reinterpret_cast<const utf8proc_uint8_t *>(text.data() + i);
		const auto byte_count = utf8proc_iterate(bytes, static_cast<utf8proc_ssize_t>(text.size() - i), &codepoint);
		if (byte_count <= 0) {
			i++;
			continue;
		}
		i += static_cast<size_t>(byte_count);
		const auto category = utf8proc_category(codepoint);
		const bool whitespace = codepoint == '\t' || codepoint == '\n' || codepoint == '\r' || codepoint == '\f' ||
		                        codepoint == '\v' || category == UTF8PROC_CATEGORY_ZS ||
		                        category == UTF8PROC_CATEGORY_ZL || category == UTF8PROC_CATEGORY_ZP;
		if (whitespace) {
			if (token_has_alphanumeric) {
				count++;
				token_has_alphanumeric = false;
			}
		} else if ((category >= UTF8PROC_CATEGORY_LU && category <= UTF8PROC_CATEGORY_LO) ||
		           category == UTF8PROC_CATEGORY_ND || category == UTF8PROC_CATEGORY_NL ||
		           category == UTF8PROC_CATEGORY_NO) {
			token_has_alphanumeric = true;
		}
	}
	if (token_has_alphanumeric) {
		count++;
	}
	return count;
}

static size_t AlphanumericWordCount(const std::vector<MergedTextBox> &boxes) {
	size_t count = 0;
	for (auto &box : boxes) {
		count += AlphanumericWordCount(box.text);
	}
	return count;
}

static constexpr size_t AUTO_OCR_MIN_CONTENT_WORDS = 10;

// The one auto_ocr decision for every grain: a page with no native text, a
// native layer that is only a stamp over a scan (see above), or one that is
// unreadable.
static bool AutoOcrWantsPage(poppler::page *page, const std::vector<MergedTextBox> &boxes) {
	return boxes.empty() || AlphanumericWordCount(boxes) < AUTO_OCR_MIN_CONTENT_WORDS ||
	       TextLayerIsUnreadable(TallyBoxes(boxes)) || NativeLayerIsAStampOverAScan(page, boxes);
}

// Page and line grains hold the native text as a string. Only a short one can
// be a stamp, so the word boxes are fetched again only then.
static bool AutoOcrWantsPageText(poppler::page *page, const string &native) {
	if (!pdf_ocr::HasGlyphs(native) || AlphanumericWordCount(native) < AUTO_OCR_MIN_CONTENT_WORDS ||
	    TextLayerIsUnreadable(TallyGlyphs(native))) {
		return true;
	}
	if (native.size() > STAMP_PROBE_MAX_TEXT_BYTES) {
		return false;
	}
	return NativeLayerIsAStampOverAScan(page,
	                                    MergeSpacelessBoxes(page->text_list(poppler::page::text_list_include_font)));
}

static size_t GlyphCount(const string &s) {
	size_t n = 0;
	for (unsigned char c : s) {
		if (!std::isspace(c)) {
			n++;
		}
	}
	return n;
}

// What a native layer offers a reader: its glyphs, less any unreadable ones.
static size_t ReadableGlyphCount(const string &s) {
	return TallyGlyphs(s).readable;
}

static pdf_ocr::TextResult OcrBitmapText(const poppler::image &img, const pdf_ocr::Options &opt) {
	if (!img.is_valid()) {
		return pdf_ocr::TextResult();
	}
	try {
		return pdf_ocr::RecognizeText(reinterpret_cast<const unsigned char *>(img.const_data()), img.width(),
		                              img.height(), img.bytes_per_row(), PopplerFormatToOcr(img.format()), opt);
	} catch (const std::exception &e) {
		throw IOException("%s", string(e.what()));
	}
}

static pdf_ocr::WordsResult OcrBitmapWords(const poppler::image &img, const pdf_ocr::Options &opt) {
	if (!img.is_valid()) {
		return pdf_ocr::WordsResult();
	}
	try {
		return pdf_ocr::RecognizeWords(reinterpret_cast<const unsigned char *>(img.const_data()), img.width(),
		                               img.height(), img.bytes_per_row(), PopplerFormatToOcr(img.format()), opt);
	} catch (const std::exception &e) {
		throw IOException("%s", string(e.what()));
	}
}

// Word-level OCR result shape used by read_pdf_words / read_pdf_tables.
struct OcrWord {
	string text;
	double x0, y0, x1, y1;
	float confidence;
};

static std::vector<OcrWord> OcrPageWords(poppler::page *page, const PdfOptions &po, bool best_effort);

// read_pdf_words and read_pdf_elements must make the same OCR/native choice
// for a page so their text and geometry cannot drift apart.
static bool LoadWordsForPage(poppler::page *page, const PdfOptions &opt, std::vector<MergedTextBox> &boxes,
                             std::vector<OcrWord> &ocr_boxes) {
	boxes.clear();
	ocr_boxes.clear();
	if (opt.force_ocr) {
		// Probe native first so best_effort can stay false on image-only pages
		// (loud missing-model error under explicit ocr:=true).
		boxes = MergeSpacelessBoxes(page->text_list(poppler::page::text_list_include_font));
		const bool has_native = !boxes.empty();
		ocr_boxes = OcrPageWords(page, opt, /*best_effort=*/has_native);
		if (!ocr_boxes.empty()) {
			boxes.clear();
			return true;
		}
		return false;
	}
	boxes = MergeSpacelessBoxes(page->text_list(poppler::page::text_list_include_font));
	if (!opt.auto_ocr || !AutoOcrWantsPage(page, boxes)) {
		return false;
	}
	ocr_boxes = OcrPageWords(page, opt, /*best_effort=*/true);
	// Over a stamp, OCR wins only when it read more than the stamp itself.
	if (ocr_boxes.size() <= ReadableWordCount(boxes)) {
		ocr_boxes.clear();
		return false;
	}
	boxes.clear();
	return true;
}

// Render a poppler page and OCR it with tesseract, honoring engine knobs plus
// the preprocessing and confidence-retry toggles on PdfOptions. When retry is
// on and the first pass is low-confidence at a sub-400 dpi render, we re-render
// at 2x dpi and keep whichever pass scored higher. Returns text + MeanTextConf.
// The 55 threshold is Tesseract's MeanTextConf scale. Vision's line confidence
// is not comparable and Vision does not gain from a larger render, so a retry
// there would only double the work.
static bool RetryAtDoubleDpi(const PdfOptions &po, const pdf_ocr::Options &opt, int confidence) {
	return po.ocr_retry && opt.backend == pdf_ocr::Backend::Tesseract && confidence < 55 && po.ocr_dpi < 400;
}

template <class Result, class Recognize>
static std::pair<Result, int32_t> OcrAtCandidateDpis(const PdfOptions &po, Recognize recognize) {
	if (!po.ocr_dpi_was_list)
		return {recognize(po.ocr_dpi), po.ocr_dpi};

	Result best;
	int best_confidence = -1;
	int32_t best_dpi = po.ocr_dpis.front();
	for (auto dpi : po.ocr_dpis) {
		auto result = recognize(dpi);
		if (result.confidence > best_confidence) {
			best = std::move(result);
			best_confidence = best.confidence;
			best_dpi = dpi;
		}
	}
	return {std::move(best), best_dpi};
}

static pdf_ocr::TextResult OcrPageResult(poppler::page *page, const PdfOptions &po, bool best_effort,
                                         int32_t *dpi_used = nullptr) {
	auto opt = MakeOcrOptions(po, best_effort);
	auto [first, dpi] = OcrAtCandidateDpis<pdf_ocr::TextResult>(po, [&](int32_t candidate_dpi) {
		auto dpi_opt = opt;
		dpi_opt.dpi = candidate_dpi;
		return OcrBitmapText(RenderPageForOcr(page, candidate_dpi), dpi_opt);
	});
	if (dpi_used)
		*dpi_used = dpi;
	if (po.ocr_dpi_was_list)
		return first;
	if (RetryAtDoubleDpi(po, opt, first.confidence)) {
		auto opt2 = opt;
		opt2.dpi = dpi * 2;
		poppler::image img2 = RenderPageForOcr(page, dpi * 2);
		pdf_ocr::TextResult second = OcrBitmapText(img2, opt2);
		if (second.confidence > first.confidence) {
			if (dpi_used)
				*dpi_used = dpi * 2;
			return second;
		}
	}
	if (dpi_used)
		*dpi_used = dpi;
	return first;
}

static vector<string> AlphanumericTokens(const string &text) {
	vector<string> tokens;
	string token;
	size_t token_length = 0;
	auto finish_token = [&]() {
		if (token_length >= 3)
			tokens.push_back(token);
		token.clear();
		token_length = 0;
	};
	for (size_t i = 0; i < text.size();) {
		utf8proc_int32_t codepoint;
		const auto *bytes = reinterpret_cast<const utf8proc_uint8_t *>(text.data() + i);
		const auto byte_count = utf8proc_iterate(bytes, static_cast<utf8proc_ssize_t>(text.size() - i), &codepoint);
		if (byte_count <= 0) {
			finish_token();
			i++;
			continue;
		}
		i += static_cast<size_t>(byte_count);
		const auto category = utf8proc_category(codepoint);
		const bool alphanumeric = (category >= UTF8PROC_CATEGORY_LU && category <= UTF8PROC_CATEGORY_LO) ||
		                          category == UTF8PROC_CATEGORY_ND || category == UTF8PROC_CATEGORY_NL ||
		                          category == UTF8PROC_CATEGORY_NO;
		if (!alphanumeric) {
			finish_token();
			continue;
		}
		utf8proc_uint8_t lowered[4];
		const auto lowered_length = utf8proc_encode_char(utf8proc_tolower(codepoint), lowered);
		token.append(reinterpret_cast<const char *>(lowered), static_cast<size_t>(lowered_length));
		token_length++;
	}
	finish_token();
	return tokens;
}

static double LayerAgreement(const string &layer, const string &ocr) {
	auto layer_tokens = AlphanumericTokens(layer);
	auto ocr_tokens = AlphanumericTokens(ocr);
	idx_t matched = 0;
	for (const auto &token : layer_tokens) {
		if (std::find(ocr_tokens.begin(), ocr_tokens.end(), token) != ocr_tokens.end())
			++matched;
	}
	return layer_tokens.empty() ? 1.0 : static_cast<double>(matched) / layer_tokens.size();
}

static string OcrPage(poppler::page *page, const PdfOptions &po, bool best_effort) {
	return OcrPageResult(page, po, best_effort).text;
}

// Poppler word boxes and rendered pixels follow the rotated display page.
static std::pair<double, double> PageDisplayDimensions(poppler::page &page) {
	auto rect = page.page_rect();
	auto orientation = page.orientation();
	if (orientation == poppler::page::landscape || orientation == poppler::page::seascape)
		return {rect.height(), rect.width()};
	return {rect.width(), rect.height()};
}

static string LayoutAwarePageText(poppler::page &page, bool auto_layout, poppler::page::text_layout_enum layout,
                                  double page_width, double page_height) {
	if (auto_layout) {
		return LayoutPageText(
		    LayoutWordsFromBoxes(MergeSpacelessBoxes(page.text_list(poppler::page::text_list_include_font))),
		    page_width, page_height);
	}
	return PopplerPageText(page, layout);
}

// Word-level OCR with the same preprocessing + confidence-retry semantics as
// OcrPage. On retry the higher-confidence pass wins, so the returned words carry
// the confidences of whichever attempt was kept.
static std::vector<OcrWord> OcrPageWords(poppler::page *page, const PdfOptions &po, bool best_effort) {
	auto opt = MakeOcrOptions(po, best_effort);
	std::vector<std::pair<int32_t, double>> raster_heights;
	auto [first, dpi] = OcrAtCandidateDpis<pdf_ocr::WordsResult>(po, [&](int32_t candidate_dpi) {
		auto dpi_opt = opt;
		dpi_opt.dpi = candidate_dpi;
		auto image = RenderPageForOcr(page, candidate_dpi);
		raster_heights.emplace_back(candidate_dpi, image.height() * 72.0 / candidate_dpi);
		return OcrBitmapWords(image, dpi_opt);
	});
	double raster_height_points = 0;
	for (const auto &candidate : raster_heights) {
		if (candidate.first == dpi) {
			raster_height_points = candidate.second;
			break;
		}
	}
	if (!po.ocr_dpi_was_list && RetryAtDoubleDpi(po, opt, first.confidence)) {
		auto opt2 = opt;
		opt2.dpi = dpi * 2;
		poppler::image img2 = RenderPageForOcr(page, dpi * 2);
		pdf_ocr::WordsResult second = OcrBitmapWords(img2, opt2);
		if (second.confidence > first.confidence) {
			first = std::move(second);
			raster_height_points = img2.height() * 72.0 / (dpi * 2);
		}
	}
	std::vector<OcrWord> out;
	out.reserve(first.words.size());
	for (auto &w : first.words) {
		OcrWord ow;
		ow.text = w.text;
		ow.x0 = w.x0;
		ow.y0 = raster_height_points - w.y1;
		ow.x1 = w.x1;
		ow.y1 = raster_height_points - w.y0;
		ow.confidence = w.confidence;
		out.push_back(std::move(ow));
	}
	return out;
}

static void PdfCheckOcrPaths(ClientContext &context, const PdfOptions &opt) {
	if (!opt.ocr_plugin.empty()) {
		PdfCheckProcessAccess(context);
		PdfCheckAccess(context, opt.ocr_plugin);
	}
	if (!opt.ocr_config.empty())
		PdfCheckAccess(context, opt.ocr_config);
	if (!opt.tessdata_dir.empty())
		PdfCheckAccess(context, opt.tessdata_dir, FileType::FILE_TYPE_DIR);
}

static void ParseNamed(const named_argument_map_t &params, PdfOptions &o) {
	bool ocr_explicitly_disabled = false;
	bool auto_ocr_explicitly_enabled = false;
	for (auto &kv : params) {
		auto key = StringUtil::Lower(kv.first.GetIdentifierName());
		if (key == "ocr") {
			o.force_ocr = BooleanValue::Get(kv.second);
			ocr_explicitly_disabled = !o.force_ocr;
		} else if (key == "auto_ocr") {
			o.auto_ocr = BooleanValue::Get(kv.second);
			auto_ocr_explicitly_enabled = o.auto_ocr;
		} else if (key == "ocr_language") {
			o.ocr_language = StringValue::Get(kv.second);
		} else if (key == "ocr_dpi") {
			if (kv.second.type().id() == LogicalTypeId::LIST) {
				o.ocr_dpi_was_list = true;
				o.ocr_dpis.clear();
				for (const auto &value : ListValue::GetChildren(kv.second)) {
					if (value.IsNull()) {
						throw InvalidInputException(
						    "read_pdf: ocr_dpi list must not contain NULL; expected INTEGER or LIST(INTEGER)");
					}
					try {
						auto converted = value.DefaultCastAs(LogicalType::INTEGER);
						if (DoubleValue::Get(value.DefaultCastAs(LogicalType::DOUBLE)) !=
						    IntegerValue::Get(converted)) {
							throw InvalidInputException("ocr_dpi must contain whole-number resolutions");
						}
						o.ocr_dpis.push_back(IntegerValue::Get(converted));
					} catch (const std::exception &) {
						throw InvalidInputException(
						    "read_pdf: ocr_dpi must be an INTEGER or LIST(INTEGER) that can be cast to whole numbers");
					}
				}
			} else {
				o.ocr_dpi_was_list = false;
				if (kv.second.IsNull()) {
					throw InvalidInputException(
					    "read_pdf: ocr_dpi must not be NULL; expected INTEGER or LIST(INTEGER)");
				}
				try {
					auto converted = kv.second.DefaultCastAs(LogicalType::INTEGER);
					if (DoubleValue::Get(kv.second.DefaultCastAs(LogicalType::DOUBLE)) !=
					    IntegerValue::Get(converted)) {
						throw InvalidInputException("ocr_dpi must be a whole-number resolution");
					}
					o.ocr_dpi = IntegerValue::Get(converted);
				} catch (const std::exception &) {
					throw InvalidInputException(
					    "read_pdf: ocr_dpi must be an INTEGER or LIST(INTEGER) that can be cast to a whole number");
				}
				o.ocr_dpis.clear();
			}
		} else if (key == "ocr_verify_layer") {
			o.ocr_verify_layer = BooleanValue::Get(kv.second);
		} else if (key == "ocr_layer_agreement") {
			o.ocr_layer_agreement = DoubleValue::Get(kv.second);
		} else if (key == "ocr_smooth") {
			o.ocr_smooth = DoubleValue::Get(kv.second);
		} else if (key == "ocr_psm") {
			o.ocr_psm = IntegerValue::Get(kv.second);
		} else if (key == "ocr_oem") {
			o.ocr_oem = IntegerValue::Get(kv.second);
		} else if (key == "ocr_preprocess") {
			o.ocr_preprocess = BooleanValue::Get(kv.second);
		} else if (key == "ocr_retry") {
			o.ocr_retry = BooleanValue::Get(kv.second);
		} else if (key == "tessdata_dir") {
			o.tessdata_dir = StringValue::Get(kv.second);
		} else if (key == "layout") {
			o.layout = StringValue::Get(kv.second);
		} else if (key == "parse_tables") {
			o.parse_tables = BooleanValue::Get(kv.second);
		} else if (key == "force") {
			o.force_tables = BooleanValue::Get(kv.second);
		} else if (key == "password") {
			o.password = StringValue::Get(kv.second);
		} else if (key == "first_page") {
			o.first_page = IntegerValue::Get(kv.second);
		} else if (key == "last_page") {
			o.last_page = IntegerValue::Get(kv.second);
		} else if (key == "ignore_errors") {
			o.ignore_errors = BooleanValue::Get(kv.second);
		} else if (key == "ocr_backend") {
			o.ocr_backend = StringValue::Get(kv.second);
		} else if (key == "ocr_plugin") {
			o.ocr_plugin = StringValue::Get(kv.second);
		} else if (key == "ocr_endpoint") {
			o.ocr_endpoint = StringValue::Get(kv.second);
		} else if (key == "ocr_vars") {
			o.ocr_vars.clear();
			ParseStringMapValue(kv.second, o.ocr_vars, "read_pdf: ocr_vars");
		} else if (key == "ocr_config") {
			o.ocr_config = StringValue::Get(kv.second);
		}
	}
	if (ocr_explicitly_disabled && !auto_ocr_explicitly_enabled) {
		o.auto_ocr = false;
	}

	// Validate up front so bad input fails with a clear message instead of
	// silently returning zero rows or feeding out-of-range values to the
	// rendering / OCR engines (a huge dpi can OOM; an out-of-range psm/oem is
	// cast into an undefined enum).
	if (o.ocr_dpi_was_list && o.ocr_dpis.empty()) {
		throw InvalidInputException("read_pdf: ocr_dpi list must not be empty");
	}
	if (!o.ocr_dpi_was_list && (o.ocr_dpi < 1 || o.ocr_dpi > 2400)) {
		throw InvalidInputException("read_pdf: ocr_dpi must be between 1 and 2400 (got %d)", o.ocr_dpi);
	}
	if (!o.ocr_dpis.empty() && o.ocr_dpis.size() > 5) {
		throw InvalidInputException("read_pdf: ocr_dpi list must contain at most 5 resolutions");
	}
	for (auto dpi : o.ocr_dpis) {
		if (dpi < 1 || dpi > 2400) {
			throw InvalidInputException("read_pdf: every ocr_dpi resolution must be between 1 and 2400 (got %d)", dpi);
		}
	}
	if (o.ocr_layer_agreement < 0.0 || o.ocr_layer_agreement > 1.0) {
		throw InvalidInputException("read_pdf: ocr_layer_agreement must be between 0 and 1");
	}
	if (o.ocr_psm < 0 || o.ocr_psm > 13) {
		throw InvalidInputException("read_pdf: ocr_psm must be between 0 and 13 (got %d)", o.ocr_psm);
	}
	if (o.ocr_oem < 0 || o.ocr_oem > 3) {
		throw InvalidInputException("read_pdf: ocr_oem must be between 0 and 3 (got %d)", o.ocr_oem);
	}
	if (o.ocr_smooth < 0.0 || o.ocr_smooth > 50.0) {
		throw InvalidInputException(
		    "ocr_smooth must be between 0 and 50 (tenths of a pixel at 300 DPI; maximum 5 pixels)");
	}
	ValidateLayout(o.layout);
	if (o.first_page < 1) {
		throw InvalidInputException("read_pdf: first_page must be >= 1 (got %d)", o.first_page);
	}
	if (o.last_page == 0 || o.last_page < -1) {
		throw InvalidInputException("read_pdf: last_page must be >= 1 (got %d)", o.last_page);
	}
	if (o.last_page > 0 && o.last_page < o.first_page) {
		throw InvalidInputException("read_pdf: last_page (%d) must be >= first_page (%d)", o.last_page, o.first_page);
	}
	// ocr_backend name is validated via BackendFromString so typos fail fast.
	try {
		(void)pdf_ocr::BackendFromString(o.ocr_backend, "read_pdf");
	} catch (const std::exception &e) {
		throw InvalidInputException("%s", string(e.what()));
	}
}

// Optional named parameters are a typed "**kwargs" schema on the signature: a call that
// omits one leaves it out of input.named_parameters, as before.
static void AddNamedParameter(TableFunction &fn, const char *name, const LogicalType &type) {
	auto &signature = fn.GetSignature();
	auto add = [&](TypedKwargs &options) {
		options.Add(name, type);
	};
	if (signature.GetTypedKwargs()) {
		signature.ExtendTypedKwargs(add);
	} else {
		signature.WithTypedKwargs("options", add);
	}
}

static void AddOcrNamedParams(TableFunction &fn) {
	AddNamedParameter(fn, "ocr", LogicalType::BOOLEAN);
	AddNamedParameter(fn, "auto_ocr", LogicalType::BOOLEAN);
	AddNamedParameter(fn, "ocr_language", LogicalType::VARCHAR);
	AddNamedParameter(fn, "ocr_dpi", LogicalType::ANY);
	AddNamedParameter(fn, "ocr_verify_layer", LogicalType::BOOLEAN);
	AddNamedParameter(fn, "ocr_layer_agreement", LogicalType::DOUBLE);
	AddNamedParameter(fn, "ocr_smooth", LogicalType::DOUBLE);
	AddNamedParameter(fn, "ocr_psm", LogicalType::INTEGER);
	AddNamedParameter(fn, "ocr_oem", LogicalType::INTEGER);
	AddNamedParameter(fn, "ocr_preprocess", LogicalType::BOOLEAN);
	AddNamedParameter(fn, "ocr_retry", LogicalType::BOOLEAN);
	AddNamedParameter(fn, "tessdata_dir", LogicalType::VARCHAR);
	AddNamedParameter(fn, "parse_tables", LogicalType::BOOLEAN);
	AddNamedParameter(fn, "password", LogicalType::VARCHAR);
	AddNamedParameter(fn, "first_page", LogicalType::INTEGER);
	AddNamedParameter(fn, "last_page", LogicalType::INTEGER);
	AddNamedParameter(fn, "ocr_backend", LogicalType::VARCHAR);
	AddNamedParameter(fn, "ocr_plugin", LogicalType::VARCHAR);
	AddNamedParameter(fn, "ocr_endpoint", LogicalType::VARCHAR);
	AddNamedParameter(fn, "ocr_vars", LogicalType::MAP(LogicalType::VARCHAR, LogicalType::VARCHAR));
	AddNamedParameter(fn, "ocr_config", LogicalType::VARCHAR);
}

static void AddCommonNamedParams(TableFunction &fn) {
	AddOcrNamedParams(fn);
}

static vector<string> ResolveFiles(ClientContext &context, const string &pattern) {
	auto &fs = FileSystem::GetFileSystem(context);
	auto globbed = fs.GlobFiles(pattern, FileGlobOptions::ALLOW_EMPTY);
	vector<string> files;
	if (globbed.empty()) {
		files.push_back(pattern);
	} else {
		for (auto &f : globbed) {
			files.push_back(f.path);
		}
	}
	return files;
}

// Raw filesystem access; native multi-file readers invoke this on the engine's
// open-ahead pool before the CPU extraction stage begins.
static void ReadPdfHandleBytes(ClientContext &context, FileHandle &handle, const string &path, int64_t size,
                               string &out) {
	auto &fs = FileSystem::GetFileSystem(context);
	if (size < 0) {
		throw IOException("read_pdf: unknown file size for '%s'", path);
	}
	out.resize(size);
	// loop until fully read — fs.Read may return a short count (P0-4)
	int64_t total = 0;
	while (total < size) {
		context.BlockingInterruptCheck();
		int64_t n = fs.Read(handle, &out[total], MinValue<int64_t>(size - total, 1024 * 1024));
		if (n <= 0) {
			break;
		}
		total += n;
	}
	if (total != size) {
		throw IOException("read_pdf: short read on '%s' (%lld of %lld bytes)", path, (long long)total, (long long)size);
	}
}

static void ReadPdfFileBytes(ClientContext &context, const string &path, string &out) {
	auto &fs = FileSystem::GetFileSystem(context);
	auto handle = fs.OpenFile(path, FileFlags::FILE_FLAGS_READ);
	ReadPdfHandleBytes(context, *handle, path, fs.GetFileSize(*handle), out);
}

struct PdfNativeInput {
	ClientContext *context = nullptr;
	string path;
	string bytes;
	std::exception_ptr error;
	bool file_exists = true;
};

static thread_local const PdfNativeInput *native_pdf_input = nullptr;

struct ScopedPdfNativeInput {
	explicit ScopedPdfNativeInput(const PdfNativeInput &input) : previous(native_pdf_input) {
		native_pdf_input = &input;
	}
	~ScopedPdfNativeInput() {
		native_pdf_input = previous;
	}
	const PdfNativeInput *previous;
};

static void ReadAllBytes(ClientContext &context, const string &path, string &out) {
	if (native_pdf_input && native_pdf_input->context == &context && native_pdf_input->path == path) {
		if (native_pdf_input->error) {
			std::rethrow_exception(native_pdf_input->error);
		}
		out = native_pdf_input->bytes;
		return;
	}
	// Scalar compatibility calls use the same filesystem directly.
	ReadPdfFileBytes(context, path, out);
}

// Input side of every qpdf-backed reader: one filesystem (DuckDB's, so URLs and
// object stores work) and one missing-file message, named for the SQL function
// the user called.
static void ReadPdfInput(ClientContext &context, const char *fn, const string &path, string &bytes) {
	auto &fs = FileSystem::GetFileSystem(context);
	const bool ready_input =
	    native_pdf_input && native_pdf_input->context == &context && native_pdf_input->path == path;
	if (ready_input ? !native_pdf_input->file_exists : !fs.FileExists(path)) {
		throw InvalidInputException("%s: input file '%s' does not exist", fn, path);
	}
	ReadAllBytes(context, path, bytes);
}

static unique_ptr<poppler::document> LoadDoc(const string &bytes, const string &password, const string &path) {
	std::lock_guard<std::recursive_mutex> poppler_guard(PopplerMutex());
	// poppler's load_from_raw_data takes an int length; guard against silent
	// truncation (and the corresponding garbage read) for >2 GiB inputs.
	if (bytes.size() > (size_t)NumericLimits<int>::Maximum()) {
		throw IOException("read_pdf: '%s' is too large (%lld bytes; max ~2 GiB)", path, (long long)bytes.size());
	}
	auto doc = unique_ptr<poppler::document>(
	    poppler::document::load_from_raw_data(bytes.data(), (int)bytes.size(), password, password));
	if (!doc) {
		throw IOException("read_pdf: could not open '%s' (corrupt or not a PDF)", path);
	}
	if (doc->is_locked()) {
		throw IOException("read_pdf: '%s' is encrypted; supply the correct password via password := '...'", path);
	}
	if (doc->pages() <= 0) {
		throw IOException("read_pdf: '%s' has no readable pages (empty or unreadable document)", path);
	}
	// First successful document open initializes poppler's globalParams. Register
	// bundled base-14 substitute fonts so subsequent rasterization does not depend
	// on system fontconfig (community/vcpkg binaries ship without it).
	PreparePopplerForRendering();
	return doc;
}

//===--------------------------------------------------------------------===//
// read_pdf  -> (file, page, page_count, text)
//===--------------------------------------------------------------------===//
struct ReadPdfBindData : public TableFunctionData {
	vector<string> files;
	PdfOptions opt;
};

// One file's shared scan state. Bytes are loaded once (under load_mutex), then
// immutable; each worker opens its OWN poppler::document from those bytes and
// claims pages via next_page (intra-PDF parallelism).
struct ReadPdfFileSlot {
	string path;
	string bytes;                        // fallback ownership when there is no native input buffer
	const string *input_bytes = nullptr; // native reader owns its buffer for this scan's lifetime
	int page_count = 0;
	int first_page_0 = 0; // inclusive
	int last_page_0 = 0;  // exclusive
	bool has_page_labels = false;
	std::atomic<int> next_page {0}; // next 0-based page to claim
	std::atomic<bool> load_done {false};
	std::atomic<bool> load_failed {false};
	std::mutex load_mutex;
};

// Parallel scan: work unit = one page. Threads may process different pages of
// the same multi-page PDF (each with a private document). Multi-file scans
// still fan out across files as pages are claimed.
struct ReadPdfGlobalState : public GlobalTableFunctionState {
	explicit ReadPdfGlobalState(idx_t max_threads_p) : max_threads(max_threads_p) {
	}
	vector<unique_ptr<ReadPdfFileSlot>> slots;
	vector<column_t> column_ids;
	bool needs_page = false;
	bool needs_native_text = false;
	bool needs_ocr = false;
	const idx_t max_threads;
	idx_t MaxThreads() const override {
		return max_threads;
	}
};

struct ReadPdfLocalState : public LocalTableFunctionState {
	idx_t file_idx = NumericLimits<idx_t>::Maximum();
	int page_idx = 0; // 0-based, claimed page
	int page_count = 0;
	unique_ptr<poppler::document> doc; // owned by THIS thread only
	string current_file;
};

static unique_ptr<FunctionData> ReadPdfBind(ClientContext &context, TableFunctionBindInput &input,
                                            vector<LogicalType> &return_types, vector<Identifier> &names) {
	auto result = make_uniq<ReadPdfBindData>();
	result->files = ResolveFiles(context, StringValue::Get(input.inputs[0]));
	ParseNamed(input.named_parameters, result->opt);
	PdfCheckOcrPaths(context, result->opt);

	// has_text_layer: true when the native embedded text layer is non-blank.
	// used_ocr: true when OCR produced (or replaced) the returned text.
	// ocr_confidence: Tess MeanTextConf 0..100 when used_ocr, else NULL.
	// Together they make image-only vs embedded-text detection first-class without
	// a second pass over the file.
	return_types = {LogicalType::VARCHAR, LogicalType::INTEGER, LogicalType::INTEGER, LogicalType::VARCHAR,
	                LogicalType::DOUBLE,  LogicalType::DOUBLE,  LogicalType::BOOLEAN, LogicalType::BOOLEAN,
	                LogicalType::DOUBLE,  LogicalType::VARCHAR, LogicalType::INTEGER, LogicalType::DOUBLE};
	names = {"filename",       "page",     "page_count",     "text",  "width",        "height",
	         "has_text_layer", "used_ocr", "ocr_confidence", "label", "ocr_dpi_used", "layer_agreement"};
	return std::move(result);
}

// Load file bytes + page bounds once. Returns false if the file should be
// skipped (load_failed + ignore_errors). Throws when ignore_errors is false.
static bool EnsureFileSlotLoaded(ClientContext &context, const ReadPdfBindData &bind, ReadPdfFileSlot &slot) {
	if (slot.load_done.load(std::memory_order_acquire)) {
		return !slot.load_failed.load(std::memory_order_relaxed);
	}
	std::lock_guard<std::mutex> guard(slot.load_mutex);
	if (slot.load_done.load(std::memory_order_relaxed)) {
		return !slot.load_failed.load(std::memory_order_relaxed);
	}
	try {
		if (native_pdf_input && native_pdf_input->context == &context && native_pdf_input->path == slot.path) {
			if (native_pdf_input->error)
				std::rethrow_exception(native_pdf_input->error);
			slot.input_bytes = &native_pdf_input->bytes;
		} else {
			ReadAllBytes(context, slot.path, slot.bytes);
			slot.input_bytes = &slot.bytes;
		}
		// The native reader outlives its decode state and every local worker.
		auto probe = LoadDoc(*slot.input_bytes, bind.opt.password, slot.path);
		slot.page_count = probe->pages();
		slot.has_page_labels = pdf_qpdf::HasPageLabels(*slot.input_bytes, bind.opt.password);
		slot.first_page_0 = bind.opt.first_page > 0 ? bind.opt.first_page - 1 : 0;
		slot.last_page_0 =
		    bind.opt.last_page < 0 ? slot.page_count : MinValue<int>(bind.opt.last_page, slot.page_count);
		if (slot.first_page_0 < 0) {
			slot.first_page_0 = 0;
		}
		if (slot.first_page_0 > slot.last_page_0) {
			slot.first_page_0 = slot.last_page_0;
		}
		slot.next_page.store(slot.first_page_0, std::memory_order_relaxed);
		slot.load_failed.store(false, std::memory_order_relaxed);
	} catch (const std::exception &) {
		slot.load_failed.store(true, std::memory_order_relaxed);
		slot.load_done.store(true, std::memory_order_release);
		if (!bind.opt.ignore_errors) {
			throw;
		}
		return false;
	}
	slot.load_done.store(true, std::memory_order_release);
	return true;
}

// Claim the next page across all files. On success, local state holds a
// thread-private document positioned at page_idx. Multiple threads may hold
// independent documents over the same slot.bytes for different pages.
static bool ClaimNextPage(ClientContext &context, const ReadPdfBindData &bind, ReadPdfGlobalState &g,
                          ReadPdfLocalState &l) {
	for (idx_t fi = 0; fi < g.slots.size(); fi++) {
		auto &slot = *g.slots[fi];
		if (!EnsureFileSlotLoaded(context, bind, slot)) {
			continue;
		}
		// Fast-path: if the cursor is already past the end, skip the atomic.
		if (slot.next_page.load(std::memory_order_relaxed) >= slot.last_page_0) {
			continue;
		}
		int page = slot.next_page.fetch_add(1, std::memory_order_relaxed);
		if (page >= slot.last_page_0) {
			continue;
		}
		// Open / re-open private document when the claimed file changes.
		if (l.file_idx != fi || !l.doc) {
			l.file_idx = fi;
			l.current_file = slot.path;
			// The native reader owns the borrowed buffer for the scan lifetime.
			l.doc = LoadDoc(*slot.input_bytes, bind.opt.password, slot.path);
		}
		l.page_idx = page;
		l.page_count = slot.page_count;
		return true;
	}
	l.doc.reset();
	l.file_idx = NumericLimits<idx_t>::Maximum();
	return false;
}

static unique_ptr<GlobalTableFunctionState> ReadPdfInitGlobal(ClientContext &context, TableFunctionInitInput &input) {
	auto &bind = input.bind_data->Cast<ReadPdfBindData>();
	// Cap by scheduler threads, not file count — a single multi-page PDF must
	// still be allowed to use N workers (intra-PDF page parallelism).
	//
	// Workers own private documents. Windows serializes their Poppler calls
	// while I/O and Tesseract can overlap.
	auto scheduler_threads = (idx_t)TaskScheduler::GetScheduler(context).NumberOfThreads();
	idx_t max_threads = MaxValue<idx_t>(1, scheduler_threads);
	auto g = make_uniq<ReadPdfGlobalState>(max_threads);
	g->column_ids = input.column_ids;
	for (auto column_id : g->column_ids) {
		g->needs_ocr =
		    g->needs_ocr || column_id == 3 || column_id == 7 || column_id == 8 || column_id == 10 || column_id == 11;
		g->needs_native_text = g->needs_native_text || column_id == 6;
		g->needs_page = g->needs_page || column_id == 4 || column_id == 5 || column_id == 9;
	}
	g->needs_native_text = g->needs_native_text || g->needs_ocr;
	g->needs_page = g->needs_page || g->needs_native_text;
	g->slots.reserve(bind.files.size());
	for (auto &path : bind.files) {
		auto slot = make_uniq<ReadPdfFileSlot>();
		slot->path = path;
		g->slots.push_back(std::move(slot));
	}
	return std::move(g);
}

static unique_ptr<LocalTableFunctionState> ReadPdfInitLocal(ExecutionContext &context, TableFunctionInitInput &input,
                                                            GlobalTableFunctionState *gstate) {
	return make_uniq<ReadPdfLocalState>();
}

static void ReadPdfScan(ClientContext &context, TableFunctionInput &data_p, DataChunk &output) {
	auto &bind = data_p.bind_data->Cast<ReadPdfBindData>();
	auto &g = data_p.global_state->Cast<ReadPdfGlobalState>();
	auto &l = data_p.local_state->Cast<ReadPdfLocalState>();
	const bool auto_layout = !bind.opt.parse_tables && LayoutIsAuto(bind.opt.layout);
	auto layout = LayoutFromString(bind.opt.layout, bind.opt.parse_tables);

	idx_t count = 0;
	while (count < (g.needs_ocr ? 1 : STANDARD_VECTOR_SIZE)) {
		context.BlockingInterruptCheck();
		if (!ClaimNextPage(context, bind, g, l)) {
			break;
		}

		string text;
		double width = 0.0;
		double height = 0.0;
		string page_label;
		bool has_text_layer = false;
		bool used_ocr = false;
		double ocr_confidence = 0.0;
		bool has_ocr_confidence = false;
		int32_t ocr_dpi_used = 0;
		bool has_ocr_dpi_used = false;
		double layer_agreement = 0.0;
		bool has_layer_agreement = false;
		unique_ptr<poppler::page> page;
		bool want_ocr = false;
		{
			// create_page / page_rect / text: lock-free on POSIX (private doc);
			// fully serialized on Windows via PopplerDocGuard. Keep OCR outside
			// this scope so tesseract is not held under PopplerMutex on Win —
			// RenderPageForOcr re-acquires the lock for rasterization only.
			// TessBaseAPI is reused per worker (thread_local Init in ocr_ops).
			PopplerDocGuard poppler_guard;
			if (g.needs_page) {
				page.reset(l.doc->create_page(l.page_idx));
			}
			if (page) {
				auto poppler_label = UStringToUtf8(page->label());
				auto dimensions = PageDisplayDimensions(*page);
				width = dimensions.first;
				height = dimensions.second;
				if (g.slots[l.file_idx]->has_page_labels) {
					page_label = std::move(poppler_label);
				}
				// Probe the native text layer even under force_ocr so the
				// has_text_layer flag always reflects the PDF itself, not the
				// extraction path chosen by the caller.
				if (g.needs_native_text) {
					string native = LayoutAwarePageText(*page, auto_layout, layout, width, height);
					has_text_layer = pdf_ocr::HasGlyphs(native);
					text = native;
					const bool verify_layer = bind.opt.ocr_verify_layer && AlphanumericTokens(native).size() >= 10;
					want_ocr = g.needs_ocr && (bind.opt.force_ocr || bind.opt.auto_ocr || verify_layer);
				}
			}
		}
		// Outside the document guard: the stamp probe renders the page.
		const bool verify_this_layer = bind.opt.ocr_verify_layer && AlphanumericTokens(text).size() >= 10;
		if (page && want_ocr && !bind.opt.force_ocr && !verify_this_layer) {
			want_ocr = AutoOcrWantsPageText(page.get(), text);
		}
		if (page && want_ocr) {
			// best_effort under force_ocr too when the page has a native layer:
			// a blank raster (missing display fonts on a text PDF) must not
			// discard readable embedded text. Image-only pages still get the
			// loud missing-model error under force_ocr.
			const bool best_effort = !bind.opt.force_ocr || has_text_layer;
			auto ocr = OcrPageResult(page.get(), bind.opt, best_effort, &ocr_dpi_used);
			has_ocr_dpi_used = true;
			const bool compare_layer =
			    bind.opt.ocr_verify_layer && has_text_layer && AlphanumericTokens(text).size() >= 10;
			if (compare_layer) {
				layer_agreement = LayerAgreement(text, ocr.text);
				has_layer_agreement = true;
			}
			// Over a stamp, OCR wins only when it read more than the stamp itself.
			const bool ocr_adds =
			    bind.opt.force_ocr ||
			    (compare_layer ? layer_agreement < bind.opt.ocr_layer_agreement
			                   : (!has_text_layer || GlyphCount(ocr.text) > ReadableGlyphCount(text)));
			if (ocr_adds && pdf_ocr::HasGlyphs(ocr.text)) {
				text = std::move(ocr.text);
				used_ocr = true;
				ocr_confidence = static_cast<double>(ocr.confidence);
				has_ocr_confidence = true;
			}
			// else: keep native (possibly empty on image-only pages)
		}
		if (page) {
			text = TrimPdfPageText(std::move(text));
		}

		for (idx_t col = 0; col < g.column_ids.size(); col++) {
			auto &out = output.data[col];
			switch (g.column_ids[col]) {
			case 0:
				OutString(out, count, l.current_file);
				break;
			case 1:
				OutInt32(out, count, l.page_idx + 1);
				break;
			case 2:
				OutInt32(out, count, l.page_count);
				break;
			case 3:
				OutString(out, count, text);
				break;
			case 4:
				OutDouble(out, count, width);
				break;
			case 5:
				OutDouble(out, count, height);
				break;
			case 6:
				OutBool(out, count, has_text_layer);
				break;
			case 7:
				OutBool(out, count, used_ocr);
				break;
			case 8:
				if (has_ocr_confidence) {
					OutDouble(out, count, ocr_confidence);
				} else {
					OutDoubleNull(out, count);
				}
				break;
			case 9:
				OutStringOrNull(out, count, page_label);
				break;
			case 10:
				if (has_ocr_dpi_used)
					OutInt32(out, count, ocr_dpi_used);
				else
					OutInt32Null(out, count);
				break;
			case 11:
				if (has_layer_agreement)
					OutDouble(out, count, layer_agreement);
				else
					OutDoubleNull(out, count);
				break;
			default:
				// DuckDB requests a row-id placeholder for cardinality-only scans.
				D_ASSERT(g.column_ids[col] == COLUMN_IDENTIFIER_ROW_ID);
				out.SetValue(count, Value::BIGINT(l.page_idx));
				break;
			}
		}
		count++;
	}
	output.SetChildCardinality(count);
}

//===--------------------------------------------------------------------===//
// Inspection suite: pdf_info / pdf_outline / pdf_attachments
//
// Read-only "folder census" functions. All three take the same files argument
// as read_pdf (single path or glob), run serially per file, and follow the
// strict-by-default failure contract: corrupt/missing/locked files throw unless
// the reader supports ignore_errors and the caller opts in. Poppler work stays inside the
// per-call PopplerMutex critical section.
//===--------------------------------------------------------------------===//
struct PdfInspectBindData : public TableFunctionData {
	vector<string> files;
	PdfOptions opt; // readers register only the options they honor
};

// Shared bind: resolve the file list and parse the password named parameter.
static unique_ptr<FunctionData> PdfInspectBindCommon(ClientContext &context, TableFunctionBindInput &input) {
	auto result = make_uniq<PdfInspectBindData>();
	result->files = ResolveFiles(context, StringValue::Get(input.inputs[0]));
	ParseNamed(input.named_parameters, result->opt);
	PdfCheckOcrPaths(context, result->opt);
	return std::move(result);
}

// Empty/missing metadata strings surface as NULL, never as ''.
// Trim leading/trailing ASCII whitespace from an XMP-extracted value.
static string TrimXmpValue(const string &s) {
	size_t a = 0, b = s.size();
	while (a < b && isspace((unsigned char)s[a])) {
		a++;
	}
	while (b > a && isspace((unsigned char)s[b - 1])) {
		b--;
	}
	return s.substr(a, b - a);
}

// Detection-only scan of an XMP metadata packet for a pdfaid:<key> value.
// Handles both the attribute form (pdfaid:part="2") and the element form
// (<pdfaid:part>2</pdfaid:part>) that both occur in the wild. Returns the
// trimmed value, or an empty string when the key is absent. No validation and
// no XML library — a corrupt packet simply yields no match.
static string ExtractPdfaId(const string &xmp, const string &key) {
	const string needle = "pdfaid:" + key;
	size_t pos = 0;
	while ((pos = xmp.find(needle, pos)) != string::npos) {
		// Skip closing tags like </pdfaid:part>.
		if (pos > 0 && xmp[pos - 1] == '/') {
			pos += needle.size();
			continue;
		}
		size_t p = pos + needle.size();
		while (p < xmp.size() && isspace((unsigned char)xmp[p])) {
			p++;
		}
		if (p < xmp.size() && xmp[p] == '=') {
			// Attribute form: pdfaid:key="value" or pdfaid:key='value'.
			p++;
			while (p < xmp.size() && isspace((unsigned char)xmp[p])) {
				p++;
			}
			if (p < xmp.size() && (xmp[p] == '"' || xmp[p] == '\'')) {
				char quote = xmp[p++];
				size_t end = xmp.find(quote, p);
				if (end != string::npos) {
					return TrimXmpValue(xmp.substr(p, end - p));
				}
			}
		} else if (p < xmp.size() && xmp[p] == '>') {
			// Element form: <pdfaid:key>value</pdfaid:key>.
			p++;
			size_t end = xmp.find('<', p);
			if (end != string::npos) {
				return TrimXmpValue(xmp.substr(p, end - p));
			}
		}
		pos += needle.size();
	}
	return string();
}

//===--------------------------------------------------------------------===//
// pdf_info  -> one row per file (identity + geometry + storage census)
//===--------------------------------------------------------------------===//
static const char *PageModeName(poppler::document::page_mode_enum mode);
static const char *PageLayoutName(poppler::document::page_layout_enum layout);
static const char *FormTypeName(int type);

struct PdfInfoState : public GlobalTableFunctionState {
	idx_t idx = 0;
	vector<column_t> column_ids;
	bool needs_geometry = false;
	bool needs_pdfa = false;
	bool needs_features = false;
	bool needs_ids = false;
	idx_t MaxThreads() const override {
		return 1;
	}
};

static unique_ptr<FunctionData> PdfInfoBind(ClientContext &context, TableFunctionBindInput &input,
                                            vector<LogicalType> &return_types, vector<Identifier> &names) {
	return_types = {LogicalType::VARCHAR,   LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR,
	                LogicalType::VARCHAR,   LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::TIMESTAMP,
	                LogicalType::TIMESTAMP, LogicalType::INTEGER, LogicalType::BOOLEAN, LogicalType::BOOLEAN,
	                LogicalType::VARCHAR,   LogicalType::DOUBLE,  LogicalType::DOUBLE,  LogicalType::BIGINT,
	                LogicalType::INTEGER,   LogicalType::VARCHAR, LogicalType::BOOLEAN, LogicalType::BOOLEAN,
	                LogicalType::BOOLEAN,   LogicalType::BOOLEAN, LogicalType::BOOLEAN, LogicalType::BOOLEAN,
	                LogicalType::BOOLEAN,   LogicalType::BOOLEAN, LogicalType::BOOLEAN, LogicalType::BOOLEAN,
	                LogicalType::VARCHAR,   LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR,
	                LogicalType::VARCHAR};
	names = {"file",
	         "title",
	         "author",
	         "subject",
	         "keywords",
	         "creator",
	         "producer",
	         "creation_date",
	         "mod_date",
	         "page_count",
	         "is_encrypted",
	         "is_linearized",
	         "pdf_version",
	         "width",
	         "height",
	         "file_size",
	         "pdfa_part",
	         "pdfa_conformance",
	         "is_locked",
	         "perm_print",
	         "perm_print_high_resolution",
	         "perm_change",
	         "perm_copy",
	         "perm_add_notes",
	         "perm_fill_forms",
	         "perm_accessibility",
	         "perm_assemble",
	         "has_javascript",
	         "form_type",
	         "page_mode",
	         "page_layout",
	         "permanent_id",
	         "update_id"};
	return PdfInspectBindCommon(context, input);
}

static unique_ptr<GlobalTableFunctionState> PdfInfoInit(ClientContext &, TableFunctionInitInput &input) {
	auto state = make_uniq<PdfInfoState>();
	state->column_ids = input.column_ids;
	for (auto column : state->column_ids) {
		state->needs_geometry |= column == 13 || column == 14;
		state->needs_pdfa |= column == 16 || column == 17;
		state->needs_features |= column == 27 || column == 28;
		state->needs_ids |= column == 31 || column == 32;
	}
	return std::move(state);
}

static void PdfInfoScan(ClientContext &context, TableFunctionInput &data_p, DataChunk &output) {
	std::lock_guard<std::recursive_mutex> poppler_guard(PopplerMutex());
	auto &bind = data_p.bind_data->Cast<PdfInspectBindData>();
	auto &st = data_p.global_state->Cast<PdfInfoState>();
	idx_t count = 0;
	while (count < STANDARD_VECTOR_SIZE && st.idx < bind.files.size()) {
		context.BlockingInterruptCheck();
		const auto &path = bind.files[st.idx++];
		string bytes;
		unique_ptr<poppler::document> doc;
		try {
			ReadAllBytes(context, path, bytes);
			doc = LoadDoc(bytes, bind.opt.password, path);
		} catch (const std::exception &) {
			context.BlockingInterruptCheck();
			if (!bind.opt.ignore_errors)
				throw;
			continue;
		}
		bool has_page_size = false, has_pdfa_part = false;
		double page_width = 0, page_height = 0;
		int32_t pdfa_part = 0;
		string pdfa_conformance;
		if (st.needs_geometry) {
			unique_ptr<poppler::page> page(doc->create_page(0));
			if (page) {
				auto rect = page->page_rect(poppler::media_box);
				page_width = rect.width();
				page_height = rect.height();
				has_page_size = true;
			}
		}
		if (st.needs_pdfa) {
			auto xmp = UStringToUtf8(doc->metadata());
			auto part_str = ExtractPdfaId(xmp, "part");
			if (!part_str.empty()) {
				try {
					size_t consumed = 0;
					pdfa_part = std::stoi(part_str, &consumed);
					has_pdfa_part = consumed == part_str.size();
				} catch (const std::exception &) {
					// Invalid identification metadata stays NULL.
				}
			}
			pdfa_conformance = ExtractPdfaId(xmp, "conformance");
		}
		std::string permanent_id, update_id;
		if (st.needs_ids)
			doc->get_pdf_id(&permanent_id, &update_id);
		bool has_features = true, javascript = false;
		int form_type = 0;
		if (st.needs_features) {
#if POPPLER_VERSION_MAJOR >= 25
			javascript = doc->has_javascript();
			form_type = static_cast<int>(doc->form_type());
#else
			has_features = PopplerLegacyDocumentFeatures(bytes, bind.opt.password, javascript, form_type);
#endif
		}
		static const char *metadata_keys[] = {"Title", "Author", "Subject", "Keywords", "Creator", "Producer"};
		static const poppler::permission_enum permissions[] = {
		    poppler::perm_print,         poppler::perm_print_high_resolution,
		    poppler::perm_change,        poppler::perm_copy,
		    poppler::perm_add_notes,     poppler::perm_fill_forms,
		    poppler::perm_accessibility, poppler::perm_assemble};
		for (idx_t col = 0; col < st.column_ids.size(); ++col) {
			auto &out = output.data[col];
			auto id = st.column_ids[col];
			if (id >= 1 && id <= 6) {
				OutStringOrNull(out, count, UStringToUtf8(doc->info_key(metadata_keys[id - 1])));
				continue;
			}
			if (id >= 19 && id <= 26) {
				OutBool(out, count, doc->has_permission(permissions[id - 19]));
				continue;
			}
			switch (id) {
			case 0:
				OutString(out, count, path);
				break;
			case 7:
				OutDateOrNull(out, count, doc->info_date_t("CreationDate"));
				break;
			case 8:
				OutDateOrNull(out, count, doc->info_date_t("ModDate"));
				break;
			case 9:
				OutInt32(out, count, doc->pages());
				break;
			case 10:
				OutBool(out, count, doc->is_encrypted());
				break;
			case 11:
				OutBool(out, count, doc->is_linearized());
				break;
			case 12: {
				int major = 0, minor = 0;
				doc->get_pdf_version(&major, &minor);
				OutString(out, count, to_string(major) + "." + to_string(minor));
				break;
			}
			case 13:
			case 14:
				if (has_page_size)
					OutDouble(out, count, id == 13 ? page_width : page_height);
				else
					OutDoubleNull(out, count);
				break;
			case 15:
				OutInt64(out, count, static_cast<int64_t>(bytes.size()));
				break;
			case 16:
				if (has_pdfa_part)
					OutInt32(out, count, pdfa_part);
				else
					OutInt32Null(out, count);
				break;
			case 17:
				OutStringOrNull(out, count, pdfa_conformance);
				break;
			case 18:
				OutBool(out, count, doc->is_locked());
				break;
			case 27:
				if (has_features)
					OutBool(out, count, javascript);
				else
					FlatVector::SetNull(out, count, true);
				break;
			case 28:
				if (has_features)
					OutString(out, count, FormTypeName(form_type));
				else
					OutStringNull(out, count);
				break;
			case 29:
				OutString(out, count, PageModeName(doc->page_mode()));
				break;
			case 30:
				OutString(out, count, PageLayoutName(doc->page_layout()));
				break;
			case 31:
				OutStringOrNull(out, count, permanent_id);
				break;
			case 32:
				OutStringOrNull(out, count, update_id);
				break;
			default:
				out.SetValue(count, Value::BIGINT(st.idx - 1));
				break;
			}
		}
		++count;
	}
	output.SetChildCardinality(count);
}

//===--------------------------------------------------------------------===//
// pdf_outline  -> one row per bookmark (depth-first document order)
//===--------------------------------------------------------------------===//
struct PdfOutlineRow {
	int ord = 0;   // 1-based, depth-first document order
	int depth = 0; // 1 = top level
	int page = 0;  // 1-based physical page; zero is SQL NULL
	string title;
};

// Depth-first walk over the toc tree. poppler's root() is a synthetic node;
// its children are the visible top-level bookmarks (depth 1).
static void OutlineWalk(const poppler::toc_item *item, int depth, int &ord, std::vector<PdfOutlineRow> &rows) {
	for (auto child : item->children()) {
		PdfOutlineRow row;
		row.ord = ++ord;
		row.depth = depth;
		row.title = UStringToUtf8(child->title());
		rows.push_back(std::move(row));
		OutlineWalk(child, depth + 1, ord, rows);
	}
}

struct PdfOutlineState : public GlobalTableFunctionState {
	idx_t file_idx = 0;
	idx_t row_idx = 0;
	string current_file;
	std::vector<PdfOutlineRow> rows; // materialized per file; doc is not kept
	idx_t MaxThreads() const override {
		return 1;
	}
};

//===--------------------------------------------------------------------===//
// pdf_structure -> one row per tagged structure element (depth-first)
//===--------------------------------------------------------------------===//
struct PdfStructureState : public GlobalTableFunctionState {
	idx_t file_idx = 0;
	idx_t row_idx = 0;
	string current_file;
	std::vector<pdf_qpdf::StructureElement> rows;
	idx_t MaxThreads() const override {
		return 1;
	}
};

static unique_ptr<FunctionData> PdfStructureBind(ClientContext &context, TableFunctionBindInput &input,
                                                 vector<LogicalType> &return_types, vector<Identifier> &names) {
	return_types = {LogicalType::VARCHAR,
	                LogicalType::INTEGER,
	                LogicalType::INTEGER,
	                LogicalType::INTEGER,
	                LogicalType::VARCHAR,
	                LogicalType::VARCHAR,
	                LogicalType::INTEGER,
	                LogicalType::VARCHAR,
	                LogicalType::VARCHAR,
	                LogicalType::VARCHAR,
	                LogicalType::LIST(LogicalType::INTEGER)};
	names = {"file", "ord", "depth", "parent_ord", "tag", "role", "page", "alt", "actual_text", "lang", "mcids"};
	return PdfInspectBindCommon(context, input);
}

static unique_ptr<GlobalTableFunctionState> PdfStructureInit(ClientContext &, TableFunctionInitInput &) {
	return make_uniq<PdfStructureState>();
}

static void PdfStructureScan(ClientContext &context, TableFunctionInput &data_p, DataChunk &output) {
	std::lock_guard<std::recursive_mutex> poppler_guard(PopplerMutex());
	auto &bind = data_p.bind_data->Cast<PdfInspectBindData>();
	auto &st = data_p.global_state->Cast<PdfStructureState>();
	idx_t count = 0;
	while (count < STANDARD_VECTOR_SIZE) {
		if (st.row_idx >= st.rows.size()) {
			if (st.file_idx >= bind.files.size()) {
				break;
			}
			st.rows.clear();
			st.row_idx = 0;
			st.current_file = bind.files[st.file_idx++];
			string bytes;
			try {
				ReadAllBytes(context, st.current_file, bytes);
				st.rows = pdf_qpdf::ReadStructure(bytes, bind.opt.password);
				int first_page = bind.opt.first_page > 0 ? bind.opt.first_page : 1;
				int last_page = bind.opt.last_page;
				if (last_page < 0) {
					last_page = NumericLimits<int>::Maximum();
				}
				st.rows.erase(std::remove_if(st.rows.begin(), st.rows.end(),
				                             [&](const pdf_qpdf::StructureElement &row) {
					                             return row.page > 0 && (row.page < first_page || row.page > last_page);
				                             }),
				              st.rows.end());
			} catch (const std::exception &) {
				if (!bind.opt.ignore_errors) {
					throw;
				}
				continue;
			}
			continue;
		}
		auto &row = st.rows[st.row_idx];
		OutString(output.data[0], count, st.current_file);
		OutInt32(output.data[1], count, row.ord);
		OutInt32(output.data[2], count, row.depth);
		if (row.parent_ord > 0) {
			OutInt32(output.data[3], count, row.parent_ord);
		} else {
			OutInt32Null(output.data[3], count);
		}
		OutString(output.data[4], count, row.tag);
		OutString(output.data[5], count, row.role);
		if (row.page > 0) {
			OutInt32(output.data[6], count, row.page);
		} else {
			OutInt32Null(output.data[6], count);
		}
		if (row.has_alt) {
			OutString(output.data[7], count, row.alt);
		} else {
			OutStringNull(output.data[7], count);
		}
		if (row.has_actual_text) {
			OutString(output.data[8], count, row.actual_text);
		} else {
			OutStringNull(output.data[8], count);
		}
		if (row.has_lang) {
			OutString(output.data[9], count, row.lang);
		} else {
			OutStringNull(output.data[9], count);
		}
		vector<Value> mcids;
		for (auto mcid : row.mcids) {
			mcids.emplace_back(Value::INTEGER(mcid));
		}
		output.SetValue(10, count, Value::LIST(LogicalType::INTEGER, std::move(mcids)));
		st.row_idx++;
		count++;
	}
	output.SetChildCardinality(count);
}

static unique_ptr<FunctionData> PdfOutlineBind(ClientContext &context, TableFunctionBindInput &input,
                                               vector<LogicalType> &return_types, vector<Identifier> &names) {
	return_types = {LogicalType::VARCHAR, LogicalType::INTEGER, LogicalType::INTEGER, LogicalType::VARCHAR,
	                LogicalType::INTEGER};
	names = {"file", "ord", "depth", "title", "page"};
	return PdfInspectBindCommon(context, input);
}

static unique_ptr<GlobalTableFunctionState> PdfOutlineInit(ClientContext &, TableFunctionInitInput &) {
	return make_uniq<PdfOutlineState>();
}

static void PdfOutlineScan(ClientContext &context, TableFunctionInput &data_p, DataChunk &output) {
	std::lock_guard<std::recursive_mutex> poppler_guard(PopplerMutex());
	auto &bind = data_p.bind_data->Cast<PdfInspectBindData>();
	auto &st = data_p.global_state->Cast<PdfOutlineState>();
	idx_t count = 0;
	while (count < STANDARD_VECTOR_SIZE) {
		if (st.row_idx >= st.rows.size()) {
			// advance to the next file; files without an outline yield no rows
			if (st.file_idx >= bind.files.size()) {
				break;
			}
			st.rows.clear();
			st.row_idx = 0;
			st.current_file = bind.files[st.file_idx++];
			string bytes;
			try {
				ReadAllBytes(context, st.current_file, bytes);
				auto doc = LoadDoc(bytes, bind.opt.password, st.current_file);
				unique_ptr<poppler::toc> toc(doc->create_toc());
				if (toc && toc->root()) {
					int ord = 0;
					OutlineWalk(toc->root(), 1, ord, st.rows);
				}
				try {
					auto pages = pdf_qpdf::ReadOutlinePages(bytes, bind.opt.password);
					if (pages.size() == st.rows.size()) {
						for (idx_t i = 0; i < st.rows.size(); i++) {
							st.rows[i].page = pages[i];
						}
					}
				} catch (const std::exception &) {
					// Poppler remains authoritative for rows; an unresolved qpdf pass means NULL pages.
				}
			} catch (const std::exception &) {
				if (!bind.opt.ignore_errors) {
					throw;
				}
				continue;
			}
			continue;
		}
		auto &row = st.rows[st.row_idx];
		OutString(output.data[0], count, st.current_file);
		OutInt32(output.data[1], count, row.ord);
		OutInt32(output.data[2], count, row.depth);
		OutString(output.data[3], count, row.title);
		if (row.page > 0) {
			OutInt32(output.data[4], count, row.page);
		} else {
			OutInt32Null(output.data[4], count);
		}
		st.row_idx++;
		count++;
	}
	output.SetChildCardinality(count);
}

//===--------------------------------------------------------------------===//
// pdf_attachments  -> one row per embedded file
//===--------------------------------------------------------------------===//
struct PdfAttachmentRow {
	string name;
	string description;
	int64_t size = -1; // poppler reports unknown size as < 0 -> NULL
	string mime_type;
	string data;
};

struct PdfAttachmentsState : public GlobalTableFunctionState {
	idx_t file_idx = 0;
	idx_t row_idx = 0;
	string current_file;
	std::vector<PdfAttachmentRow> rows; // materialized per file; doc is not kept
	idx_t MaxThreads() const override {
		return 1;
	}
};

static unique_ptr<FunctionData> PdfAttachmentsBind(ClientContext &context, TableFunctionBindInput &input,
                                                   vector<LogicalType> &return_types, vector<Identifier> &names) {
	return_types = {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR,
	                LogicalType::BIGINT,  LogicalType::VARCHAR, LogicalType::BLOB};
	names = {"file", "name", "description", "size", "mime_type", "data"};
	return PdfInspectBindCommon(context, input);
}

static unique_ptr<GlobalTableFunctionState> PdfAttachmentsInit(ClientContext &, TableFunctionInitInput &) {
	return make_uniq<PdfAttachmentsState>();
}

static void PdfAttachmentsScan(ClientContext &context, TableFunctionInput &data_p, DataChunk &output) {
	std::lock_guard<std::recursive_mutex> poppler_guard(PopplerMutex());
	auto &bind = data_p.bind_data->Cast<PdfInspectBindData>();
	auto &st = data_p.global_state->Cast<PdfAttachmentsState>();
	idx_t count = 0;
	while (count < STANDARD_VECTOR_SIZE) {
		if (st.row_idx >= st.rows.size()) {
			// advance to the next file; files without attachments yield no rows
			if (st.file_idx >= bind.files.size()) {
				break;
			}
			st.rows.clear();
			st.row_idx = 0;
			st.current_file = bind.files[st.file_idx++];
			string bytes;
			ReadAllBytes(context, st.current_file, bytes);
			auto doc = LoadDoc(bytes, bind.opt.password, st.current_file);
			// embedded_file objects are owned by the document — copy everything
			// out while the document is alive.
			for (auto attachment : doc->embedded_files()) {
				if (!attachment || !attachment->is_valid()) {
					continue;
				}
				PdfAttachmentRow row;
				// name() (not unicodeName()): CI's poppler predates unicodeName, and
				// name() exists across all pinned poppler versions.
				row.name = attachment->name();
				row.description = UStringToUtf8(attachment->description());
				row.size = (int64_t)attachment->size();
				row.mime_type = attachment->mime_type();
				auto payload = attachment->data();
				row.data = string(payload.begin(), payload.end());
				st.rows.push_back(std::move(row));
			}
			continue;
		}
		auto &row = st.rows[st.row_idx];
		OutString(output.data[0], count, st.current_file);
		OutStringOrNull(output.data[1], count, row.name);
		OutStringOrNull(output.data[2], count, row.description);
		if (row.size < 0) {
			OutInt64Null(output.data[3], count);
		} else {
			OutInt64(output.data[3], count, row.size);
		}
		OutStringOrNull(output.data[4], count, row.mime_type);
		OutBlob(output.data[5], count, row.data);
		st.row_idx++;
		count++;
	}
	output.SetChildCardinality(count);
}

//===--------------------------------------------------------------------===//
// pdf_revisions -> one row per PDF revision (oldest first)
//
// PDFs support incremental updates: editors append a new xref + trailer +
// %%EOF rather than rewriting the file. Trailers chain via /Prev (byte offset
// of the previous xref). Each chain entry is one "revision"; revision 0 is the
// original document, later indexes are appended updates.
//
// Implemented by scanning the raw bytes for startxref/%%EOF sections and
// walking the trailer /Prev chain. qpdf's QPDF::processFile merges revisions
// into one logical document (getXRefTable is the final table only), so it does
// not expose a clean multi-revision enumeration API — byte-level parsing is
// the right tool for this forensic signal. Handles classic xref tables and
// PDF 1.5+ xref streams (/Type /XRef). Password is accepted for API parity
// with the rest of the inspection suite (trailers are plaintext even when
// streams are encrypted).
//===--------------------------------------------------------------------===//
struct PdfRevisionRow {
	int32_t revision_index = 0;
	int64_t startxref_offset = 0;
	int64_t eof_offset = 0;
	int64_t size_bytes = 0;
	bool is_incremental = false;
};

struct PdfStartxrefSection {
	int64_t xref_offset = 0; // value after the startxref keyword
	int64_t eof_offset = 0;  // byte offset just past this section's %%EOF
	size_t kw_pos = 0;       // offset of the "startxref" keyword
};

static bool PdfIsAsciiSpace(unsigned char c) {
	return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\0';
}

// Locate every startxref <offset> %%EOF section in document order.
static vector<PdfStartxrefSection> PdfFindStartxrefSections(const string &bytes) {
	vector<PdfStartxrefSection> out;
	const string needle = "startxref";
	size_t pos = 0;
	while (pos < bytes.size()) {
		size_t found = bytes.find(needle, pos);
		if (found == string::npos) {
			break;
		}
		// Keyword boundary: start of buffer or preceding whitespace.
		if (found > 0 && !PdfIsAsciiSpace((unsigned char)bytes[found - 1])) {
			pos = found + 1;
			continue;
		}
		size_t i = found + needle.size();
		while (i < bytes.size() && PdfIsAsciiSpace((unsigned char)bytes[i])) {
			i++;
		}
		if (i >= bytes.size() || !std::isdigit((unsigned char)bytes[i])) {
			pos = found + 1;
			continue;
		}
		int64_t xref_off = 0;
		while (i < bytes.size() && std::isdigit((unsigned char)bytes[i])) {
			xref_off = xref_off * 10 + (bytes[i] - '0');
			i++;
		}
		while (i < bytes.size() && PdfIsAsciiSpace((unsigned char)bytes[i])) {
			i++;
		}
		if (i + 5 > bytes.size() || bytes.compare(i, 5, "%%EOF") != 0) {
			pos = found + 1;
			continue;
		}
		i += 5;
		// Optional single CRLF / LF after %%EOF is still part of this revision.
		if (i < bytes.size() && bytes[i] == '\r') {
			i++;
		}
		if (i < bytes.size() && bytes[i] == '\n') {
			i++;
		}
		PdfStartxrefSection sec;
		sec.xref_offset = xref_off;
		sec.eof_offset = (int64_t)i;
		sec.kw_pos = found;
		out.push_back(sec);
		pos = i;
	}
	return out;
}

// Scan a trailer-like dictionary byte range for `/Prev <int>`.
// Returns true when /Prev is present.
static bool PdfDictGetPrev(const string &bytes, size_t dict_start, size_t dict_end, int64_t &prev_out) {
	if (dict_end <= dict_start || dict_end > bytes.size()) {
		return false;
	}
	const string region = bytes.substr(dict_start, dict_end - dict_start);
	size_t p = 0;
	while (p < region.size()) {
		size_t found = region.find("/Prev", p);
		if (found == string::npos) {
			return false;
		}
		// Ensure "/Prev" is a name token (not /Previously...).
		size_t after = found + 5;
		if (after < region.size()) {
			unsigned char c = (unsigned char)region[after];
			// PDF name continues with regular characters; whitespace or delimiter ends it.
			if (!PdfIsAsciiSpace(c) && c != '/' && c != '[' && c != ']' && c != '<' && c != '>' && c != '(' &&
			    c != ')' && c != '{' && c != '}' && c != '%') {
				p = found + 1;
				continue;
			}
		}
		size_t i = after;
		while (i < region.size() && PdfIsAsciiSpace((unsigned char)region[i])) {
			i++;
		}
		if (i >= region.size() || !std::isdigit((unsigned char)region[i])) {
			p = found + 1;
			continue;
		}
		int64_t v = 0;
		while (i < region.size() && std::isdigit((unsigned char)region[i])) {
			v = v * 10 + (region[i] - '0');
			i++;
		}
		prev_out = v;
		return true;
	}
	return false;
}

// Given a startxref offset, locate the trailer dictionary (classic) or the
// xref-stream dictionary (PDF 1.5+) and read /Prev when present.
static bool PdfReadPrevAtXref(const string &bytes, int64_t xref_offset, int64_t &prev_out) {
	if (xref_offset < 0 || (size_t)xref_offset >= bytes.size()) {
		return false;
	}
	const size_t off = (size_t)xref_offset;

	// Classic cross-reference table: "xref" ... "trailer" << ... >>
	if (off + 4 <= bytes.size() && bytes.compare(off, 4, "xref") == 0) {
		// "xref" must be a keyword (end boundary).
		bool classic_ok = (off + 4 >= bytes.size()) || PdfIsAsciiSpace((unsigned char)bytes[off + 4]);
		if (classic_ok) {
			size_t search_from = off + 4;
			// Stay inside a reasonable window before the matching startxref keyword.
			size_t search_limit = std::min(bytes.size(), off + 2 * 1024 * 1024);
			while (search_from < search_limit) {
				size_t tpos = bytes.find("trailer", search_from);
				if (tpos == string::npos || tpos >= search_limit) {
					break;
				}
				if (tpos > 0 && !PdfIsAsciiSpace((unsigned char)bytes[tpos - 1])) {
					search_from = tpos + 1;
					continue;
				}
				size_t after = tpos + 7;
				if (after < bytes.size() && !PdfIsAsciiSpace((unsigned char)bytes[after]) && bytes[after] != '<') {
					search_from = tpos + 1;
					continue;
				}
				size_t d0 = bytes.find("<<", tpos);
				if (d0 == string::npos || d0 >= search_limit) {
					break;
				}
				// Match nested dict depth for the trailer dictionary.
				size_t i = d0;
				int depth = 0;
				size_t d1 = string::npos;
				while (i + 1 < bytes.size() && i < search_limit) {
					if (bytes[i] == '<' && bytes[i + 1] == '<') {
						depth++;
						i += 2;
						continue;
					}
					if (bytes[i] == '>' && bytes[i + 1] == '>') {
						depth--;
						i += 2;
						if (depth == 0) {
							d1 = i;
							break;
						}
						continue;
					}
					i++;
				}
				if (d1 == string::npos) {
					search_from = tpos + 1;
					continue;
				}
				return PdfDictGetPrev(bytes, d0, d1, prev_out);
			}
			return false;
		}
	}

	// XRef stream: object dictionary with /Type /XRef and optional /Prev.
	size_t search_limit = std::min(bytes.size(), off + 256 * 1024);
	size_t d0 = bytes.find("<<", off);
	if (d0 == string::npos || d0 >= search_limit) {
		return false;
	}
	size_t i = d0;
	int depth = 0;
	size_t d1 = string::npos;
	while (i + 1 < bytes.size() && i < search_limit) {
		if (bytes[i] == '<' && bytes[i + 1] == '<') {
			depth++;
			i += 2;
			continue;
		}
		if (bytes[i] == '>' && bytes[i + 1] == '>') {
			depth--;
			i += 2;
			if (depth == 0) {
				d1 = i;
				break;
			}
			continue;
		}
		i++;
	}
	if (d1 == string::npos) {
		return false;
	}
	// Prefer dictionaries that look like xref streams (/Type /XRef), but still
	// accept /Prev from the first dict at this offset when Type is omitted.
	const string dict = bytes.substr(d0, d1 - d0);
	if (dict.find("/XRef") == string::npos && dict.find("/Prev") == string::npos) {
		return false;
	}
	return PdfDictGetPrev(bytes, d0, d1, prev_out);
}

// Enumerate revisions oldest-first by walking the trailer /Prev chain from the
// last startxref section. Falls back to every startxref/%%EOF pair in file
// order when the chain cannot be reconstructed.
static vector<PdfRevisionRow> EnumeratePdfRevisions(const string &bytes) {
	vector<PdfRevisionRow> rows;
	auto sections = PdfFindStartxrefSections(bytes);
	if (sections.empty()) {
		return rows;
	}

	// Map xref offset -> section (last occurrence wins — matches the final view).
	std::map<int64_t, PdfStartxrefSection> by_xref;
	for (auto &s : sections) {
		by_xref[s.xref_offset] = s;
	}

	// Walk /Prev from the last section in the file.
	vector<PdfStartxrefSection> chain;
	std::set<int64_t> seen;
	int64_t cur = sections.back().xref_offset;
	while (true) {
		if (seen.count(cur)) {
			break; // cycle guard
		}
		seen.insert(cur);
		auto it = by_xref.find(cur);
		if (it == by_xref.end()) {
			// Chain points at an xref we did not observe via startxref — stop.
			break;
		}
		chain.push_back(it->second);
		int64_t prev = -1;
		if (!PdfReadPrevAtXref(bytes, cur, prev)) {
			break;
		}
		if (prev < 0) {
			break;
		}
		cur = prev;
	}

	// chain is newest-first; reverse to oldest-first.
	if (chain.empty()) {
		// Fallback: all sections in document order.
		chain = sections;
	} else {
		std::reverse(chain.begin(), chain.end());
	}

	rows.reserve(chain.size());
	for (size_t i = 0; i < chain.size(); i++) {
		PdfRevisionRow row;
		row.revision_index = (int32_t)i;
		row.startxref_offset = chain[i].xref_offset;
		row.eof_offset = chain[i].eof_offset;
		int64_t prev_eof = (i == 0) ? 0 : chain[i - 1].eof_offset;
		row.size_bytes = row.eof_offset - prev_eof;
		if (row.size_bytes < 0) {
			row.size_bytes = 0;
		}
		row.is_incremental = (i > 0);
		rows.push_back(row);
	}
	return rows;
}

struct PdfRevisionsState : public GlobalTableFunctionState {
	string current_file;
	idx_t file_idx = 0;
	idx_t row_idx = 0;
	std::vector<PdfRevisionRow> rows;
	idx_t MaxThreads() const override {
		return 1;
	}
};

static unique_ptr<FunctionData> PdfRevisionsBind(ClientContext &context, TableFunctionBindInput &input,
                                                 vector<LogicalType> &return_types, vector<Identifier> &names) {
	return_types = {LogicalType::INTEGER, LogicalType::BIGINT,  LogicalType::BIGINT,
	                LogicalType::BIGINT,  LogicalType::BOOLEAN, LogicalType::VARCHAR};
	names = {"revision_index", "startxref_offset", "eof_offset", "size_bytes", "is_incremental", "filename"};
	return PdfInspectBindCommon(context, input);
}

static unique_ptr<GlobalTableFunctionState> PdfRevisionsInit(ClientContext &, TableFunctionInitInput &) {
	return make_uniq<PdfRevisionsState>();
}

static void PdfRevisionsScan(ClientContext &context, TableFunctionInput &data_p, DataChunk &output) {
	auto &bind = data_p.bind_data->Cast<PdfInspectBindData>();
	auto &st = data_p.global_state->Cast<PdfRevisionsState>();
	idx_t count = 0;
	while (count < STANDARD_VECTOR_SIZE) {
		if (st.row_idx >= st.rows.size()) {
			if (st.file_idx >= bind.files.size()) {
				break;
			}
			st.rows.clear();
			st.row_idx = 0;
			string path = bind.files[st.file_idx++];
			st.current_file = path;
			string bytes;
			ReadAllBytes(context, path, bytes);
			// Password is accepted for API parity; trailers sit outside encrypted
			// streams so revision discovery does not require decryption. Skip
			// LoadDoc so a structured incremental tail remains visible even when
			// the body is damaged.
			(void)bind.opt.password;
			if (bytes.size() < 5 || bytes.compare(0, 5, "%PDF-") != 0) {
				// Tolerate leading junk (see garbage_header.pdf) by searching.
				size_t magic = bytes.find("%PDF-");
				if (magic == string::npos) {
					throw IOException("pdf_revisions: '%s' is not a PDF (missing %%PDF- header)", path);
				}
			}
			st.rows = EnumeratePdfRevisions(bytes);
			if (st.rows.empty()) {
				throw IOException("pdf_revisions: '%s' has no startxref/%%EOF revision markers", path);
			}
			continue;
		}
		auto &row = st.rows[st.row_idx];
		OutInt32(output.data[0], count, row.revision_index);
		OutInt64(output.data[1], count, row.startxref_offset);
		OutInt64(output.data[2], count, row.eof_offset);
		OutInt64(output.data[3], count, row.size_bytes);
		OutBool(output.data[4], count, row.is_incremental);
		OutString(output.data[5], count, st.current_file);
		st.row_idx++;
		count++;
	}
	output.SetChildCardinality(count);
}

//===--------------------------------------------------------------------===//
// read_pdf_words  -> one row per word with bbox + font (layout/table substrate)
//
// Extra columns (app-LOC killers for mark / detect packs):
//   line        — 1-based geometric line id within the page (vertical-overlap
//                 clustering, same rule as read_pdf_elements). Enables equi-join
//                 of words→lines and string_agg line rebuild without a second
//                 Poppler walk or DIY y_key clustering.
//   page_width  — crop-box width in points for the word's page (matches
//   page_height    read_pdf width/height; no max-bbox geometry hacks).
//===--------------------------------------------------------------------===//
struct ReadPdfWordsBindData : public TableFunctionData {
	vector<string> files;
	PdfOptions opt;
};

static unique_ptr<FunctionData> ReadPdfWordsBind(ClientContext &context, TableFunctionBindInput &input,
                                                 vector<LogicalType> &return_types, vector<Identifier> &names) {
	auto result = make_uniq<ReadPdfWordsBindData>();
	result->files = ResolveFiles(context, StringValue::Get(input.inputs[0]));
	ParseNamed(input.named_parameters, result->opt);
	PdfCheckOcrPaths(context, result->opt);
	return_types = {LogicalType::VARCHAR, LogicalType::INTEGER, LogicalType::VARCHAR, LogicalType::DOUBLE,
	                LogicalType::DOUBLE,  LogicalType::DOUBLE,  LogicalType::DOUBLE,  LogicalType::VARCHAR,
	                LogicalType::DOUBLE,  LogicalType::VARCHAR, LogicalType::DOUBLE,  LogicalType::INTEGER,
	                LogicalType::INTEGER, LogicalType::DOUBLE,  LogicalType::DOUBLE,  LogicalType::VARCHAR};
	names = {"filename",  "page",   "word",       "x0",   "y0",           "x1",         "y1",          "font_name",
	         "font_size", "source", "confidence", "line", "column_index", "page_width", "page_height", "label"};
	return std::move(result);
}

struct ReadPdfWordsState : public GlobalTableFunctionState {
	idx_t file_idx = 0;
	int page_idx = 0;
	int page_count = 0;
	int last_page_0 = 0;
	idx_t word_idx = 0;
	string file_bytes;
	unique_ptr<poppler::document> doc;
	std::vector<MergedTextBox> boxes;
	std::vector<OcrWord> ocr_boxes;
	// Parallel to boxes / ocr_boxes (whichever is active for the page).
	std::vector<int32_t> line_ids;
	std::vector<int32_t> column_ids;
	double page_width = 0.0;
	double page_height = 0.0;
	string page_label;
	bool has_page_labels = false;
	bool page_is_ocr = false;
	string current_file;
	idx_t MaxThreads() const override {
		return 1;
	}
};

// Geometric line ids for a page of word bboxes. Same vertical-overlap rule as
// Word grouping for read_pdf_words. Both the line id and the
// column id come from the shared layout engine, so `line` means the same thing
// here, in read_pdf_lines and in read_pdf_elements: words that share a line of
// a column. Grouping words by vertical overlap alone — which is what this used
// to do — fuses the two halves of a multi-column page into one line.
struct WordGrouping {
	std::vector<int32_t> line;   // 1-based, reading order; 0 for blank boxes
	std::vector<int32_t> column; // 0-based, left to right
};

// `words` and `origin` are parallel and hold only the boxes that carry glyphs;
// the result is scattered back out to `total` entries so callers can index it
// by their own box index.
static WordGrouping GroupLayoutWords(const std::vector<LayoutWord> &words, const std::vector<size_t> &origin,
                                     size_t total, double page_width, double page_height) {
	WordGrouping out;
	out.line.assign(total, 0);
	out.column.assign(total, 0);
	std::vector<std::pair<double, double>> gutters;
	auto bands = LayoutColumnBands(words, page_width, page_height, &gutters);
	auto lines = LayoutLineIds(words, bands, gutters);
	for (size_t i = 0; i < origin.size(); i++) {
		out.line[origin[i]] = lines[i];
		out.column[origin[i]] = bands[i];
	}
	return out;
}

static WordGrouping GroupWordsNative(const std::vector<MergedTextBox> &boxes, double page_width, double page_height) {
	auto words = LayoutWordsFromBoxes(boxes);
	std::vector<size_t> origin;
	origin.reserve(boxes.size());
	for (size_t i = 0; i < boxes.size(); i++) {
		origin.push_back(i);
	}
	return GroupLayoutWords(words, origin, boxes.size(), page_width, page_height);
}

static WordGrouping GroupWordsOcr(const std::vector<OcrWord> &ocr, double page_width, double page_height) {
	std::vector<LayoutWord> words;
	std::vector<size_t> origin;
	words.reserve(ocr.size());
	origin.reserve(ocr.size());
	for (size_t i = 0; i < ocr.size(); i++) {
		if (!pdf_ocr::HasGlyphs(ocr[i].text)) {
			continue;
		}
		LayoutWord w;
		w.x0 = ocr[i].x0;
		w.y0 = ocr[i].y0;
		w.x1 = ocr[i].x1;
		w.y1 = ocr[i].y1;
		w.font_size = 0.0; // OCR reports no font; every word votes on the gutters
		w.text = ocr[i].text;
		words.push_back(std::move(w));
		origin.push_back(i);
	}
	return GroupLayoutWords(words, origin, ocr.size(), page_width, page_height);
}

static void WordsOpenFile(ClientContext &context, const ReadPdfWordsBindData &bind, ReadPdfWordsState &g) {
	std::lock_guard<std::recursive_mutex> poppler_guard(PopplerMutex());
	g.current_file = bind.files[g.file_idx];
	ReadAllBytes(context, g.current_file, g.file_bytes);
	g.doc = LoadDoc(g.file_bytes, bind.opt.password, g.current_file);
	g.has_page_labels = pdf_qpdf::HasPageLabels(g.file_bytes, bind.opt.password);
	g.page_count = g.doc->pages();
	g.page_idx = bind.opt.first_page > 0 ? bind.opt.first_page - 1 : 0;
	g.last_page_0 = bind.opt.last_page < 0 ? g.page_count : MinValue<int>(bind.opt.last_page, g.page_count);
	g.boxes.clear();
	g.ocr_boxes.clear();
	g.line_ids.clear();
	g.column_ids.clear();
	g.page_width = 0.0;
	g.page_height = 0.0;
	g.page_label.clear();
	g.page_is_ocr = false;
	g.word_idx = 0;
}

static bool WordsLoadPage(ReadPdfWordsState &g, const PdfOptions &opt) {
	std::lock_guard<std::recursive_mutex> poppler_guard(PopplerMutex());
	g.boxes.clear();
	g.ocr_boxes.clear();
	g.line_ids.clear();
	g.column_ids.clear();
	g.page_width = 0.0;
	g.page_height = 0.0;
	g.page_label.clear();
	g.page_is_ocr = false;
	g.word_idx = 0;
	if (g.page_idx >= g.last_page_0) {
		return false;
	}
	unique_ptr<poppler::page> page(g.doc->create_page(g.page_idx));
	if (page) {
		auto poppler_label = UStringToUtf8(page->label());
		// Dimensions and word boxes both follow the rotated display page.
		auto dimensions = PageDisplayDimensions(*page);
		g.page_width = dimensions.first;
		g.page_height = dimensions.second;
		if (g.has_page_labels) {
			g.page_label = std::move(poppler_label);
		}
		g.page_is_ocr = LoadWordsForPage(page.get(), opt, g.boxes, g.ocr_boxes);
		auto grouping = g.page_is_ocr ? GroupWordsOcr(g.ocr_boxes, g.page_width, g.page_height)
		                              : GroupWordsNative(g.boxes, g.page_width, g.page_height);
		g.line_ids = std::move(grouping.line);
		g.column_ids = std::move(grouping.column);
	}
	return true;
}

static unique_ptr<GlobalTableFunctionState> ReadPdfWordsInit(ClientContext &context, TableFunctionInitInput &input) {
	auto &bind = input.bind_data->Cast<ReadPdfWordsBindData>();
	auto g = make_uniq<ReadPdfWordsState>();
	if (!bind.files.empty()) {
		WordsOpenFile(context, bind, *g);
		WordsLoadPage(*g, bind.opt);
	}
	return std::move(g);
}

static void ReadPdfWordsScan(ClientContext &context, TableFunctionInput &data_p, DataChunk &output) {
	auto &bind = data_p.bind_data->Cast<ReadPdfWordsBindData>();
	auto &g = data_p.global_state->Cast<ReadPdfWordsState>();
	idx_t count = 0;
	while (count < STANDARD_VECTOR_SIZE) {
		if (!g.doc) {
			break;
		}
		bool page_done = g.page_is_ocr ? (g.word_idx >= g.ocr_boxes.size()) : (g.word_idx >= g.boxes.size());
		if (page_done) {
			// advance page, then file
			g.page_idx++;
			if (g.page_idx >= g.last_page_0) {
				g.file_idx++;
				if (g.file_idx >= bind.files.size()) {
					g.doc.reset();
					break;
				}
				WordsOpenFile(context, bind, g);
			}
			WordsLoadPage(g, bind.opt);
			continue;
		}
		OutString(output.data[0], count, g.current_file);
		OutInt32(output.data[1], count, g.page_idx + 1);
		if (g.page_is_ocr) {
			auto &w = g.ocr_boxes[g.word_idx];
			OutString(output.data[2], count, w.text);
			OutDouble(output.data[3], count, w.x0);
			OutDouble(output.data[4], count, w.y0);
			OutDouble(output.data[5], count, w.x1);
			OutDouble(output.data[6], count, w.y1);
			OutStringNull(output.data[7], count); // font_name NULL for OCR
			OutDoubleNull(output.data[8], count); // font_size NULL for OCR
			OutString(output.data[9], count, "ocr");
			OutDouble(output.data[10], count, w.confidence);
		} else {
			auto &b = g.boxes[g.word_idx];
			OutString(output.data[2], count, b.text);
			OutDouble(output.data[3], count, b.x0);
			OutDouble(output.data[4], count, b.y0);
			OutDouble(output.data[5], count, b.x1);
			OutDouble(output.data[6], count, b.y1);
			if (b.has_font) {
				OutString(output.data[7], count, b.font_name);
				OutDouble(output.data[8], count, b.font_size);
			} else {
				OutStringNull(output.data[7], count);
				OutDoubleNull(output.data[8], count);
			}
			OutString(output.data[9], count, "text");
			OutDoubleNull(output.data[10], count); // NULL confidence for native
		}
		// line / column / page geometry (always set when the page loaded)
		int32_t line_no = (g.word_idx < g.line_ids.size()) ? g.line_ids[g.word_idx] : 0;
		int32_t column_no = (g.word_idx < g.column_ids.size()) ? g.column_ids[g.word_idx] : 0;
		OutInt32(output.data[11], count, line_no);
		OutInt32(output.data[12], count, column_no);
		OutDouble(output.data[13], count, g.page_width);
		OutDouble(output.data[14], count, g.page_height);
		OutStringOrNull(output.data[15], count, g.page_label);
		g.word_idx++;
		count++;
	}
	output.SetChildCardinality(count);
}

//===--------------------------------------------------------------------===//
// read_pdf_lines  -> one row per layout-preserving line of text
// (analog to the community `read_lines` extension, but PDF-aware). Splits each
// page's extracted text on newlines; honors the same `layout` knob as read_pdf.
//===--------------------------------------------------------------------===//
struct ReadPdfLinesBindData : public TableFunctionData {
	vector<string> files;
	PdfOptions opt;
};

static unique_ptr<FunctionData> ReadPdfLinesBind(ClientContext &context, TableFunctionBindInput &input,
                                                 vector<LogicalType> &return_types, vector<Identifier> &names) {
	auto result = make_uniq<ReadPdfLinesBindData>();
	result->files = ResolveFiles(context, StringValue::Get(input.inputs[0]));
	ParseNamed(input.named_parameters, result->opt);
	PdfCheckOcrPaths(context, result->opt);
	return_types = {LogicalType::VARCHAR, LogicalType::INTEGER, LogicalType::INTEGER, LogicalType::VARCHAR,
	                LogicalType::VARCHAR};
	names = {"filename", "page", "line", "text", "label"};
	return std::move(result);
}

struct ReadPdfLinesState : public GlobalTableFunctionState {
	idx_t file_idx = 0;
	int page_idx = 0; // 0-based
	int page_count = 0;
	int last_page_0 = 0;
	idx_t line_idx = 0;
	string file_bytes;
	unique_ptr<poppler::document> doc;
	vector<string> lines;
	string current_file;
	string page_label;
	bool has_page_labels = false;
	idx_t MaxThreads() const override {
		return 1;
	}
};

static void LinesOpenFile(ClientContext &context, const ReadPdfLinesBindData &bind, ReadPdfLinesState &g) {
	std::lock_guard<std::recursive_mutex> poppler_guard(PopplerMutex());
	g.current_file = bind.files[g.file_idx];
	ReadAllBytes(context, g.current_file, g.file_bytes);
	g.doc = LoadDoc(g.file_bytes, bind.opt.password, g.current_file);
	g.has_page_labels = pdf_qpdf::HasPageLabels(g.file_bytes, bind.opt.password);
	g.page_count = g.doc->pages();
	g.page_idx = bind.opt.first_page > 0 ? bind.opt.first_page - 1 : 0;
	g.last_page_0 = bind.opt.last_page < 0 ? g.page_count : MinValue<int>(bind.opt.last_page, g.page_count);
	g.lines.clear();
	g.line_idx = 0;
	g.page_label.clear();
}

static bool LinesLoadPage(ReadPdfLinesState &g, const PdfOptions &opt) {
	std::lock_guard<std::recursive_mutex> poppler_guard(PopplerMutex());
	g.lines.clear();
	g.line_idx = 0;
	g.page_label.clear();
	if (g.page_idx >= g.last_page_0) {
		return false;
	}
	const bool auto_layout = LayoutIsAuto(opt.layout);
	auto layout = LayoutFromString(opt.layout, false);
	unique_ptr<poppler::page> page(g.doc->create_page(g.page_idx));
	if (page) {
		auto poppler_label = UStringToUtf8(page->label());
		if (g.has_page_labels) {
			g.page_label = std::move(poppler_label);
		}
		// 'auto' takes the geometry engine, so a line here is the same object a
		// read_pdf_words `line` id names, except that a line ending in a hyphen is
		// joined to the next line of its column. The poppler modes still split rendered
		// page text on newlines, which is why their line numbers can disagree on
		// a multi-column page.
		string text = auto_layout ? LayoutPageText(LayoutWordsFromBoxes(MergeSpacelessBoxes(
		                                               page->text_list(poppler::page::text_list_include_font))),
		                                           page->page_rect().width(), page->page_rect().height())
		                          : PopplerPageText(*page, layout);
		bool has_native = pdf_ocr::HasGlyphs(text);
		if (opt.force_ocr || (opt.auto_ocr && AutoOcrWantsPageText(page.get(), text))) {
			auto recognized = OcrPageResult(page.get(), opt, !opt.force_ocr || has_native);
			const bool ocr_adds =
			    opt.force_ocr || !has_native || GlyphCount(recognized.text) > ReadableGlyphCount(text);
			if (ocr_adds && pdf_ocr::HasGlyphs(recognized.text))
				text = std::move(recognized.text);
		}
		size_t start = 0;
		while (start <= text.size()) {
			size_t nl = text.find('\n', start);
			if (nl == string::npos) {
				g.lines.push_back(text.substr(start));
				break;
			}
			g.lines.push_back(text.substr(start, nl - start));
			start = nl + 1;
		}
		// Drop trailing empty/whitespace-only lines so a page does not emit a
		// run of blank rows; interior blank lines are preserved as-is.
		while (!g.lines.empty() && g.lines.back().find_first_not_of(" \t\r\f\v") == string::npos) {
			g.lines.pop_back();
		}
	}
	return true;
}

static unique_ptr<GlobalTableFunctionState> ReadPdfLinesInit(ClientContext &context, TableFunctionInitInput &input) {
	auto &bind = input.bind_data->Cast<ReadPdfLinesBindData>();
	auto g = make_uniq<ReadPdfLinesState>();
	if (!bind.files.empty()) {
		LinesOpenFile(context, bind, *g);
		LinesLoadPage(*g, bind.opt);
	}
	return std::move(g);
}

static void ReadPdfLinesScan(ClientContext &context, TableFunctionInput &data_p, DataChunk &output) {
	auto &bind = data_p.bind_data->Cast<ReadPdfLinesBindData>();
	auto &g = data_p.global_state->Cast<ReadPdfLinesState>();
	idx_t count = 0;
	while (count < STANDARD_VECTOR_SIZE) {
		if (!g.doc) {
			break;
		}
		if (g.line_idx >= g.lines.size()) {
			g.page_idx++;
			if (g.page_idx >= g.last_page_0) {
				g.file_idx++;
				if (g.file_idx >= bind.files.size()) {
					g.doc.reset();
					break;
				}
				LinesOpenFile(context, bind, g);
			}
			LinesLoadPage(g, bind.opt);
			continue;
		}
		OutString(output.data[0], count, g.current_file);
		OutInt32(output.data[1], count, g.page_idx + 1);
		OutInt32(output.data[2], count, (int32_t)g.line_idx + 1);
		OutString(output.data[3], count, g.lines[g.line_idx]);
		OutStringOrNull(output.data[4], count, g.page_label);
		g.line_idx++;
		count++;
	}
	output.SetChildCardinality(count);
}

//===--------------------------------------------------------------------===//
// read_pdf_elements -> one row per layout element
//   (file, page_number, element_idx, element_type, text, font_size,
//    bbox_x0, bbox_y0, bbox_x1, bbox_y1, font_name)
//
// Deterministic geometry over the shared native/OCR word source
// (page::text_list with font info, or tesseract boxes). Pipeline: words -> lines -> blocks
// -> classified elements. All thresholds live in the named constants
// below; the rules are the spec.
//
// SEGMENTATION CONTRACT
//  1. LINE CLUSTERING: delegated to the shared layout engine. Words are
//     grouped into reading columns, then into lines within a column by
//     vertical overlap of at least ELEM_LINE_OVERLAP_MIN_RATIO of the shorter
//     of the two heights; words within a line are ordered by x0 and joined
//     with spaces, and columns are emitted left to right. Multi-column pages
//     no longer merge words from different columns into one line.
//  2. BLOCK SEGMENTATION: lines in top-down order start a new block when
//     any of these fire:
//       a. GAP BREAK: vertical gap (line.y0 - prev.y1) exceeds
//          ELEM_BLOCK_GAP_RATIO x the median line height on the page;
//       b. FONT BREAK: the line's dominant font size differs from the
//          previous line's by more than ELEM_FONT_CHANGE_RATIO
//          (relative to the previous line's size);
//       c. LIST BREAK: the line begins with a list marker (see rule 4)
//          — every list item becomes its own block regardless of gaps.
//  3. BODY SIZE: native pages use the document's modal font size weighted by
//     character count; OCR pages use their median line height as the baseline.
//
// CLASSIFICATION CONTRACT (first match wins, in this order)
//  4. heading    : EITHER (a) block's dominant font size >=
//                  ELEM_HEADING_SIZE_RATIO x body size AND total text
//                  shorter than ELEM_HEADING_MAX_CHARS characters,
//                  OR (b) ALL-CAPS rule: the block has fewer than
//                  ELEM_CAPS_HEADING_MAX_WORDS words, at least
//                  ELEM_CAPS_HEADING_MIN_ALPHA alphabetic (ASCII A-Za-z)
//                  characters, and at least ELEM_CAPS_HEADING_UPPER_RATIO
//                  of those alphabetic characters are uppercase — and, when
//                  font info is available, at least ELEM_CAPS_HEADING_MIN_SIZE_RATIO
//                  x the body size. This catches short shouty section headers
//                  ("PROFESSIONAL SUMMARY") set at body size while excluding
//                  smaller running furniture. Because heading is checked first,
//                  an all-caps block that also opens with a list marker
//                  classifies as heading, not list_item.
//  5. list_item  : block's first line starts with a bullet glyph
//                  (• – ▪ ● ○ ◦ ∙ ‣ ⁃ · ▸, or '-' / '*' followed by a
//                  space) or a numeric marker: 1-3 digits then '.' or ')'
//                  then a space / end of text. Invisible format chars
//                  (U+200B ZWSP and friends) around the marker are
//                  skipped — Google Docs / Word inject them after ● and
//                  after "1.".
//  6. paragraph  : any remaining block with at least
//                  ELEM_MIN_PARAGRAPH_WORDS words.
//  7. other      : everything else (page numbers, isolated fragments).
//
// font_size is the block's dominant size (modal by character count) and
// NULL when poppler reports no font info for any word in the block.
//===--------------------------------------------------------------------===//

// Rule 1: min vertical-overlap ratio for a word to join a line.
// Keep equal to LAYOUT_LINE_OVERLAP_MIN_RATIO (the shared layout engine).
static constexpr double ELEM_LINE_OVERLAP_MIN_RATIO = 0.5;
static_assert(LAYOUT_LINE_OVERLAP_MIN_RATIO == ELEM_LINE_OVERLAP_MIN_RATIO,
              "read_pdf_words.line and read_pdf_elements must share line clustering");
// Rule 2a: vertical gap > this fraction of median line height starts a new block.
static constexpr double ELEM_BLOCK_GAP_RATIO = 0.6;
// Rule 2b: relative font-size change > this fraction starts a new block.
static constexpr double ELEM_FONT_CHANGE_RATIO = 0.15;
// Rule 4: heading must be at least this multiple of the body font size...
static constexpr double ELEM_HEADING_SIZE_RATIO = 1.15;
// ...and shorter than this many characters (long large-print runs are not headings).
static constexpr size_t ELEM_HEADING_MAX_CHARS = 200;
// Rule 6: blocks with fewer words than this fall through to 'other'.
static constexpr size_t ELEM_MIN_PARAGRAPH_WORDS = 3;
// Rule 4b (ALL-CAPS heading): a block with fewer than this many words...
static constexpr size_t ELEM_CAPS_HEADING_MAX_WORDS = 6;
// ...at least this many ASCII alphabetic characters (filters "42", "IV")...
static constexpr size_t ELEM_CAPS_HEADING_MIN_ALPHA = 4;
// ...where at least this fraction of the alphabetic characters are uppercase.
static constexpr double ELEM_CAPS_HEADING_UPPER_RATIO = 0.8;
// A small tolerance keeps body-size caps headings while excluding smaller furniture.
static constexpr double ELEM_CAPS_HEADING_MIN_SIZE_RATIO = 0.95;
// Running-header demotion: a heading whose exact text repeats on this
// many distinct pages AND sits in the top/bottom band on every hit is
// a page chrome (even/odd running title), not a section heading.
// "Takeaway" repeating mid-page is not demoted — position is the gate.
static constexpr int ELEM_RUNNING_MIN_PAGES = 5;
static constexpr double ELEM_RUNNING_BAND_FRAC = 0.12;

struct ElemWord {
	double x0 = 0.0, y0 = 0.0, x1 = 0.0, y1 = 0.0;
	int rotation = 0;
	string text;
	string font_name;
	double font_size = 0.0;
	bool has_font = false;
	double size_signal = 0.0;
	bool has_size_signal = false;
};

struct ElemLine {
	double x0 = 0.0, y0 = 0.0, x1 = 0.0, y1 = 0.0;
	double reading_y0 = 0.0, reading_y1 = 0.0; // extent down the page as the text is read
	std::vector<ElemWord> words;
	string text;
	double font_size = 0.0;   // dominant (modal by char count); 0 => unknown
	double size_signal = 0.0; // classification size; font size or OCR box height
	bool has_font = false;
};

struct PdfElementRow {
	int page_number = 0; // 1-based
	int element_idx = 0; // 1-based within page, reading order
	string element_type; // heading | paragraph | list_item | other
	string text;
	double font_size = 0.0;
	bool has_font = false;
	string font_name;
	bool has_font_name = false;
	double x0 = 0.0, y0 = 0.0, x1 = 0.0, y1 = 0.0;
};

// Character-count-weighted font-size histogram; keys are sizes rounded to
// 0.01pt so float jitter from poppler does not split one logical size.
using ElemFontHistogram = std::map<long long, size_t>;

static void ElemFontTally(ElemFontHistogram &hist, double font_size, size_t chars) {
	hist[(long long)std::llround(font_size * 100.0)] += chars;
}

struct ElemFontNameTally {
	size_t chars;
	size_t first_word;
};

using ElemFontNameHistogram = std::map<string, ElemFontNameTally>;

static void ElemFontTally(ElemFontNameHistogram &hist, const string &font_name, size_t chars, size_t word_index) {
	auto entry = hist.find(font_name);
	if (entry == hist.end()) {
		ElemFontNameTally tally;
		tally.chars = chars;
		tally.first_word = word_index;
		hist.emplace(font_name, tally);
	} else {
		entry->second.chars += chars;
	}
}

// Modal font size (rule 3): most characters wins; ties -> smaller size
// (std::map iterates keys ascending, so the first strict max is the smallest).
static double ElemModalFontSize(const ElemFontHistogram &hist) {
	double best_size = 0.0;
	size_t best_chars = 0;
	for (auto &entry : hist) {
		if (entry.second > best_chars) {
			best_chars = entry.second;
			best_size = entry.first / 100.0;
		}
	}
	return best_size;
}

// Modal font name: most characters wins; ties go to the first word in reading order.
static string ElemModalFontName(const ElemFontNameHistogram &hist) {
	string best_name;
	size_t best_chars = 0;
	size_t best_word = 0;
	bool found = false;
	for (auto &entry : hist) {
		if (!found || entry.second.chars > best_chars ||
		    (entry.second.chars == best_chars && entry.second.first_word < best_word)) {
			best_name = entry.first;
			best_chars = entry.second.chars;
			best_word = entry.second.first_word;
			found = true;
		}
	}
	return best_name;
}

// Rule 4b: short ALL-CAPS block at or near body size (see contract above).
// Only ASCII letters are counted — multi-byte UTF-8 letters neither help
// nor hurt the ratio (documented limitation: "RÉSUMÉ" counts 5 of its 6
// letters).
static bool ElemIsAllCapsHeading(const string &block_text, size_t word_count) {
	if (word_count >= ELEM_CAPS_HEADING_MAX_WORDS) {
		return false;
	}
	size_t alpha_chars = 0, upper_chars = 0;
	for (unsigned char c : block_text) {
		if (isalpha(c)) {
			alpha_chars++;
			if (isupper(c)) {
				upper_chars++;
			}
		}
	}
	return alpha_chars >= ELEM_CAPS_HEADING_MIN_ALPHA &&
	       (double)upper_chars >= ELEM_CAPS_HEADING_UPPER_RATIO * (double)alpha_chars;
}

// Google Docs / Word inject zero-width format chars after list markers
// (●<ZWSP>Item, 1.<ZWSP> Item). Skip them so the marker check sees the
// real next character. Not a space skip — space is significant after "-".
static size_t ElemSkipZw(const string &s, size_t i) {
	while (i < s.size()) {
		auto c0 = (unsigned char)s[i];
		if (i + 2 < s.size() && c0 == 0xE2) {
			auto c1 = (unsigned char)s[i + 1];
			auto c2 = (unsigned char)s[i + 2];
			// U+200B ZWSP / U+200C ZWNJ / U+200D ZWJ = E2 80 8B..8D
			if (c1 == 0x80 && c2 >= 0x8B && c2 <= 0x8D) {
				i += 3;
				continue;
			}
			// U+2060 WORD JOINER = E2 81 A0
			if (c1 == 0x81 && c2 == 0xA0) {
				i += 3;
				continue;
			}
		}
		// U+FEFF BOM / ZWNBSP = EF BB BF
		if (i + 2 < s.size() && c0 == 0xEF && (unsigned char)s[i + 1] == 0xBB && (unsigned char)s[i + 2] == 0xBF) {
			i += 3;
			continue;
		}
		break;
	}
	return i;
}

// Shared by read_pdf_elements and pdf_to_markdown. UTF-8 bullets Word /
// Google Docs actually emit (● U+25CF) plus the historical • – ▪ set.
static const char *kElemBulletGlyphs[] = {
    "\xE2\x80\xA2", // • U+2022
    "\xE2\x80\x93", // – U+2013
    "\xE2\x96\xAA", // ▪ U+25AA
    "\xE2\x97\x8F", // ● U+25CF  (Google Docs / Word default)
    "\xE2\x97\x8B", // ○ U+25CB
    "\xE2\x97\xA6", // ◦ U+25E6
    "\xE2\x88\x99", // ∙ U+2219
    "\xE2\x80\xA3", // ‣ U+2023
    "\xE2\x81\x83", // ⁃ U+2043
    "\xC2\xB7",     // · U+00B7
    "\xE2\x96\xB8", // ▸ U+25B8
};

// Rule 5: does this line text open with a bullet glyph or numeric marker?
static bool ElemIsListMarkerLine(const string &line_text) {
	size_t i = line_text.find_first_not_of(" \t");
	if (i == string::npos) {
		return false;
	}
	i = ElemSkipZw(line_text, i);
	if (i >= line_text.size()) {
		return false;
	}
	for (auto glyph : kElemBulletGlyphs) {
		if (line_text.compare(i, strlen(glyph), glyph) == 0) {
			return true;
		}
	}
	// ASCII '-' / '*' count only when followed by a space ("-5 degrees" and
	// "*emphasis*" are prose, "- item" is a bullet).
	if ((line_text[i] == '-' || line_text[i] == '*') && i + 1 < line_text.size() && line_text[i + 1] == ' ') {
		return true;
	}
	// Numeric marker: 1-3 digits, then '.' or ')', then ZWSP*, then
	// space or end of text. "1.\u200b Higher" is a Google Docs numbered list.
	size_t d = i;
	while (d < line_text.size() && isdigit((unsigned char)line_text[d]) && d - i < 3) {
		d++;
	}
	if (d > i && d < line_text.size() && (line_text[d] == '.' || line_text[d] == ')')) {
		size_t after = ElemSkipZw(line_text, d + 1);
		return after >= line_text.size() || line_text[after] == ' ';
	}
	return false;
}

// pdf_to_markdown: turn a detected list line into a GitHub-flavoured item.
// Unicode bullets become "- "; numbered markers keep their digits, ZWSP gone.
static string ElemMarkdownListLine(const string &plain) {
	size_t i = plain.find_first_not_of(" \t");
	if (i == string::npos) {
		return plain;
	}
	i = ElemSkipZw(plain, i);
	if (i >= plain.size()) {
		return plain;
	}
	for (auto glyph : kElemBulletGlyphs) {
		size_t glen = strlen(glyph);
		if (plain.compare(i, glen, glyph) == 0) {
			size_t j = ElemSkipZw(plain, i + glen);
			if (j < plain.size() && plain[j] == ' ') {
				j++;
			}
			return "- " + plain.substr(j);
		}
	}
	// Strip ZWSP between "1." / "1)" and the item text.
	size_t d = i;
	while (d < plain.size() && isdigit((unsigned char)plain[d]) && d - i < 3) {
		d++;
	}
	if (d > i && d < plain.size() && (plain[d] == '.' || plain[d] == ')')) {
		size_t after = ElemSkipZw(plain, d + 1);
		if (after != d + 1) {
			string out = plain.substr(0, d + 1);
			if (after < plain.size() && plain[after] == ' ') {
				out.push_back(' ');
				after++;
			} else if (after < plain.size()) {
				out.push_back(' ');
			}
			out += plain.substr(after);
			return out;
		}
	}
	return plain;
}

// After per-page classify: demote repeating header/footer chrome so
// pdf_chunks.heading is a section title, not "TIM MADDEN" / running title.
// Per-instance: a mid-page cover byline with the same text stays a heading.
// A hit is chrome when THIS instance sits in the band AND the same text
// sits in that band on >= ELEM_RUNNING_MIN_PAGES distinct pages.
static bool ElemInRunningBand(double y0, double page_h, bool &in_header, bool &in_footer) {
	in_header = false;
	in_footer = false;
	if (page_h <= 0.0) {
		return false;
	}
	in_header = y0 <= ELEM_RUNNING_BAND_FRAC * page_h;
	in_footer = y0 >= (1.0 - ELEM_RUNNING_BAND_FRAC) * page_h;
	return in_header || in_footer;
}

static void ElemDemoteRunningHeaders(std::vector<PdfElementRow> &rows, const std::map<int, double> &page_h) {
	std::map<string, std::set<int>> header_pages;
	std::map<string, std::set<int>> footer_pages;
	for (auto &row : rows) {
		if (row.element_type != "heading") {
			continue;
		}
		auto it = page_h.find(row.page_number);
		double ph = it == page_h.end() ? 0.0 : it->second;
		bool in_header = false, in_footer = false;
		ElemInRunningBand(row.y0, ph, in_header, in_footer);
		if (in_header) {
			header_pages[row.text].insert(row.page_number);
		}
		if (in_footer) {
			footer_pages[row.text].insert(row.page_number);
		}
	}
	for (auto &row : rows) {
		if (row.element_type != "heading") {
			continue;
		}
		auto it = page_h.find(row.page_number);
		double ph = it == page_h.end() ? 0.0 : it->second;
		bool in_header = false, in_footer = false;
		if (!ElemInRunningBand(row.y0, ph, in_header, in_footer)) {
			continue;
		}
		int n = 0;
		if (in_header) {
			auto hp = header_pages.find(row.text);
			n = hp == header_pages.end() ? 0 : (int)hp->second.size();
		} else {
			auto fp = footer_pages.find(row.text);
			n = fp == footer_pages.end() ? 0 : (int)fp->second.size();
		}
		if (n >= ELEM_RUNNING_MIN_PAGES) {
			row.element_type = "other";
		}
	}
}

// Rule 1: cluster one page's words into lines.
// Lines for read_pdf_elements. Grouping and reading order come from the shared
// layout engine, so a two-column page no longer merges words from both columns
// into one line — the limitation the segmentation contract above documented.
// This function only adds the element-specific payload: the joined text and the
// line's dominant font size.
static std::vector<ElemLine> ElemBuildLines(std::vector<ElemWord> words, double page_width, double page_height) {
	std::vector<LayoutWord> geom;
	geom.reserve(words.size());
	for (const auto &w : words) {
		LayoutWord g;
		g.x0 = w.x0;
		g.y0 = w.y0;
		g.x1 = w.x1;
		g.y1 = w.y1;
		g.font_size = w.has_size_signal ? w.size_signal : (w.has_font ? w.font_size : 0.0);
		g.rotation = w.rotation;
		g.text = w.text;
		geom.push_back(std::move(g));
	}
	std::vector<std::pair<double, double>> gutters;
	auto bands = LayoutColumnBands(geom, page_width, page_height, &gutters);
	auto line_ids = LayoutLineIds(geom, bands, gutters);
	int32_t line_count = 0;
	for (int32_t l : line_ids) {
		line_count = MaxValue<int32_t>(line_count, l);
	}
	std::vector<std::vector<size_t>> members(static_cast<size_t>(line_count));
	for (size_t i = 0; i < words.size(); i++) {
		if (line_ids[i] > 0) {
			members[static_cast<size_t>(line_ids[i] - 1)].push_back(i);
		}
	}
	const int rotation = LayoutPageRotation(geom);
	const auto reading = rotation == 0 ? geom : LayoutToReadingCoords(geom, rotation);
	std::vector<ElemLine> lines(static_cast<size_t>(line_count));
	for (size_t li = 0; li < members.size(); li++) {
		auto &idxs = members[li];
		std::sort(idxs.begin(), idxs.end(),
		          [&](size_t a, size_t b) { return LayoutReadingKey(geom[a]) < LayoutReadingKey(geom[b]); });
		auto &line = lines[li];
		ElemFontHistogram line_hist;
		ElemFontHistogram line_size_hist;
		for (size_t k = 0; k < idxs.size(); k++) {
			const auto &w = words[idxs[k]];
			const auto &r = reading[idxs[k]];
			line.reading_y0 = k == 0 ? r.y0 : MinValue<double>(line.reading_y0, r.y0);
			line.reading_y1 = k == 0 ? r.y1 : MaxValue<double>(line.reading_y1, r.y1);
			if (k == 0) {
				line.x0 = w.x0;
				line.y0 = w.y0;
				line.x1 = w.x1;
				line.y1 = w.y1;
			} else {
				line.x0 = MinValue<double>(line.x0, w.x0);
				line.y0 = MinValue<double>(line.y0, w.y0);
				line.x1 = MaxValue<double>(line.x1, w.x1);
				line.y1 = MaxValue<double>(line.y1, w.y1);
			}
			if (!line.text.empty()) {
				line.text += " ";
			}
			line.text += w.text;
			if (w.has_font) {
				ElemFontTally(line_hist, w.font_size, Utf8CodepointCount(w.text));
			}
			if (w.has_size_signal) {
				ElemFontTally(line_size_hist, w.size_signal, w.text.size());
			} else if (w.has_font) {
				ElemFontTally(line_size_hist, w.font_size, w.text.size());
			}
			line.words.push_back(w);
		}
		line.font_size = ElemModalFontSize(line_hist);
		line.size_signal = ElemModalFontSize(line_size_hist);
		line.has_font = !line_hist.empty();
	}
	return lines;
}

// Rules 2 + 4-7: segment one page's lines into blocks and classify them.
// body_size follows rule 3; rows are appended in reading order with 1-based
// element_idx.
static void ElemEmitPageBlocks(const std::vector<ElemLine> &lines, int page_number, double body_size,
                               std::vector<PdfElementRow> &rows) {
	if (lines.empty()) {
		return;
	}
	std::vector<double> heights;
	heights.reserve(lines.size());
	for (auto &line : lines) {
		heights.push_back(line.reading_y1 - line.reading_y0);
	}
	double median_height = Median(heights);

	// Group line indices into blocks.
	std::vector<std::vector<size_t>> blocks;
	for (size_t li = 0; li < lines.size(); li++) {
		bool start_new = blocks.empty();
		if (!start_new) {
			const auto &prev = lines[blocks.back().back()];
			const auto &cur = lines[li];
			double gap = cur.reading_y0 - prev.reading_y1;
			bool gap_break = median_height > 0 && gap > ELEM_BLOCK_GAP_RATIO * median_height; // rule 2a
			bool font_break =
			    prev.size_signal > 0 && cur.size_signal > 0 &&
			    std::fabs(cur.size_signal - prev.size_signal) > ELEM_FONT_CHANGE_RATIO * prev.size_signal; // rule 2b
			bool list_break = ElemIsListMarkerLine(cur.text);                                              // rule 2c
			start_new = gap_break || font_break || list_break;
		}
		if (start_new) {
			blocks.emplace_back();
		}
		blocks.back().push_back(li);
	}

	int element_idx = 0;
	for (auto &block : blocks) {
		PdfElementRow row;
		row.page_number = page_number;
		row.element_idx = ++element_idx;
		ElemFontHistogram block_hist;
		ElemFontHistogram block_size_hist;
		ElemFontNameHistogram block_font_hist;
		size_t word_count = 0;
		size_t word_order = 0;
		bool first = true;
		for (auto li : block) {
			const auto &line = lines[li];
			if (first) {
				row.x0 = line.x0;
				row.y0 = line.y0;
				row.x1 = line.x1;
				row.y1 = line.y1;
				first = false;
			} else {
				row.x0 = MinValue<double>(row.x0, line.x0);
				row.y0 = MinValue<double>(row.y0, line.y0);
				row.x1 = MaxValue<double>(row.x1, line.x1);
				row.y1 = MaxValue<double>(row.y1, line.y1);
				row.text += " ";
			}
			row.text += line.text;
			word_count += line.words.size();
			for (auto &w : line.words) {
				if (w.has_font) {
					ElemFontTally(block_hist, w.font_size, Utf8CodepointCount(w.text));
					ElemFontTally(block_font_hist, w.font_name, Utf8CodepointCount(w.text), word_order);
				}
				if (w.has_size_signal) {
					ElemFontTally(block_size_hist, w.size_signal, Utf8CodepointCount(w.text));
				} else if (w.has_font) {
					ElemFontTally(block_size_hist, w.font_size, Utf8CodepointCount(w.text));
				}
				word_order++;
			}
		}
		row.font_size = ElemModalFontSize(block_hist);
		row.has_font = row.font_size > 0;
		double block_size = ElemModalFontSize(block_size_hist);
		row.font_name = ElemModalFontName(block_font_hist);
		row.has_font_name = !block_font_hist.empty();

		const string &first_line_text = lines[block.front()].text;
		if ((block_size > 0 && body_size > 0 && block_size >= ELEM_HEADING_SIZE_RATIO * body_size &&
		     Utf8CodepointCount(row.text) < ELEM_HEADING_MAX_CHARS) ||
		    ((body_size <= 0 || block_size >= ELEM_CAPS_HEADING_MIN_SIZE_RATIO * body_size) &&
		     ElemIsAllCapsHeading(row.text, word_count))) {
			row.element_type = "heading"; // rule 4 (font size) or 4b (ALL-CAPS)
		} else if (ElemIsListMarkerLine(first_line_text)) {
			row.element_type = "list_item"; // rule 5
		} else if (word_count >= ELEM_MIN_PARAGRAPH_WORDS) {
			row.element_type = "paragraph"; // rule 6
		} else {
			row.element_type = "other"; // rule 7
		}
		rows.push_back(std::move(row));
	}
}

// Load one file and materialize its full element list. Two passes over the
// collected words: pass 1 builds per-page lines and the document font
// histogram (rule 3 needs the whole document), pass 2 segments + classifies.
// The poppler critical section covers this call only — the scan loop below
// emits from the materialized vector without touching poppler.
static void ElementsProcessFile(ClientContext &context, const string &path, const PdfOptions &opt,
                                std::vector<PdfElementRow> &rows) {
	std::lock_guard<std::recursive_mutex> poppler_guard(PopplerMutex());
	rows.clear();
	string bytes;
	ReadAllBytes(context, path, bytes);
	auto doc = LoadDoc(bytes, opt.password, path);
	int page_count = doc->pages();
	int first_0 = opt.first_page > 0 ? opt.first_page - 1 : 0;
	int last_0 = opt.last_page < 0 ? page_count : MinValue<int>(opt.last_page, page_count);

	struct ElemPageLines {
		int page_number;
		std::vector<ElemLine> lines;
		bool is_ocr;
	};
	std::vector<ElemPageLines> page_lines;
	std::map<int, double> page_h; // 1-based page -> crop height
	ElemFontHistogram doc_hist;
	for (int p = first_0; p < last_0; p++) {
		unique_ptr<poppler::page> page(doc->create_page(p));
		if (!page) {
			continue;
		}
		auto dimensions = PageDisplayDimensions(*page);
		page_h[p + 1] = dimensions.second;
		std::vector<MergedTextBox> boxes;
		std::vector<OcrWord> ocr_boxes;
		bool page_is_ocr = LoadWordsForPage(page.get(), opt, boxes, ocr_boxes);
		std::vector<ElemWord> words;
		if (page_is_ocr) {
			// OCR has no font metrics; box height is the scale signal, with the
			// median line height providing the page's body-size baseline.
			words.reserve(ocr_boxes.size());
			for (auto &b : ocr_boxes) {
				ElemWord w;
				w.text = b.text;
				w.x0 = b.x0;
				w.y0 = b.y0;
				w.x1 = b.x1;
				w.y1 = b.y1;
				w.size_signal = b.y1 - b.y0;
				w.has_size_signal = w.size_signal > 0.0;
				words.push_back(std::move(w));
			}
		} else {
			words.reserve(boxes.size());
			for (auto &b : boxes) {
				ElemWord w;
				w.text = b.text;
				w.x0 = b.x0;
				w.y0 = b.y0;
				w.x1 = b.x1;
				w.y1 = b.y1;
				w.rotation = b.rotation;
				w.has_font = b.has_font;
				w.font_name = b.has_font ? b.font_name : string();
				w.font_size = b.has_font ? b.font_size : 0.0;
				if (w.has_font) {
					ElemFontTally(doc_hist, w.font_size, Utf8CodepointCount(w.text));
				}
				words.push_back(std::move(w));
			}
		}
		if (!words.empty()) {
			page_lines.push_back(
			    {p + 1, ElemBuildLines(std::move(words), dimensions.first, dimensions.second), page_is_ocr});
		}
	}
	double body_size = ElemModalFontSize(doc_hist);
	for (auto &pl : page_lines) {
		double page_body_size = body_size;
		if (pl.is_ocr) {
			std::vector<double> line_heights;
			line_heights.reserve(pl.lines.size());
			for (auto &line : pl.lines) {
				line_heights.push_back(line.y1 - line.y0);
			}
			page_body_size = Median(std::move(line_heights));
		}
		ElemEmitPageBlocks(pl.lines, pl.page_number, page_body_size, rows);
	}
	ElemDemoteRunningHeaders(rows, page_h);
}

struct ReadPdfElementsBindData : public TableFunctionData {
	vector<string> files;
	PdfOptions opt;
};

struct ReadPdfElementsState : public GlobalTableFunctionState {
	idx_t file_idx = 0;
	idx_t row_idx = 0;
	std::vector<PdfElementRow> rows;
	string current_file;
	idx_t MaxThreads() const override {
		return 1;
	}
};

static unique_ptr<FunctionData> ReadPdfElementsBind(ClientContext &context, TableFunctionBindInput &input,
                                                    vector<LogicalType> &return_types, vector<Identifier> &names) {
	auto result = make_uniq<ReadPdfElementsBindData>();
	result->files = ResolveFiles(context, StringValue::Get(input.inputs[0]));
	// Preserve the legacy native-only default; OCR is opt-in for this reader.
	result->opt.auto_ocr = false;
	ParseNamed(input.named_parameters, result->opt);
	PdfCheckOcrPaths(context, result->opt);
	return_types = {LogicalType::VARCHAR, LogicalType::INTEGER, LogicalType::INTEGER, LogicalType::VARCHAR,
	                LogicalType::VARCHAR, LogicalType::DOUBLE,  LogicalType::DOUBLE,  LogicalType::DOUBLE,
	                LogicalType::DOUBLE,  LogicalType::DOUBLE,  LogicalType::VARCHAR};
	names = {"file",    "page_number", "element_idx", "element_type", "text",     "font_size",
	         "bbox_x0", "bbox_y0",     "bbox_x1",     "bbox_y1",      "font_name"};
	return std::move(result);
}

static void ElementsOpenFile(ClientContext &context, const ReadPdfElementsBindData &bind, ReadPdfElementsState &g) {
	g.current_file = bind.files[g.file_idx];
	g.row_idx = 0;
	ElementsProcessFile(context, g.current_file, bind.opt, g.rows);
}

static unique_ptr<GlobalTableFunctionState> ReadPdfElementsInit(ClientContext &context, TableFunctionInitInput &input) {
	auto &bind = input.bind_data->Cast<ReadPdfElementsBindData>();
	auto g = make_uniq<ReadPdfElementsState>();
	if (!bind.files.empty()) {
		ElementsOpenFile(context, bind, *g);
	}
	return std::move(g);
}

static void ReadPdfElementsScan(ClientContext &context, TableFunctionInput &data_p, DataChunk &output) {
	auto &bind = data_p.bind_data->Cast<ReadPdfElementsBindData>();
	auto &g = data_p.global_state->Cast<ReadPdfElementsState>();
	idx_t count = 0;
	while (count < STANDARD_VECTOR_SIZE) {
		if (g.file_idx >= bind.files.size()) {
			break;
		}
		if (g.row_idx >= g.rows.size()) {
			g.file_idx++;
			if (g.file_idx >= bind.files.size()) {
				break;
			}
			ElementsOpenFile(context, bind, g);
			continue;
		}
		auto &row = g.rows[g.row_idx];
		OutString(output.data[0], count, g.current_file);
		OutInt32(output.data[1], count, row.page_number);
		OutInt32(output.data[2], count, row.element_idx);
		OutString(output.data[3], count, row.element_type);
		OutString(output.data[4], count, row.text);
		if (row.has_font) {
			OutDouble(output.data[5], count, row.font_size);
		} else {
			OutDoubleNull(output.data[5], count);
		}
		OutDouble(output.data[6], count, row.x0);
		OutDouble(output.data[7], count, row.y0);
		OutDouble(output.data[8], count, row.x1);
		OutDouble(output.data[9], count, row.y1);
		if (row.has_font_name) {
			OutString(output.data[10], count, row.font_name);
		} else {
			OutStringNull(output.data[10], count);
		}
		g.row_idx++;
		count++;
	}
	output.SetChildCardinality(count);
}

//===--------------------------------------------------------------------===//
// pdf_chunks -> retrieval-ready chunks over the element grain
//   (file, chunk_idx, text, page_start, page_end, n_chars, heading)
//
// Deterministic packing of read_pdf_elements output (reuses
// ElementsProcessFile — same segmentation, same classifier, same per-file
// poppler critical section; chunking itself never touches poppler).
//
// CHUNKING CONTRACT
//  C1. PACKING: elements are consumed in reading order and packed into a
//      chunk until appending the next element (plus the 1-char '\n'
//      joiner) would push the chunk's core text past chunk_size bytes.
//  C2. NO MID-ELEMENT SPLITS: an element is never split across chunks —
//      UNLESS the element alone exceeds chunk_size, in which case it is
//      pre-split at the last ASCII whitespace at or before the limit,
//      repeatedly, into pieces each <= chunk_size bytes. A whitespace-free
//      run longer than chunk_size is hard-cut at a UTF-8 codepoint
//      boundary. If one codepoint exceeds the byte budget it is emitted whole.
//  C3. HEADINGS GLUE FORWARD: a 'heading' element never ends a chunk. If
//      packing would leave a heading last, the heading moves to the front
//      of the next chunk instead. If the heading is the ONLY element in
//      the chunk, the next element is glued to it even when that exceeds
//      chunk_size (the one documented budget exception; a trailing
//      heading at end-of-file is emitted as-is — there is no next chunk).
//  C4. OVERLAP: each chunk after the first is prefixed with the trailing
//      `overlap` bytes of the previous chunk's emitted text, trimmed
//      forward to the next whitespace boundary so no word is cut, then
//      joined to the core with '\n'. The prefix is always a suffix of the
//      previous chunk's text column. Chunk 1 has no prefix.
//  C5. SIZE INVARIANT: n_chars (UTF-8 codepoints of the full emitted
//      text, overlap included) <= chunk_size + overlap + 1 (the +1 is the
//      '\n' joining overlap to core), except when C3's glue exception
//      fires (then core may reach one heading + '\n' + chunk_size).
//      Budgets are counted in bytes; n_chars is codepoints, so the
//      invariant holds a fortiori for non-ASCII text.
//  C6. HEADING COLUMN: the text of the most recent 'heading' element at
//      or before the chunk's first non-overlap element (a chunk that
//      starts with a heading reports that heading). NULL before the
//      first heading of the file.
//  C7. chunk_idx is 1-based and dense per file; page_start/page_end are
//      the min/max element pages contributing to the chunk's core.
//===--------------------------------------------------------------------===//

// Defaults for the pdf_chunks named parameters.
static constexpr int32_t CHUNK_DEFAULT_SIZE = 1200;
static constexpr int32_t CHUNK_DEFAULT_OVERLAP = 150;

struct PdfChunkRow {
	int chunk_idx = 0; // 1-based per file
	string text;
	int page_start = 0;
	int page_end = 0;
	int64_t n_chars = 0;
	bool has_heading = false;
	string heading;
};

// One packable piece: a whole element, or one slice of an oversized one.
struct PdfChunkUnit {
	string text;
	int page = 0;
	bool is_heading = false;
	bool has_heading = false; // heading context (C6) at this unit
	string heading;
};

static bool ChunkIsAsciiSpace(char c) {
	return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

// C2: split one oversized element text into pieces each <= limit bytes,
// cutting at the last ASCII whitespace at or before the limit (hard cut at
// a codepoint boundary only when a single "word" exceeds the limit).
static std::vector<string> ChunkSplitLongText(const string &text, size_t limit) {
	std::vector<string> pieces;
	size_t pos = 0;
	while (text.size() - pos > limit) {
		size_t cut = string::npos;
		for (size_t i = pos + limit; i > pos; i--) {
			if (ChunkIsAsciiSpace(text[i])) {
				cut = i;
				break;
			}
		}
		if (cut == string::npos) {
			// whitespace-free run: hard cut, backed up to a codepoint boundary
			cut = pos + limit;
			while (cut > pos && ((unsigned char)text[cut] & 0xC0) == 0x80) {
				cut--;
			}
			if (cut == pos) {
				// A codepoint may exceed the byte budget; emit it intact.
				cut = pos + 1;
				while (cut < text.size() && ((unsigned char)text[cut] & 0xC0) == 0x80)
					cut++;
			}
			pieces.push_back(text.substr(pos, cut - pos));
			pos = cut;
		} else {
			pieces.push_back(text.substr(pos, cut - pos));
			pos = cut + 1; // skip the whitespace we cut at
		}
		while (pos < text.size() && ChunkIsAsciiSpace(text[pos])) {
			pos++;
		}
	}
	if (pos < text.size()) {
		pieces.push_back(text.substr(pos));
	}
	return pieces;
}

// C4: trailing `overlap` bytes of the emitted text, advanced to the next
// whitespace boundary so no word is cut. Always a suffix of `text`.
static string ChunkComputeOverlap(const string &text, size_t overlap) {
	if (overlap == 0) {
		return string();
	}
	if (text.size() <= overlap) {
		return text;
	}
	size_t start = text.size() - overlap;
	if (!ChunkIsAsciiSpace(text[start - 1])) {
		while (start < text.size() && !ChunkIsAsciiSpace(text[start])) {
			start++;
		}
	}
	while (start < text.size() && ChunkIsAsciiSpace(text[start])) {
		start++;
	}
	return text.substr(start);
}

// Pack one file's elements into chunks (rules C1-C7 above).
static void ChunksProcessFile(ClientContext &context, const string &path, const PdfOptions &opt, size_t chunk_size,
                              size_t overlap, std::vector<PdfChunkRow> &out) {
	out.clear();
	std::vector<PdfElementRow> elements;
	ElementsProcessFile(context, path, opt, elements);

	// Elements -> units, tracking the running heading context (C6) and
	// pre-splitting oversized elements (C2).
	std::vector<PdfChunkUnit> units;
	bool have_heading = false;
	string current_heading;
	for (auto &elem : elements) {
		bool is_heading = elem.element_type == "heading";
		if (is_heading) {
			have_heading = true;
			current_heading = elem.text;
		}
		for (auto &piece : elem.text.size() > chunk_size ? ChunkSplitLongText(elem.text, chunk_size)
		                                                 : std::vector<string> {elem.text}) {
			PdfChunkUnit unit;
			unit.text = std::move(piece);
			unit.page = elem.page_number;
			unit.is_heading = is_heading;
			unit.has_heading = have_heading;
			unit.heading = current_heading;
			units.push_back(std::move(unit));
		}
	}

	std::vector<PdfChunkUnit> cur;
	size_t cur_len = 0;
	string prev_overlap;
	int chunk_idx = 0;
	auto flush = [&]() {
		if (cur.empty()) {
			return;
		}
		string core;
		int page_start = cur.front().page, page_end = cur.front().page;
		for (auto &unit : cur) {
			if (!core.empty()) {
				core += "\n";
			}
			core += unit.text;
			page_start = MinValue<int>(page_start, unit.page);
			page_end = MaxValue<int>(page_end, unit.page);
		}
		PdfChunkRow row;
		row.chunk_idx = ++chunk_idx;
		row.text = prev_overlap.empty() ? core : prev_overlap + "\n" + core;
		row.page_start = page_start;
		row.page_end = page_end;
		row.n_chars = Utf8CodepointCount(row.text);
		row.has_heading = cur.front().has_heading;
		row.heading = cur.front().heading;
		prev_overlap = ChunkComputeOverlap(row.text, overlap);
		out.push_back(std::move(row));
		cur.clear();
		cur_len = 0;
	};

	for (auto &unit : units) {
		size_t appended = cur.empty() ? unit.text.size() : cur_len + 1 + unit.text.size();
		if (!cur.empty() && appended > chunk_size) {
			if (cur.back().is_heading) {
				if (cur.size() == 1) {
					// C3 glue exception: lone heading takes the unit anyway
					cur.push_back(unit);
					cur_len = appended;
					continue;
				}
				// C3: pop the trailing heading, flush, restart from it
				PdfChunkUnit moved = std::move(cur.back());
				cur.pop_back();
				flush();
				cur_len = moved.text.size();
				cur.push_back(std::move(moved));
				cur.push_back(unit);
				cur_len += 1 + unit.text.size(); // may exceed (C3 glue)
				continue;
			}
			flush();
		}
		cur_len = cur.empty() ? unit.text.size() : cur_len + 1 + unit.text.size();
		cur.push_back(unit);
	}
	flush(); // a trailing heading at EOF is emitted as-is (C3)
}

struct PdfChunksBindData : public TableFunctionData {
	vector<string> files;
	PdfOptions opt;
	size_t chunk_size = CHUNK_DEFAULT_SIZE;
	size_t overlap = CHUNK_DEFAULT_OVERLAP;
};

struct PdfChunksState : public GlobalTableFunctionState {
	idx_t file_idx = 0;
	idx_t row_idx = 0;
	std::vector<PdfChunkRow> rows;
	string current_file;
	idx_t MaxThreads() const override {
		return 1;
	}
};

static unique_ptr<FunctionData> PdfChunksBind(ClientContext &context, TableFunctionBindInput &input,
                                              vector<LogicalType> &return_types, vector<Identifier> &names) {
	auto result = make_uniq<PdfChunksBindData>();
	result->files = ResolveFiles(context, StringValue::Get(input.inputs[0]));
	// Chunks inherit the element reader's legacy native-only default.
	result->opt.auto_ocr = false;
	ParseNamed(input.named_parameters, result->opt);
	PdfCheckOcrPaths(context, result->opt);
	int32_t chunk_size = CHUNK_DEFAULT_SIZE;
	int32_t overlap = CHUNK_DEFAULT_OVERLAP;
	for (auto &kv : input.named_parameters) {
		auto key = StringUtil::Lower(kv.first.GetIdentifierName());
		if (key == "chunk_size") {
			chunk_size = IntegerValue::Get(kv.second);
		} else if (key == "overlap") {
			overlap = IntegerValue::Get(kv.second);
		}
	}
	if (chunk_size < 1) {
		throw InvalidInputException("pdf_chunks: chunk_size must be >= 1 (got %d)", chunk_size);
	}
	if (overlap < 0) {
		throw InvalidInputException("pdf_chunks: overlap must be >= 0 (got %d)", overlap);
	}
	if (overlap >= chunk_size) {
		throw InvalidInputException("pdf_chunks: overlap (%d) must be smaller than chunk_size (%d)", overlap,
		                            chunk_size);
	}
	result->chunk_size = (size_t)chunk_size;
	result->overlap = (size_t)overlap;
	return_types = {LogicalType::VARCHAR, LogicalType::INTEGER, LogicalType::VARCHAR, LogicalType::INTEGER,
	                LogicalType::INTEGER, LogicalType::INTEGER, LogicalType::VARCHAR};
	names = {"file", "chunk_idx", "text", "page_start", "page_end", "n_chars", "heading"};
	return std::move(result);
}

static void PdfChunksOpenFile(ClientContext &context, const PdfChunksBindData &bind, PdfChunksState &g) {
	g.current_file = bind.files[g.file_idx];
	g.row_idx = 0;
	ChunksProcessFile(context, g.current_file, bind.opt, bind.chunk_size, bind.overlap, g.rows);
}

static unique_ptr<GlobalTableFunctionState> PdfChunksInit(ClientContext &context, TableFunctionInitInput &input) {
	auto &bind = input.bind_data->Cast<PdfChunksBindData>();
	auto g = make_uniq<PdfChunksState>();
	if (!bind.files.empty()) {
		PdfChunksOpenFile(context, bind, *g);
	}
	return std::move(g);
}

static void PdfChunksScan(ClientContext &context, TableFunctionInput &data_p, DataChunk &output) {
	auto &bind = data_p.bind_data->Cast<PdfChunksBindData>();
	auto &g = data_p.global_state->Cast<PdfChunksState>();
	idx_t count = 0;
	while (count < STANDARD_VECTOR_SIZE) {
		if (g.file_idx >= bind.files.size()) {
			break;
		}
		if (g.row_idx >= g.rows.size()) {
			g.file_idx++;
			if (g.file_idx >= bind.files.size()) {
				break;
			}
			PdfChunksOpenFile(context, bind, g);
			continue;
		}
		auto &row = g.rows[g.row_idx];
		OutString(output.data[0], count, g.current_file);
		OutInt32(output.data[1], count, row.chunk_idx);
		OutString(output.data[2], count, row.text);
		OutInt32(output.data[3], count, row.page_start);
		OutInt32(output.data[4], count, row.page_end);
		OutInt32(output.data[5], count, (int32_t)row.n_chars);
		if (row.has_heading) {
			OutString(output.data[6], count, row.heading);
		} else {
			OutStringNull(output.data[6], count);
		}
		g.row_idx++;
		count++;
	}
	output.SetChildCardinality(count);
}

//===--------------------------------------------------------------------===//
// read_pdf_tables  -> one row per table row, cells as VARCHAR[]
// Backed by ReconstructPageGrid over poppler-cpp page::text_list() positions.
//===--------------------------------------------------------------------===//
struct ReadPdfTablesBindData : public TableFunctionData {
	vector<string> files;
	PdfOptions opt;
};
struct TableRowOut {
	string file;
	int page;
	int table_index;
	int row_index;
	std::vector<std::string> cells;
};
struct ReadPdfTablesState : public GlobalTableFunctionState {
	vector<TableRowOut> rows;
	idx_t idx = 0;
	idx_t MaxThreads() const override {
		return 1;
	}
};

static unique_ptr<FunctionData> ReadPdfTablesBind(ClientContext &context, TableFunctionBindInput &input,
                                                  vector<LogicalType> &return_types, vector<Identifier> &names) {
	auto result = make_uniq<ReadPdfTablesBindData>();
	result->files = ResolveFiles(context, StringValue::Get(input.inputs[0]));
	ParseNamed(input.named_parameters, result->opt);
	PdfCheckOcrPaths(context, result->opt);
	return_types = {LogicalType::VARCHAR, LogicalType::INTEGER, LogicalType::INTEGER, LogicalType::INTEGER,
	                LogicalType::LIST(LogicalType::VARCHAR)};
	names = {"filename", "page", "table_index", "row_index", "cells"};
	return std::move(result);
}

static unique_ptr<GlobalTableFunctionState> ReadPdfTablesInit(ClientContext &context, TableFunctionInitInput &input) {
	std::lock_guard<std::recursive_mutex> poppler_guard(PopplerMutex());
	auto &bind = input.bind_data->Cast<ReadPdfTablesBindData>();
	auto st = make_uniq<ReadPdfTablesState>();
	for (auto &f : bind.files) {
		string bytes;
		unique_ptr<poppler::document> doc;
		try {
			ReadAllBytes(context, f, bytes);
			doc = LoadDoc(bytes, bind.opt.password, f);
		} catch (const std::exception &e) {
			// unwrap duckdb exceptions (their .what() is JSON) to expose the clean inner message
			// e.g. "read_pdf_tables: read_pdf: could not open '...'"
			ErrorData ed(e);
			string msg = ed.HasError() ? ed.RawMessage() : string(e.what());
			throw InvalidInputException("read_pdf_tables: %s", msg.c_str());
		}
		int page_count = doc->pages();
		int first0 = bind.opt.first_page > 0 ? bind.opt.first_page - 1 : 0;
		int last0 = bind.opt.last_page < 0 ? page_count : MinValue<int>(bind.opt.last_page, page_count);
		// Lattice ruling lines: collect axis-aligned rules from every page content
		// stream once via qpdf (poppler-cpp exposes no path API). Best-effort — any
		// failure leaves the whitespace/stream column model as the sole path.
		std::vector<pdf_qpdf::RuledSegment> ruling_segments;
		try {
			ruling_segments = pdf_qpdf::ExtractRulingLines(bytes, bind.opt.password);
		} catch (...) {
			ruling_segments.clear();
		}
		// table_index is a running counter over reconstructed tables in this document.
		int table_index = 0;
		for (int p = first0; p < last0; p++) {
			unique_ptr<poppler::page> page(doc->create_page(p));
			if (!page) {
				continue;
			}
			std::vector<PdfWord> words;
			if (bind.opt.force_ocr) {
				// Prefer OCR; fall back to native when the raster is blank.
				auto ocr_words = OcrPageWords(page.get(), bind.opt, /*best_effort=*/true);
				for (auto &ow : ocr_words) {
					PdfWord w;
					w.xMin = ow.x0;
					w.yMin = ow.y0;
					w.xMax = ow.x1;
					w.yMax = ow.y1;
					w.text = ow.text;
					words.push_back(std::move(w));
				}
				if (words.empty()) {
					for (auto &b : MergeSpacelessBoxes(page->text_list(poppler::page::text_list_include_font))) {
						PdfWord w;
						w.xMin = b.x0;
						w.yMin = b.y0;
						w.xMax = b.x1;
						w.yMax = b.y1;
						w.font_size = b.has_font ? b.font_size : 0.0;
						w.text = b.text;
						words.push_back(std::move(w));
					}
				}
			} else {
				auto native_boxes = MergeSpacelessBoxes(page->text_list(poppler::page::text_list_include_font));
				for (auto &b : native_boxes) {
					PdfWord w;
					w.xMin = b.x0;
					w.yMin = b.y0;
					w.xMax = b.x1;
					w.yMax = b.y1;
					w.font_size = b.has_font ? b.font_size : 0.0;
					w.text = b.text;
					words.push_back(std::move(w));
				}
				if (bind.opt.auto_ocr && AutoOcrWantsPage(page.get(), native_boxes)) {
					auto ocr_words = OcrPageWords(page.get(), bind.opt, /*best_effort=*/true);
					// Over a stamp, OCR wins only when it read more than the stamp itself.
					if (ocr_words.size() > ReadableWordCount(native_boxes)) {
						words.clear();
					} else {
						ocr_words.clear();
					}
					for (auto &ow : ocr_words) {
						PdfWord w;
						w.xMin = ow.x0;
						w.yMin = ow.y0;
						w.xMax = ow.x1;
						w.yMax = ow.y1;
						w.text = ow.text;
						words.push_back(std::move(w));
					}
				}
			}
			// Lattice first when the page content stream has ruling lines (qpdf);
			// ReconstructPageGrid falls back to the whitespace/stream model.
			RulingLines rules = RulesForPage(ruling_segments, p);
			auto grids = ReconstructTableGrids(std::move(words), &rules, bind.opt.force_tables);
			for (auto &grid : grids) {
				if (grid.size() < 2 || grid.front().size() < 2) {
					continue;
				}
				for (idx_t r = 0; r < grid.size(); r++) {
					st->rows.push_back(TableRowOut {f, p + 1, table_index, (int)r, grid[r]});
				}
				table_index++;
			}
		}
	}
	return std::move(st);
}

static void ReadPdfTablesScan(ClientContext &context, TableFunctionInput &data_p, DataChunk &output) {
	auto &st = data_p.global_state->Cast<ReadPdfTablesState>();
	idx_t count = 0;
	while (count < STANDARD_VECTOR_SIZE && st.idx < st.rows.size()) {
		auto &row = st.rows[st.idx];
		OutString(output.data[0], count, row.file);
		OutInt32(output.data[1], count, row.page);
		OutInt32(output.data[2], count, row.table_index);
		OutInt32(output.data[3], count, row.row_index);
		// LIST(VARCHAR) cells: no FlatVector Out* helper — keep SetValue.
		vector<Value> cells;
		for (auto &c : row.cells) {
			cells.push_back(Value(c));
		}
		output.SetValue(4, count, Value::LIST(LogicalType::VARCHAR, std::move(cells)));
		st.idx++;
		count++;
	}
	output.SetChildCardinality(count);
}

//===--------------------------------------------------------------------===//
// pdf_to_text(path[, layout]) — whole-document text as a single VARCHAR.
// Library-backed (poppler-cpp); no external process. layout is one of
// 'auto' (pdf_text default) | 'reading' | 'physical' | 'raw'.
//===--------------------------------------------------------------------===//
static string DocToText(poppler::document &doc, const string &layout_str) {
	std::lock_guard<std::recursive_mutex> poppler_guard(PopplerMutex());
	const bool auto_layout = LayoutIsAuto(layout_str);
	auto layout = LayoutFromString(layout_str, false);
	string out;
	int n = doc.pages();
	for (int p = 0; p < n; p++) {
		unique_ptr<poppler::page> page(doc.create_page(p));
		if (!page) {
			continue;
		}
		auto dimensions = PageDisplayDimensions(*page);
		string page_text =
		    TrimPdfPageText(LayoutAwarePageText(*page, auto_layout, layout, dimensions.first, dimensions.second));
		if (page_text.empty()) {
			continue;
		}
		if (!out.empty()) {
			out.push_back('\n');
		}
		out += page_text;
	}
	return out;
}

//===--------------------------------------------------------------------===//
// pdf_to_html / pdf_to_xml / pdf_to_svg
//
// All three are library-backed (poppler-cpp); NO external process is spawned.
// Geometry comes from page::text_list() / page::page_rect(), reusing exactly the
// word/bbox handling that backs read_pdf_words (top-left origin, PDF points).
//===--------------------------------------------------------------------===//

// Removes a path on scope exit (best-effort; never throws).
struct TempFileGuard {
	std::string path;
	explicit TempFileGuard(std::string p) : path(std::move(p)) {
	}
	~TempFileGuard() {
		if (!path.empty()) {
			std::remove(path.c_str());
		}
	}
	TempFileGuard(const TempFileGuard &) = delete;
	TempFileGuard &operator=(const TempFileGuard &) = delete;
	TempFileGuard(TempFileGuard &&other) noexcept : path(std::move(other.path)) {
		other.path.clear();
	}
	TempFileGuard &operator=(TempFileGuard &&other) noexcept {
		if (this != &other) {
			if (!path.empty()) {
				std::remove(path.c_str());
			}
			path = std::move(other.path);
			other.path.clear();
		}
		return *this;
	}
};

// Stage outputs beside their destination and publish only after a successful
// complete write. The same-directory rename avoids cross-filesystem failures.
class AtomicPdfOutput {
public:
	explicit AtomicPdfOutput(const string &destination_p) : destination(destination_p) {
		string pattern = destination + ".tmp-XXXXXX";
		std::vector<char> name(pattern.begin(), pattern.end());
		name.push_back('\0');
#ifdef _WIN32
		if (_mktemp_s(name.data(), name.size()) != 0)
			throw IOException("could not create temporary PDF path");
		int fd = _open(name.data(), _O_CREAT | _O_EXCL | _O_WRONLY | _O_BINARY, _S_IREAD | _S_IWRITE);
		if (fd < 0)
			throw IOException("could not create temporary PDF output");
		_close(fd);
#else
		int fd = mkstemp(name.data());
		if (fd < 0)
			throw IOException("could not create temporary PDF output beside '%s'", destination);
		close(fd);
#endif
		path = name.data();
	}
	~AtomicPdfOutput() {
		if (!path.empty())
			std::remove(path.c_str());
	}
	AtomicPdfOutput(const AtomicPdfOutput &) = delete;
	AtomicPdfOutput &operator=(const AtomicPdfOutput &) = delete;
	const string &TempPath() const {
		return path;
	}
	void Commit() {
#ifdef _WIN32
		if (!MoveFileExA(path.c_str(), destination.c_str(), MOVEFILE_REPLACE_EXISTING))
			throw IOException("could not replace PDF output '%s'", destination);
#else
		if (std::rename(path.c_str(), destination.c_str()) != 0)
			throw IOException("could not replace PDF output '%s'", destination);
#endif
		path.clear();
	}

private:
	string destination;
	string path;
};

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
static PdfDocHandle LoadRenderDoc(const string &fn, const string &path, ClientContext &ctx) {
	std::lock_guard<std::recursive_mutex> poppler_guard(PopplerMutex());
	string bytes;
	try {
		ReadAllBytes(ctx, path, bytes);
		if (bytes.size() > (size_t)NumericLimits<int>::Maximum()) {
			throw InvalidInputException("%s: '%s' is too large (%lld bytes; max ~2 GiB)", fn, path,
			                            (long long)bytes.size());
		}
		auto doc = unique_ptr<poppler::document>(
		    poppler::document::load_from_raw_data(bytes.data(), (int)bytes.size(), "", ""));
		if (!doc) {
			throw InvalidInputException("%s: could not open '%s' (missing, corrupt, or not a PDF)", fn, path);
		}
		if (doc->is_locked() || doc->is_encrypted()) {
			throw InvalidInputException("%s: '%s' is encrypted (use read_pdf with password := '...')", fn, path);
		}
		if (doc->pages() <= 0) {
			throw InvalidInputException("%s: '%s' has no readable pages", fn, path);
		}
		PreparePopplerForRendering();
		return PdfDocHandle {std::move(bytes), std::move(doc)};
	} catch (const InvalidInputException &) {
		throw;
	} catch (const std::exception &) {
		throw InvalidInputException("%s: could not open '%s' (missing, corrupt, or not a PDF)", fn, path);
	}
}

// BLOB overloads: pure in-memory open (no disk). Same validation as LoadRenderDoc.

// Escape the five predefined XML entities. Also used for HTML (a strict superset
// for text/attribute contexts of the characters we emit).
static void AppendXmlEscaped(string &out, const string &s) {
	for (char c : s) {
		switch (c) {
		case '&':
			out += "&amp;";
			break;
		case '<':
			out += "&lt;";
			break;
		case '>':
			out += "&gt;";
			break;
		case '"':
			out += "&quot;";
			break;
		case '\'':
			out += "&apos;";
			break;
		default:
			out.push_back(c);
			break;
		}
	}
}

// Format a coordinate compactly (avoids locale issues / trailing noise).
static string FmtCoord(double v) {
	char buf[32];
	snprintf(buf, sizeof(buf), "%.2f", v);
	return string(buf);
}

//===--------------------------------------------------------------------===//
// pdf_to_xml(path) — pdftoxml-style: <pdf2xml><page ..><word ..>..</word>..
//===--------------------------------------------------------------------===//
static string DocToXml(poppler::document &doc) {
	std::lock_guard<std::recursive_mutex> poppler_guard(PopplerMutex());
	string out = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<pdf2xml>\n";
	int n = doc.pages();
	for (int p = 0; p < n; p++) {
		unique_ptr<poppler::page> page(doc.create_page(p));
		if (!page) {
			continue;
		}
		auto rect = page->page_rect();
		out += "  <page number=\"" + std::to_string(p + 1) + "\" width=\"" + FmtCoord(rect.width()) + "\" height=\"" +
		       FmtCoord(rect.height()) + "\">\n";
		for (auto &b : MergeSpacelessBoxes(page->text_list(poppler::page::text_list_include_font))) {
			out += "    <word xMin=\"" + FmtCoord(b.x0) + "\" yMin=\"" + FmtCoord(b.y0) + "\" xMax=\"" +
			       FmtCoord(b.x1) + "\" yMax=\"" + FmtCoord(b.y1) + "\">";
			AppendXmlEscaped(out, b.text);
			out += "</word>\n";
		}
		out += "  </page>\n";
	}
	out += "</pdf2xml>\n";
	return out;
}

//===--------------------------------------------------------------------===//
// pdf_to_html(path) — one absolutely-positioned <div class="page"> per page,
// each word an absolutely-positioned <span> at its bbox (PDF points -> px).
//===--------------------------------------------------------------------===//
static string DocToHtml(poppler::document &doc) {
	std::lock_guard<std::recursive_mutex> poppler_guard(PopplerMutex());
	string out = "<!DOCTYPE html>\n<html>\n<head>\n<meta charset=\"utf-8\"/>\n"
	             "<style>.page{position:relative;border:1px solid #ccc;margin:8px auto;}"
	             ".page span{position:absolute;white-space:pre;}</style>\n</head>\n<body>\n";
	int n = doc.pages();
	for (int p = 0; p < n; p++) {
		unique_ptr<poppler::page> page(doc.create_page(p));
		if (!page) {
			continue;
		}
		auto rect = page->page_rect();
		out += "<div class=\"page\" id=\"page" + std::to_string(p + 1) + "\" style=\"width:" + FmtCoord(rect.width()) +
		       "px;height:" + FmtCoord(rect.height()) + "px;\">\n";
		for (auto &b : MergeSpacelessBoxes(page->text_list(poppler::page::text_list_include_font))) {
			double fs = b.has_font ? b.font_size : (b.y1 - b.y0 > 0 ? b.y1 - b.y0 : 10.0);
			out += "<span style=\"left:" + FmtCoord(b.x0) + "px;top:" + FmtCoord(b.y0) +
			       "px;font-size:" + FmtCoord(fs) + "px;\">";
			AppendXmlEscaped(out, b.text);
			out += "</span>\n";
		}
		out += "</div>\n";
	}
	out += "</body>\n</html>\n";
	return out;
}

//===--------------------------------------------------------------------===//
// pdf_to_svg(path, page[, dpi]) — REAL raster render of ONE 1-based page.
//
// The page is rasterized with poppler::page_renderer (the same render path the
// OCR code uses) and saved to a unique temp file as PNG via image::save(...,
// "png"). poppler's PNG writer uses libpng, which is ALREADY linked through
// poppler — no external process, no new dependency. The PNG bytes are read back,
// base64-encoded, and embedded as a <image href="data:image/png;base64,..."/>
// inside an <svg> sized to the page's POINT dimensions, so the raster scales to
// the page box. The temp file is always removed (RAII guard), even on error.
//===--------------------------------------------------------------------===//

// Portable temp directory (avoids std::filesystem, which is unavailable on some
// of the extension's build targets). Honors the standard env vars, falls back to
// /tmp (POSIX) or the current dir (Windows, where TEMP/TMP are virtually always
// set). Returns a directory path WITHOUT a trailing separator.
static string TempDir() {
	const char *candidates[] = {
#ifdef _WIN32
	    std::getenv("TEMP"), std::getenv("TMP"), "."
#else
	    std::getenv("TMPDIR"), std::getenv("TMP"), "/tmp"
#endif
	};
	for (const char *c : candidates) {
		if (c && *c) {
			string dir(c);
			while (dir.size() > 1 && (dir.back() == '/' || dir.back() == '\\')) {
				dir.pop_back();
			}
			return dir;
		}
	}
	return ".";
}

// Shared PNG rasterization + temp-file roundtrip used by BOTH pdf_to_svg (to embed base64 raster)
// and pdf_to_png (to return raw BLOB). Exact same render hints, UUID naming, TempFileGuard,
// image::save + binary read + magic validation as the original pdf_to_svg path.
static string RenderPageToPngBytes(poppler::document &doc, int32_t page_no, int32_t dpi, const string &fn_name) {
	PopplerDocGuard poppler_guard;
	PreparePopplerForRendering();

	unique_ptr<poppler::page> page(doc.create_page(page_no - 1));
	if (!page) {
		throw IOException("%s: could not read page %d", fn_name.c_str(), (int)page_no);
	}

	// Rasterize the page (same render hints as the OCR path and original pdf_to_svg).
	poppler::page_renderer renderer;
	renderer.set_render_hint(poppler::page_renderer::antialiasing, true);
	renderer.set_render_hint(poppler::page_renderer::text_antialiasing, true);
	poppler::image img = renderer.render_page(page.get(), dpi, dpi);
	if (!img.is_valid()) {
		throw IOException("%s: failed to render page %d", fn_name.c_str(), (int)page_no);
	}

	// Write the raster to a unique temp file as PNG. image::save() needs a real
	// on-disk path; we build one from a portable temp dir plus a random UUID for a
	// thread-safe, cross-platform unique name, and always remove it on scope exit.
#ifdef _WIN32
	const char sep = '\\';
#else
	const char sep = '/';
#endif
	string unique = BaseUUID::ToString(UUID::GenerateRandomUUID());
	string tmp_path = TempDir() + sep + fn_name + "_" + unique + ".png";
	TempFileGuard guard(tmp_path);

	if (!img.save(tmp_path, "png", dpi)) {
		// poppler returns false if it was built without a PNG writer, or on I/O
		// failure. Fail loudly — never silently degrade.
		throw IOException("%s: poppler could not write a PNG for page %d (this poppler build may lack "
		                  "the PNG image writer)",
		                  fn_name.c_str(), (int)page_no);
	}

	// Read the PNG bytes back.
	std::ifstream in(tmp_path, std::ios::binary);
	if (!in) {
		throw IOException("%s: could not reopen rendered PNG for page %d", fn_name.c_str(), (int)page_no);
	}
	string png((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
	in.close();
	if (png.size() < 8 || static_cast<unsigned char>(png[0]) != 0x89 || png[1] != 'P' || png[2] != 'N' ||
	    png[3] != 'G') {
		throw IOException("%s: rendered output for page %d is not a valid PNG", fn_name.c_str(), (int)page_no);
	}
	return png;
}

static string PngToSvg(poppler::document &doc, int32_t page_no, const string &png) {
	PopplerDocGuard poppler_guard;
	// Base64-encode the PNG via DuckDB's blob helper.
	string b64 = Blob::ToBase64(string_t(png.data(), static_cast<uint32_t>(png.size())));

	// We still need a page for the rect; recreate (cheap) or could thread the rect out of helper.
	unique_ptr<poppler::page> page(doc.create_page(page_no - 1));
	if (!page) {
		throw IOException("pdf_to_svg: could not read page %d", (int)page_no);
	}
	auto rect = page->page_rect();
	string w = FmtCoord(rect.width());
	string h = FmtCoord(rect.height());
	string out = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n";
	out += "<svg xmlns=\"http://www.w3.org/2000/svg\" xmlns:xlink=\"http://www.w3.org/1999/xlink\" width=\"" + w +
	       "\" height=\"" + h + "\" viewBox=\"0 0 " + w + " " + h + "\">\n";
	out += "<image width=\"" + w + "\" height=\"" + h + "\" href=\"data:image/png;base64," + b64 + "\"/>\n";
	out += "</svg>\n";
	return out;
}

static string DocToSvg(poppler::document &doc, int32_t page_no, int32_t dpi) {
	PopplerDocGuard poppler_guard;
	int n = doc.pages();
	if (page_no < 1 || page_no > n) {
		throw IOException("pdf_to_svg: page %d is out of range (document has %d page%s)", (int)page_no, n,
		                  n == 1 ? "" : "s");
	}
	if (dpi <= 0) {
		throw InvalidInputException("pdf_to_svg: dpi must be positive (got %d)", (int)dpi);
	}
	// Delegate the actual raster + temp PNG + read bytes to the shared helper (no duplication).
	string png = RenderPageToPngBytes(doc, page_no, dpi, "pdf_to_svg");

	return PngToSvg(doc, page_no, png);
}

//===--------------------------------------------------------------------===//
// BLOB overload scalar functions. These accept PDF content directly as BLOB
// (no path, no VFS). They call LoadBlobDoc then the shared *core* DocToX(doc&, ...)
// implementations so there is zero duplicated rendering logic.
//===--------------------------------------------------------------------===//

//===--------------------------------------------------------------------===//
// pdf_to_png(path VARCHAR, page INTEGER[, dpi INTEGER]) -> BLOB
// pdf_to_png(data BLOB, page INTEGER[, dpi INTEGER]) -> BLOB
//
// Real raster render of a single 1-based page to PNG bytes (as BLOB).
// Reuses LoadRenderDoc/LoadBlobDoc, RenderPageToPngBytes (the exact raster+
// TempFileGuard+image::save path from pdf_to_svg), and error text conventions.
// Default dpi matches pdf_to_svg (150). Validation 1..2400 per ocr_dpi style.
//===--------------------------------------------------------------------===//

static string DocToPng(poppler::document &doc, int32_t page_no, int32_t dpi) {
	PopplerDocGuard poppler_guard;
	int n = doc.pages();
	if (page_no < 1 || page_no > n) {
		throw IOException("pdf_to_png: page %d is out of range (document has %d page%s)", (int)page_no, n,
		                  n == 1 ? "" : "s");
	}
	if (dpi < 1 || dpi > 2400) {
		throw InvalidInputException("pdf_to_png: dpi must be between 1 and 2400 (got %d)", (int)dpi);
	}
	return RenderPageToPngBytes(doc, page_no, dpi, "pdf_to_png");
}

//===--------------------------------------------------------------------===//
// Low-level building blocks (Gemini checklist):
//   poppler_version() -> VARCHAR
//   pdf_to_png(pdf_blob, page, dpi) -> BLOB  (PNG)
//   tesseract_ocr(image_blob[, lang[, psm[, oem[, tessdata_dir[, preprocess[, vars[, config]]]]]]])
//
// pdf_to_png uses LoadBlobDoc + RenderPageToPngBytes for BLOB inputs.
// tesseract_ocr runs in-process OCR on an
// encoded image BLOB via pdf_ocr::RecognizeImageBlob (leptonica pixReadMem).
// Scalar overloads are positional (DuckDB scalars have no named-param map);
// table readers expose the same knobs as ocr_* named params including ocr_vars
// MAP + ocr_config.
//===--------------------------------------------------------------------===//

static void PopplerVersionFun(DataChunk &args, ExpressionState &state, Vector &result) {
	(void)args;
	(void)state;
	// Runtime linked version from poppler-cpp; POPPLER_VERSION is the compile-time
	// header macro (same string when headers match the dylib).
	result.Reference(Value(poppler::version_string()), count_t(args.size()));
}

// Prefix IO errors for ocr_image; avoid double-prefix if message already has it.
static void RethrowOcrImageError(const std::exception &e) {
	string msg = e.what();
	if (StringUtil::StartsWith(msg, "ocr_image:")) {
		throw IOException("%s", msg);
	}
	throw IOException("ocr_image: %s", msg);
}

// Shared executor for every tesseract_ocr overload (arity via ColumnCount).
// Flat GetValue loop so MAP / optional trailing args stay row-aligned.

//===--------------------------------------------------------------------===//
// ocr_image(blob, named…) — table-function image OCR with named params
// (DuckDB scalars cannot take named maps). One row per call:
//   text, confidence, format
// format := 'text' | 'hocr' | 'tsv'  (in-process Tess GetUTF8/HOCR/TSV).
//===--------------------------------------------------------------------===//

struct OcrImageBindData : public TableFunctionData {
	string image_blob; // copy of input BLOB bytes
	pdf_ocr::Options opt;
	string format = "text";
};

static unique_ptr<FunctionData> OcrImageBind(ClientContext &context, TableFunctionBindInput &input,
                                             vector<LogicalType> &return_types, vector<Identifier> &names) {
	(void)context;
	auto result = make_uniq<OcrImageBindData>();
	auto blob_v = input.inputs[0];
	if (blob_v.IsNull()) {
		throw InvalidInputException("ocr_image: image BLOB must not be NULL");
	}
	string_t blob = StringValue::Get(blob_v);
	result->image_blob.assign(blob.GetDataUnsafe(), blob.GetSize());

	result->opt.language = "eng";
	result->opt.psm = 3;
	result->opt.oem = 3;
	result->opt.preprocess = true;
	result->opt.dpi = 300;
	result->opt.best_effort = false;
	result->opt.backend = pdf_ocr::Backend::Tesseract;

	for (auto &kv : input.named_parameters) {
		// NULL named args keep defaults (same idea as optional SQL kwargs).
		if (kv.second.IsNull()) {
			continue;
		}
		auto key = StringUtil::Lower(kv.first.GetIdentifierName());
		if (key == "language" || key == "lang" || key == "ocr_language") {
			result->opt.language = StringValue::Get(kv.second);
			if (result->opt.language.empty()) {
				result->opt.language = "eng";
			}
		} else if (key == "psm" || key == "ocr_psm") {
			result->opt.psm = IntegerValue::Get(kv.second);
		} else if (key == "oem" || key == "ocr_oem") {
			result->opt.oem = IntegerValue::Get(kv.second);
		} else if (key == "tessdata_dir") {
			result->opt.tessdata_dir = StringValue::Get(kv.second);
		} else if (key == "preprocess" || key == "ocr_preprocess") {
			result->opt.preprocess = BooleanValue::Get(kv.second);
		} else if (key == "dpi" || key == "ocr_dpi") {
			result->opt.dpi = IntegerValue::Get(kv.second);
		} else if (key == "ocr_smooth") {
			result->opt.smooth = DoubleValue::Get(kv.second);
		} else if (key == "vars" || key == "ocr_vars") {
			ParseStringMapValueStd(kv.second, result->opt.vars, "ocr_image: vars");
		} else if (key == "config" || key == "ocr_config") {
			result->opt.config = StringValue::Get(kv.second);
		} else if (key == "backend" || key == "ocr_backend") {
			// BackendFromString already names the calling function in its error.
			result->opt.backend = pdf_ocr::BackendFromString(StringValue::Get(kv.second), "ocr_image");
		} else if (key == "format") {
			try {
				result->format = pdf_ocr::NormalizeOutputFormat(StringValue::Get(kv.second));
			} catch (const std::exception &e) {
				throw InvalidInputException("ocr_image: %s", string(e.what()));
			}
		} else {
			throw InvalidInputException("ocr_image: unknown named parameter '%s'", kv.first);
		}
	}
	if (result->opt.smooth < 0.0 || result->opt.smooth > 50.0) {
		throw InvalidInputException(
		    "ocr_smooth must be between 0 and 50 (tenths of a pixel at 300 DPI; maximum 5 pixels)");
	}
	if (result->opt.psm < 0 || result->opt.psm > 13) {
		throw InvalidInputException("ocr_image: psm must be between 0 and 13 (got %d)", result->opt.psm);
	}
	if (result->opt.oem < 0 || result->opt.oem > 3) {
		throw InvalidInputException("ocr_image: oem must be between 0 and 3 (got %d)", result->opt.oem);
	}
	if (result->opt.dpi < 1 || result->opt.dpi > 2400) {
		throw InvalidInputException("ocr_image: dpi must be between 1 and 2400 (got %d)", result->opt.dpi);
	}
	result->opt.format = result->format;

	return_types = {LogicalType::VARCHAR, LogicalType::DOUBLE, LogicalType::VARCHAR};
	names = {"text", "confidence", "format"};
	if (!result->opt.tessdata_dir.empty())
		PdfCheckAccess(context, result->opt.tessdata_dir, FileType::FILE_TYPE_DIR);
	if (!result->opt.config.empty())
		PdfCheckAccess(context, result->opt.config);
	return std::move(result);
}

struct OcrImageState : public GlobalTableFunctionState {
	bool done = false;
	idx_t MaxThreads() const override {
		return 1;
	}
};

static unique_ptr<GlobalTableFunctionState> OcrImageInit(ClientContext &, TableFunctionInitInput &) {
	return make_uniq<OcrImageState>();
}

static void OcrImageScan(ClientContext &context, TableFunctionInput &data_p, DataChunk &output) {
	(void)context;
	auto &bind = data_p.bind_data->Cast<OcrImageBindData>();
	auto &st = data_p.global_state->Cast<OcrImageState>();
	if (st.done) {
		output.SetChildCardinality(0);
		return;
	}
	st.done = true;
	// Empty BLOB is a hard error (not a zero-row success) — same as scalar path.
	if (bind.image_blob.empty()) {
		throw IOException("ocr_image: empty image BLOB");
	}
	pdf_ocr::TextResult r;
	try {
		r = pdf_ocr::RecognizeImageBlob(reinterpret_cast<const unsigned char *>(bind.image_blob.data()),
		                                bind.image_blob.size(), bind.opt);
	} catch (const std::exception &e) {
		RethrowOcrImageError(e);
	}
	OutString(output.data[0], 0, r.text);
	OutDouble(output.data[1], 0, static_cast<double>(r.confidence));
	OutString(output.data[2], 0, r.format.empty() ? bind.format : r.format);
	output.SetChildCardinality(1);
}

//===--------------------------------------------------------------------===//
// to_pdf(input_path[, output_path]) converts office/markup documents by
// selecting native macOS applications, then LibreOffice, without a shell.
//
// This is a runtime process, not a build/link dependency: the
// extension compiles and CI stays green on machines with no converter
// installed. If every converter is unavailable, we throw a clear, actionable
// IOException (mirroring the graceful-require pattern the OCR path uses).
//===--------------------------------------------------------------------===//

// Remove only the temporary tree itself; never follow symbolic links and
// never pass an environment-controlled path through a shell.
#ifndef _WIN32
static int PdfRemoveTempEntry(const char *path, const struct stat *, int, struct FTW *) {
	return std::remove(path);
}
#else
static void PdfRemoveTempTree(const string &path) {
	WIN32_FIND_DATAA entry;
	HANDLE find = FindFirstFileA((path + "\\*").c_str(), &entry);
	if (find != INVALID_HANDLE_VALUE) {
		do {
			string name(entry.cFileName);
			if (name == "." || name == "..")
				continue;
			string child = path + "\\" + name;
			if (entry.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
				if (entry.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)
					RemoveDirectoryA(child.c_str());
				else
					PdfRemoveTempTree(child);
			} else
				DeleteFileA(child.c_str());
		} while (FindNextFileA(find, &entry));
		FindClose(find);
	}
	RemoveDirectoryA(path.c_str());
}
#endif
struct TempDirGuard {
	std::string path;
	explicit TempDirGuard(std::string p) : path(std::move(p)) {
#ifdef _WIN32
		if (_mkdir(path.c_str()) != 0)
			throw IOException("to_pdf: failed to create temporary directory '%s'", path);
#else
		if (mkdir(path.c_str(), 0700) != 0)
			throw IOException("to_pdf: failed to create temporary directory '%s'", path);
#endif
	}
	~TempDirGuard() {
		if (path.empty())
			return;
#ifdef _WIN32
		PdfRemoveTempTree(path);
#else
		nftw(path.c_str(), PdfRemoveTempEntry, 32, FTW_DEPTH | FTW_PHYS);
#endif
	}
	TempDirGuard(const TempDirGuard &) = delete;
	TempDirGuard &operator=(const TempDirGuard &) = delete;
};

// True if `path` names an existing executable file.
static bool IsExecutable(const string &path) {
	if (path.empty()) {
		return false;
	}
#ifdef _WIN32
	return _access(path.c_str(), 0) == 0; // existence; Windows has no X bit
#else
	return access(path.c_str(), X_OK) == 0;
#endif
}

// Resolve a bare command name (no separator) against the entries of $PATH,
// returning the first executable match, or empty string if none.
static string WhichOnPath(const string &name) {
	const char *path_env = std::getenv("PATH");
	if (!path_env || !*path_env) {
		return string();
	}
#ifdef _WIN32
	const char list_sep = ';';
	const char dir_sep = '\\';
#else
	const char list_sep = ':';
	const char dir_sep = '/';
#endif
	string paths(path_env);
	size_t start = 0;
	while (start <= paths.size()) {
		size_t end = paths.find(list_sep, start);
		string dir = (end == string::npos) ? paths.substr(start) : paths.substr(start, end - start);
		if (!dir.empty()) {
			string candidate = dir;
			if (candidate.back() != dir_sep) {
				candidate += dir_sep;
			}
			candidate += name;
			if (IsExecutable(candidate)) {
				return candidate;
			}
		}
		if (end == string::npos) {
			break;
		}
		start = end + 1;
	}
	return string();
}

// Locate the LibreOffice binary (graceful-require). Resolution order, first hit
// wins:
//   1. env LIBREOFFICE_PATH  (explicit absolute path to the binary)
//   2. `soffice` on $PATH
//   3. `libreoffice` on $PATH
//   4. macOS app bundle: /Applications/LibreOffice.app/Contents/MacOS/soffice
//   5. none -> throw a clear, actionable IOException naming LibreOffice + install.
static string ResolveLibreOffice() {
	const char *explicit_path = std::getenv("LIBREOFFICE_PATH");
	if (explicit_path && *explicit_path && IsExecutable(explicit_path)) {
		return string(explicit_path);
	}
	string soffice = WhichOnPath("soffice");
	if (!soffice.empty()) {
		return soffice;
	}
	string libreoffice = WhichOnPath("libreoffice");
	if (!libreoffice.empty()) {
		return libreoffice;
	}
	static const char *kBundle = "/Applications/LibreOffice.app/Contents/MacOS/soffice";
	if (IsExecutable(kBundle)) {
		return string(kBundle);
	}
	throw IOException(
	    "to_pdf: could not find a LibreOffice converter. Install LibreOffice — macOS: `brew install --cask "
	    "libreoffice`; Debian/Ubuntu: `apt-get install libreoffice`; Windows: https://www.libreoffice.org/download. "
	    "The `soffice`/`libreoffice` binary is auto-detected on $PATH (and the macOS app bundle); if yours is in a "
	    "non-standard location, set the LIBREOFFICE_PATH environment variable to the binary's absolute path.");
}

// Split a path into directory, basename-without-extension, and extension.
// Coordinate-system-free string surgery (no std::filesystem, which does not
// compile on this target). A path with no directory separator has empty `dir`.
static void SplitPath(const string &path, string &dir, string &stem, string &ext) {
	size_t slash = path.find_last_of("/\\");
	string fname = (slash == string::npos) ? path : path.substr(slash + 1);
	dir = (slash == string::npos) ? string() : path.substr(0, slash);
	size_t dot = fname.find_last_of('.');
	if (dot == string::npos || dot == 0) {
		stem = fname;
		ext = string();
	} else {
		stem = fname.substr(0, dot);
		ext = fname.substr(dot); // includes the leading '.'
	}
}

// Spawn without a shell: filenames are passed as literal arguments.
static int RunCapture(const vector<string> &args, string &output) {
	output.clear();
	const size_t limit = 65536;
#ifdef _WIN32
	// CreateProcess takes a single command line. Quote arguments according to
	// the Microsoft CRT rules so spaces, quotes and backslashes stay literal.
	auto quote = [](const string &arg) {
		string result = "\"";
		size_t slashes = 0;
		for (char c : arg) {
			if (c == '\\') {
				++slashes;
				continue;
			}
			if (c == '"') {
				result.append(slashes * 2 + 1, '\\');
				result += c;
			} else {
				result.append(slashes, '\\');
				result += c;
			}
			slashes = 0;
		}
		result.append(slashes * 2, '\\');
		result += '"';
		return result;
	};
	string command;
	for (const auto &arg : args) {
		if (!command.empty())
			command += ' ';
		command += quote(arg);
	}
	SECURITY_ATTRIBUTES sa = {sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
	HANDLE read_pipe = nullptr, write_pipe = nullptr;
	if (!CreatePipe(&read_pipe, &write_pipe, &sa, 0))
		throw IOException("to_pdf: failed to create process pipe");
	SetHandleInformation(read_pipe, HANDLE_FLAG_INHERIT, 0);
	STARTUPINFOA startup = {};
	startup.cb = sizeof(startup);
	startup.dwFlags = STARTF_USESTDHANDLES;
	startup.hStdOutput = write_pipe;
	startup.hStdError = write_pipe;
	startup.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
	PROCESS_INFORMATION process = {};
	std::vector<char> mutable_command(command.begin(), command.end());
	mutable_command.push_back('\0');
	BOOL started = CreateProcessA(args[0].c_str(), mutable_command.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW,
	                              nullptr, nullptr, &startup, &process);
	CloseHandle(write_pipe);
	if (!started) {
		CloseHandle(read_pipe);
		throw IOException("to_pdf: failed to spawn converter");
	}
	auto deadline = std::chrono::steady_clock::now() + std::chrono::minutes(2);
	char buf[4096];
	DWORD status = STILL_ACTIVE;
	while (status == STILL_ACTIVE) {
		DWORD available = 0;
		if (PeekNamedPipe(read_pipe, nullptr, 0, nullptr, &available, nullptr) && available) {
			DWORD n = 0;
			if (ReadFile(read_pipe, buf, std::min<DWORD>(available, sizeof(buf)), &n, nullptr) && output.size() < limit)
				output.append(buf, std::min(static_cast<size_t>(n), limit - output.size()));
		}
		GetExitCodeProcess(process.hProcess, &status);
		if (std::chrono::steady_clock::now() >= deadline && status == STILL_ACTIVE) {
			TerminateProcess(process.hProcess, 1);
			WaitForSingleObject(process.hProcess, INFINITE);
			CloseHandle(read_pipe);
			CloseHandle(process.hThread);
			CloseHandle(process.hProcess);
			throw IOException("to_pdf: converter conversion timed out after 120 seconds");
		}
		if (status == STILL_ACTIVE)
			WaitForSingleObject(process.hProcess, 20);
	}
	DWORD available = 0;
	while (PeekNamedPipe(read_pipe, nullptr, 0, nullptr, &available, nullptr) && available) {
		DWORD n = 0;
		if (!ReadFile(read_pipe, buf, std::min<DWORD>(available, sizeof(buf)), &n, nullptr) || !n)
			break;
		if (output.size() < limit)
			output.append(buf, std::min(static_cast<size_t>(n), limit - output.size()));
	}
	CloseHandle(read_pipe);
	CloseHandle(process.hThread);
	CloseHandle(process.hProcess);
	return static_cast<int>(status);
#else
	int fds[2];
	if (pipe(fds) != 0)
		throw IOException("to_pdf: failed to create process pipe");
	std::vector<char *> argv;
	for (const auto &arg : args)
		argv.push_back(const_cast<char *>(arg.c_str()));
	argv.push_back(nullptr);
	pid_t child = fork();
	if (child < 0) {
		close(fds[0]);
		close(fds[1]);
		throw IOException("to_pdf: failed to spawn converter");
	}
	if (child == 0) {
		close(fds[0]);
		dup2(fds[1], STDOUT_FILENO);
		dup2(fds[1], STDERR_FILENO);
		close(fds[1]);
		execvp(argv[0], argv.data());
		_exit(127);
	}
	close(fds[1]);
	auto deadline = std::chrono::steady_clock::now() + std::chrono::minutes(2);
	char buf[4096];
	for (;;) {
		if (std::chrono::steady_clock::now() >= deadline) {
			kill(child, SIGKILL);
			while (waitpid(child, nullptr, 0) < 0 && errno == EINTR) {
			}
			close(fds[0]);
			throw IOException("to_pdf: converter conversion timed out after 120 seconds");
		}
		struct pollfd pfd = {fds[0], POLLIN | POLLHUP, 0};
		int ready = poll(&pfd, 1, 100);
		if (ready < 0 && errno == EINTR)
			continue;
		if (ready < 0) {
			kill(child, SIGKILL);
			waitpid(child, nullptr, 0);
			close(fds[0]);
			throw IOException("to_pdf: process output failed");
		}
		if (!ready)
			continue;
		ssize_t n = read(fds[0], buf, sizeof(buf));
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			break;
		if (output.size() < limit)
			output.append(buf, std::min(static_cast<size_t>(n), limit - output.size()));
	}
	close(fds[0]);
	int status = 0;
	for (;;) {
		pid_t done = waitpid(child, &status, WNOHANG);
		if (done == child)
			break;
		if (done < 0 && errno != EINTR)
			throw IOException("to_pdf: failed waiting for converter");
		if (std::chrono::steady_clock::now() >= deadline) {
			kill(child, SIGKILL);
			while (waitpid(child, nullptr, 0) < 0 && errno == EINTR) {
			}
			throw IOException("to_pdf: converter conversion timed out after 120 seconds");
		}
		poll(nullptr, 0, 50);
	}
	return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
#endif
}

// Convert `input_path` to a PDF written at `output_path`, returning output_path.
// LibreOffice cannot name its output directly (it writes
// <outdir>/<input-stem>.pdf), so we convert into a unique temp outdir and then
// move the produced file to `output_path`. A unique per-call user-profile dir
// avoids the "another LibreOffice instance is running" lock.
static string ConvertWithLibreOffice(const string &input_path, const string &output_path) {
	{
		std::ifstream input_check(input_path.c_str(), std::ios::binary);
		if (!input_check.good()) {
			throw IOException("to_pdf: input file '%s' does not exist or is not readable", input_path);
		}
	}
	string soffice = ResolveLibreOffice();

#ifdef _WIN32
	const char sep = '\\';
#else
	const char sep = '/';
#endif
	string base = TempDir();
	string unique = BaseUUID::ToString(UUID::GenerateRandomUUID());
	string profile_dir = base + sep + "to_pdf_profile_" + unique;
	string out_dir = base + sep + "to_pdf_out_" + unique;
	TempDirGuard profile_guard(profile_dir);
	TempDirGuard out_guard(out_dir);

	// Percent-encode the profile path for the file URI (including spaces).
#ifdef _WIN32
	string profile_uri = "file:///";
#else
	string profile_uri = "file://";
#endif
	const char *hex = "0123456789ABCDEF";
	for (unsigned char c : profile_dir) {
#ifdef _WIN32
		if (c == '\\') {
			profile_uri += '/';
			continue;
		}
		if (c == ':') {
			profile_uri += ':';
			continue;
		}
#endif
		if (std::isalnum(c) || c == '/' || c == '-' || c == '_' || c == '.' || c == '~')
			profile_uri += c;
		else {
			profile_uri += '%';
			profile_uri += hex[c >> 4];
			profile_uri += hex[c & 15];
		}
	}
	vector<string> args {soffice,        "--headless", "-env:UserInstallation=" + profile_uri,
	                     "--convert-to", "pdf",        "--outdir",
	                     out_dir,        input_path};
	string captured;
	int rc = RunCapture(args, captured);
	if (rc != 0)
		throw IOException("to_pdf: LibreOffice failed with exit status %d: %s", rc,
		                  captured.empty() ? "(no output)" : captured);

	// LibreOffice names the output <out_dir>/<input-stem>.pdf.
	string in_dir, in_stem, in_ext;
	SplitPath(input_path, in_dir, in_stem, in_ext);
	string produced = out_dir + sep + in_stem + ".pdf";

	std::ifstream check(produced, std::ios::binary);
	if (!check.good()) {
		throw IOException("to_pdf: LibreOffice did not produce a PDF for '%s' (exit status %d). soffice output: %s",
		                  input_path, rc, captured.empty() ? "(none)" : captured);
	}

	// Validate the produced file starts with the PDF magic bytes; fail loud
	// otherwise (mirrors the PNG-magic check in pdf_to_svg).
	char magic[5] = {0};
	check.read(magic, 5);
	check.close();
	if (string(magic, 5) != "%PDF-") {
		throw IOException("to_pdf: the file LibreOffice produced for '%s' is not a valid PDF (missing %%PDF- header)",
		                  input_path);
	}

	// Copy into a same-directory staging file before atomically replacing the destination.
	AtomicPdfOutput staged(output_path);
	std::ifstream src(produced, std::ios::binary);
	std::ofstream dst(staged.TempPath(), std::ios::binary | std::ios::trunc);
	if (!src || !dst)
		throw IOException("to_pdf: could not write converted PDF to '%s'", output_path);
	dst << src.rdbuf();
	dst.close();
	if (!dst || src.bad())
		throw IOException("to_pdf: failed writing converted PDF to '%s'", output_path);
	staged.Commit();

	return output_path;
}

#ifdef __APPLE__
static bool OfficeApplicationInstalled(const string &bundle_id) {
	CFStringRef identifier = CFStringCreateWithCString(nullptr, bundle_id.c_str(), kCFStringEncodingUTF8);
	if (!identifier)
		return false;
	CFArrayRef urls = LSCopyApplicationURLsForBundleIdentifier(identifier, nullptr);
	CFRelease(identifier);
	bool installed = false;
	if (urls) {
		for (CFIndex i = 0; i < CFArrayGetCount(urls); ++i) {
			auto url = static_cast<CFURLRef>(CFArrayGetValueAtIndex(urls, i));
			if (CFURLResourceIsReachable(url, nullptr)) {
				installed = true;
				break;
			}
		}
	}
	if (urls)
		CFRelease(urls);
	return installed;
}

static void ConvertWithMacApplication(const pdf_office::Application &app, const string &input_path,
                                      const string &output_path) {
	// Opening a private copy avoids touching or closing an existing user document.
	string unique = BaseUUID::ToString(UUID::GenerateRandomUUID());
	string workspace = TempDir() + "/to_pdf_native_" + unique;
	TempDirGuard guard(workspace);
	string dir, stem, ext;
	SplitPath(input_path, dir, stem, ext);
	string private_input = workspace + "/" + unique + ext;
	string captured;
	if (RunCapture({"/usr/bin/ditto", input_path, private_input}, captured) != 0)
		throw IOException("could not copy conversion input: %s", captured);
	string produced = workspace + "/export.pdf";
	int rc = RunCapture({"/usr/bin/osascript", "-e", pdf_office::Script(app), "--", private_input, produced}, captured);
	if (rc != 0)
		throw IOException("export failed (status %d): %s", rc, captured);
	std::ifstream src(produced, std::ios::binary);
	char magic[5] = {};
	src.read(magic, sizeof(magic));
	if (!src || string(magic, sizeof(magic)) != "%PDF-")
		throw IOException("export did not produce a PDF");
	src.seekg(0);
	AtomicPdfOutput staged(output_path);
	std::ofstream dst(staged.TempPath(), std::ios::binary | std::ios::trunc);
	if (!dst)
		throw IOException("could not stage converted PDF");
	dst << src.rdbuf();
	dst.close();
	if (!dst || src.bad())
		throw IOException("failed writing converted PDF");
	staged.Commit();
}
#endif

static string ConvertToPdf(const string &input_path, const string &output_path) {
#ifdef __APPLE__
	struct stat info;
	if (stat(input_path.c_str(), &info) != 0)
		throw IOException("to_pdf: input file '%s' does not exist or is not readable", input_path);
	string dir, stem, ext;
	SplitPath(input_path, dir, stem, ext);
	try {
		pdf_office::Convert(
		    pdf_office::Applications(ext),
		    [&](const pdf_office::Application &app) {
			    if (!OfficeApplicationInstalled(app.bundle_id))
				    return false;
			    ConvertWithMacApplication(app, input_path, output_path);
			    return true;
		    },
		    [&]() { ConvertWithLibreOffice(input_path, output_path); });
	} catch (const std::exception &error) {
		throw IOException("to_pdf: conversion failed: %s", error.what());
	}
	return output_path;
#else
	return ConvertWithLibreOffice(input_path, output_path);
#endif
}

// Default output path: the input path with its extension swapped to `.pdf`.
static string DefaultPdfOutput(const string &input_path) {
	string dir, stem, ext;
	SplitPath(input_path, dir, stem, ext);
#ifdef _WIN32
	const char sep = '\\';
#else
	const char sep = '/';
#endif
	string out = dir.empty() ? stem : (dir + sep + stem);
	out += ".pdf";
	return out;
}

static void ToPdfFun(DataChunk &args, ExpressionState &state, Vector &result) {
	PdfCheckProcessAccess(state.GetContext());
	UnaryExecutor::Execute<string_t, string_t>(args.data[0], result, args.size(), [&](string_t in) {
		string input_path = in.GetString();
		PdfCheckAccess(state.GetContext(), input_path);
		PdfCheckAccess(state.GetContext(), DefaultPdfOutput(input_path));
		return StringVector::AddString(result, ConvertToPdf(input_path, DefaultPdfOutput(input_path)));
	});
}
static void ToPdfOutFun(DataChunk &args, ExpressionState &state, Vector &result) {
	PdfCheckProcessAccess(state.GetContext());
	PdfCheckPairArgs(state.GetContext(), args);
	BinaryExecutor::Execute<string_t, string_t, string_t>(
	    args.data[0], args.data[1], result, args.size(), [&](string_t in, string_t out) {
		    return StringVector::AddString(result, ConvertToPdf(in.GetString(), out.GetString()));
	    });
}

//===--------------------------------------------------------------------===//
// write_pdf(content [, output_path]) — NATIVE in-process PDF author using libharu.
// Two overloads:
//   write_pdf(content) -> writes to temp .pdf (TempDir + UUID), returns path
//   write_pdf(content, output_path) -> writes to given path, returns it
// NULL (content or output_path) propagates to NULL result (via executor).
// Rendering: Letter (612x792), 0.75in=54pt margins, Helvetica 10pt in
// WinAnsiEncoding (text outside cp1252 raises InvalidInputException), \n-split +
// word-wrap + auto-paginate. Tabs expanded to 4 spaces. Empty content yields
// one blank (valid) page. On any libharu or I/O failure: IOException (no silent
// truncation).
//===--------------------------------------------------------------------===//

// libharu error context for the C callback.
struct HpdfError {
	HPDF_STATUS error_no = 0;
	HPDF_STATUS detail_no = 0;
};

static void HpdfErrorHandler(HPDF_STATUS error_no, HPDF_STATUS detail_no, void *user_data) {
	if (user_data) {
		auto *e = static_cast<HpdfError *>(user_data);
		e->error_no = error_no;
		e->detail_no = detail_no;
	}
}

// RAII: guarantee HPDF_Free even if we throw.
struct HpdfDocGuard {
	HPDF_Doc pdf = nullptr;
	explicit HpdfDocGuard(HPDF_Doc p) : pdf(p) {
	}
	~HpdfDocGuard() {
		if (pdf) {
			HPDF_Free(pdf);
		}
	}
	HpdfDocGuard(const HpdfDocGuard &) = delete;
	HpdfDocGuard &operator=(const HpdfDocGuard &) = delete;
};

static string ExpandTabs(const string &s) {
	string r;
	r.reserve(s.size() + (s.size() / 4));
	for (char c : s) {
		if (c == '\t') {
			r += "    ";
		} else {
			r.push_back(c);
		}
	}
	return r;
}

// Word-wrap a single logical line using the page's current font metrics.
static std::vector<string> WrapLine(HPDF_Page page, const string &line, double max_width) {
	std::vector<string> out;
	string l = line;
	// strip trailing CR from \r\n
	if (!l.empty() && l.back() == '\r') {
		l.pop_back();
	}
	if (l.empty()) {
		out.emplace_back();
		return out;
	}
	std::istringstream iss(l);
	std::vector<string> words;
	string w;
	while (iss >> w) {
		words.push_back(std::move(w));
	}
	if (words.empty()) {
		out.emplace_back();
		return out;
	}
	// A word wider than the page on its own: split it across lines at the width
	// boundary. Without this the word is emitted as one line that runs off the
	// page, and poppler clips the overflow on read-back, so the text is silently
	// lost (a 2000-character token round-tripped as 112 characters). The input
	// is WinAnsi by this point, so byte offsets are character offsets.
	auto split_wide_word = [&](const string &word) {
		string rest = word;
		while (HPDF_Page_TextWidth(page, rest.c_str()) > max_width) {
			// Largest prefix that fits; advances are positive so width grows with
			// the prefix and binary search applies. At least one byte per line.
			size_t lo = 1, hi = rest.size(), best = 1;
			while (lo <= hi) {
				size_t mid = lo + (hi - lo) / 2;
				if (HPDF_Page_TextWidth(page, rest.substr(0, mid).c_str()) <= max_width) {
					best = mid;
					lo = mid + 1;
				} else {
					hi = mid - 1;
				}
			}
			out.push_back(rest.substr(0, best));
			rest = rest.substr(best);
		}
		return rest;
	};
	string cur;
	for (const auto &word : words) {
		if (HPDF_Page_TextWidth(page, word.c_str()) > max_width) {
			if (!cur.empty()) {
				out.push_back(cur);
				cur.clear();
			}
			cur = split_wide_word(word);
			continue;
		}
		string trial = cur.empty() ? word : (cur + " " + word);
		double tw = HPDF_Page_TextWidth(page, trial.c_str());
		if (tw > max_width && !cur.empty()) {
			out.push_back(cur);
			cur = word;
		} else {
			cur = std::move(trial);
		}
	}
	if (!cur.empty()) {
		out.push_back(cur);
	}
	return out;
}

static string Utf8ToWinAnsi(const string &s, const char *field) {
	string out;
	auto error = pdf_winansi::Utf8ToWinAnsi(s, field, out);
	if (!error.empty()) {
		throw InvalidInputException("write_pdf: " + error);
	}
	return out;
}

struct PdfWriteOptions {
	string title;
	string author;
	string header;
	string footer;
	double font_size = 10.0;
	string page_size = "letter";
	double margin = 54.0;
};

// Core text->PDF renderer using libharu.
// Extracted so both write_pdf scalar AND the COPY (FORMAT pdf) CopyFunction
// finalize can use exactly the same logic with no behavior divergence.
// Defaults (letter/10pt/54pt/no meta/hf) exactly reproduce prior behavior for BWC.
static void RenderTextToPdf(const string &content, const string &output_path,
                            const PdfWriteOptions &opts = PdfWriteOptions()) {
	HpdfError err_ctx;
	HPDF_Doc pdf = HPDF_New(HpdfErrorHandler, &err_ctx);
	if (!pdf) {
		throw IOException("write_pdf: HPDF_New failed to create document (libharu error %u:%u).", err_ctx.error_no,
		                  err_ctx.detail_no);
	}
	HpdfDocGuard guard(pdf);

	HPDF_STATUS st;

	// Title and author are PDF text strings, which hold any Unicode as UTF-16BE. libharu writes them that way
	// through its UTF-8 encoder, but only within the BMP: it turns anything above U+FFFF into a space, so that
	// raises instead.
	if (!opts.title.empty() || !opts.author.empty()) {
		if (HPDF_UseUTFEncodings(pdf) != HPDF_OK || HPDF_SetCurrentEncoder(pdf, "UTF-8") != HPDF_OK) {
			throw IOException("write_pdf: libharu could not select its UTF-8 encoder (error %u:%u).", err_ctx.error_no,
			                  err_ctx.detail_no);
		}
	}
	auto set_info = [&](HPDF_InfoType type, const string &value, const char *field) {
		if (value.empty()) {
			return;
		}
		for (idx_t pos = 0, char_index = 1; pos < value.size(); char_index++) {
			utf8proc_int32_t cp;
			const auto *bytes = reinterpret_cast<const utf8proc_uint8_t *>(value.data() + pos);
			const auto len = utf8proc_iterate(bytes, static_cast<utf8proc_ssize_t>(value.size() - pos), &cp);
			if (len <= 0) {
				throw InvalidInputException("write_pdf: %s is not valid UTF-8 at byte %llu.", field, pos);
			}
			if (cp > 0xFFFF) {
				throw InvalidInputException("write_pdf: %s character %llu, '%s' (U+%04X), is outside the Basic "
				                            "Multilingual Plane, which the PDF writer cannot store.",
				                            field, char_index, value.substr(pos, len), static_cast<uint32_t>(cp));
			}
			if (cp == 0) {
				// HPDF_SetInfoAttr takes a C string, so a NUL silently truncates the
				// title/author at that point on write.
				throw InvalidInputException("write_pdf: %s character %llu is NUL (U+0000), which cannot be "
				                            "stored in a PDF text string.",
				                            field, char_index);
			}
			pos += len;
		}
		if (HPDF_SetInfoAttr(pdf, type, value.c_str()) != HPDF_OK) {
			throw IOException("write_pdf: could not set the %s (libharu error %u:%u).", field, err_ctx.error_no,
			                  err_ctx.detail_no);
		}
	};
	set_info(HPDF_INFO_TITLE, opts.title, "title");
	set_info(HPDF_INFO_AUTHOR, opts.author, "author");

	// Resolve page size (support letter/a4/legal); use HPDF_* enums for SetSize, known dims for layout math
	string ps = StringUtil::Lower(opts.page_size);
	double PAGE_W;
	double PAGE_H;
	HPDF_PageSizes hpdf_size;
	if (ps == "letter") {
		PAGE_W = 612.0;
		PAGE_H = 792.0;
		hpdf_size = HPDF_PAGE_SIZE_LETTER;
	} else if (ps == "a4") {
		PAGE_W = 595.276;
		PAGE_H = 841.89;
		hpdf_size = HPDF_PAGE_SIZE_A4;
	} else if (ps == "legal") {
		PAGE_W = 612.0;
		PAGE_H = 1008.0;
		hpdf_size = HPDF_PAGE_SIZE_LEGAL;
	} else {
		// Should be validated upstream for COPY; for safety fall back (keeps BWC for write_pdf default)
		PAGE_W = 612.0;
		PAGE_H = 792.0;
		hpdf_size = HPDF_PAGE_SIZE_LETTER;
	}

	const double MARGIN = opts.margin;
	const double TEXT_W = PAGE_W - 2.0 * MARGIN;
	const double TOP = PAGE_H - MARGIN;
	const double BOTTOM = MARGIN;
	const double LINE_H = opts.font_size + 4.0; // preserve 14pt leading at default 10pt

	HPDF_Font font = HPDF_GetFont(pdf, "Helvetica", "WinAnsiEncoding");
	if (!font) {
		throw IOException("write_pdf: HPDF_GetFont('Helvetica', 'WinAnsiEncoding') failed.");
	}
	const string header = Utf8ToWinAnsi(opts.header, "header");
	const string footer = Utf8ToWinAnsi(opts.footer, "footer");

	// Header/footer font size (font_size-2, min 6) used inside margin bands
	auto draw_centered = [&](HPDF_Page p, const string &text, double y, double fs, const char *field) {
		if (text.empty())
			return;
		HPDF_Page_SetFontAndSize(p, font, fs);
		double tw = HPDF_Page_TextWidth(p, text.c_str());
		if (tw > PAGE_W) {
			// The band holds one centered line: over-wide text starts off the
			// left edge and poppler clips the overflow on read-back, silently
			// losing it (a 600-character header round-tripped as 106). The
			// band has no room to wrap into, so reject it like any other
			// unprintable input.
			throw InvalidInputException(
			    "write_pdf: %s text is wider than the page (%.0f points wide, page is %.0f); shorten it.", field, tw,
			    PAGE_W);
		}
		double x = (PAGE_W - tw) / 2.0;
		HPDF_STATUS bst = HPDF_Page_BeginText(p);
		if (bst != HPDF_OK) {
			throw IOException("write_pdf: HPDF_Page_BeginText failed (status %u).", bst);
		}
		bst = HPDF_Page_TextOut(p, x, y, text.c_str());
		if (bst != HPDF_OK) {
			throw IOException("write_pdf: HPDF_Page_TextOut failed (status %u).", bst);
		}
		bst = HPDF_Page_EndText(p);
		if (bst != HPDF_OK) {
			throw IOException("write_pdf: HPDF_Page_EndText failed (status %u).", bst);
		}
	};

	int page_num = 0;

	auto create_page = [&](HPDF_Page &pg) {
		pg = HPDF_AddPage(pdf);
		page_num++;
		HPDF_STATUS st = HPDF_Page_SetSize(pg, hpdf_size, HPDF_PAGE_PORTRAIT);
		if (st != HPDF_OK) {
			throw IOException("write_pdf: HPDF_Page_SetSize on new page failed (status %u).", st);
		}
		HPDF_Page_SetFontAndSize(pg, font, opts.font_size);
		// draw header inside top margin band (if any)
		if (!header.empty()) {
			double hfsz = std::max(6.0, opts.font_size - 2.0);
			draw_centered(pg, header, PAGE_H - (MARGIN / 2.0), hfsz, "header");
			HPDF_Page_SetFontAndSize(pg, font, opts.font_size); // restore for body text
		}
	};

	auto draw_footer = [&](HPDF_Page pg) {
		if (footer.empty())
			return;
		double hfsz = std::max(6.0, opts.font_size - 2.0);
		string ftext = footer;
		// clean optional {page} placeholder support
		size_t pos = 0;
		while ((pos = ftext.find("{page}", pos)) != string::npos) {
			ftext.replace(pos, 6, std::to_string(page_num));
			pos += 1;
		}
		draw_centered(pg, ftext, MARGIN / 2.0, hfsz, "footer");
		HPDF_Page_SetFontAndSize(pg, font, opts.font_size); // restore (harmless if no body after)
	};

	HPDF_Page page = nullptr;
	create_page(page);

	double y = TOP;

	string expanded = ExpandTabs(Utf8ToWinAnsi(content, "content"));
	std::istringstream lines(expanded);
	string line;
	bool emitted_any = false;

	while (std::getline(lines, line)) {
		auto wrapped = WrapLine(page, line, TEXT_W);
		for (const auto &wline : wrapped) {
			emitted_any = true;
			if (y < BOTTOM + LINE_H * 0.5) {
				draw_footer(page);
				create_page(page);
				y = TOP;
			}
			st = HPDF_Page_BeginText(page);
			if (st != HPDF_OK) {
				throw IOException("write_pdf: HPDF_Page_BeginText failed (status %u).", st);
			}
			st = HPDF_Page_TextOut(page, MARGIN, y, wline.c_str());
			if (st != HPDF_OK) {
				throw IOException("write_pdf: HPDF_Page_TextOut failed (status %u).", st);
			}
			st = HPDF_Page_EndText(page);
			if (st != HPDF_OK) {
				throw IOException("write_pdf: HPDF_Page_EndText failed (status %u).", st);
			}
			y -= LINE_H;
		}
	}

	// always draw footer on the (last) page; header already drawn at creation
	draw_footer(page);

	if (!emitted_any) {
		// empty content: one blank page (with possible header/footer) is already present — valid PDF
	}

	st = HPDF_SaveToFile(pdf, output_path.c_str());
	if (st != HPDF_OK) {
		throw IOException("write_pdf: HPDF_SaveToFile('%s') failed (status %u) — check that the path is writable and "
		                  "the parent directory exists.",
		                  output_path.c_str(), st);
	}

	// guard ~ calls HPDF_Free
}

static string WritePdfImpl(const string &content, const string &output_path) {
	AtomicPdfOutput staged(output_path);
	RenderTextToPdf(content, staged.TempPath());
	staged.Commit();
	return output_path;
}

static void WritePdfFun(DataChunk &args, ExpressionState &state, Vector &result) {
	UnaryExecutor::Execute<string_t, string_t>(args.data[0], result, args.size(), [&](string_t content) {
#ifdef _WIN32
		const char sep = '\\';
#else
		const char sep = '/';
#endif
		string unique = BaseUUID::ToString(UUID::GenerateRandomUUID());
		string tmp_path = TempDir() + sep + "write_pdf_" + unique + ".pdf";
		PdfCheckAccess(state.GetContext(), tmp_path);
		return StringVector::AddString(result, WritePdfImpl(content.GetString(), tmp_path));
	});
}

static void WritePdfOutFun(DataChunk &args, ExpressionState &state, Vector &result) {
	BinaryExecutor::Execute<string_t, string_t, string_t>(
	    args.data[0], args.data[1], result, args.size(), [&](string_t content, string_t outpath) {
		    PdfCheckAccess(state.GetContext(), outpath.GetString());
		    return StringVector::AddString(result, WritePdfImpl(content.GetString(), outpath.GetString()));
	    });
}

//===--------------------------------------------------------------------===//
// COPY ... TO 'file.pdf' (FORMAT pdf) — uses the same RenderTextToPdf core.
// Produces one text line per input row (columns joined by single space; NULLs become empty).
// Accumulates in global buffer (mutex-protected), writes via Render in finalize.
// Only copy_to (write); row order preserved by forcing REGULAR (serial) execution.
//===--------------------------------------------------------------------===//

struct PdfCopyBindData : public TableFunctionData {
	string file_path;
	vector<string> column_names;
	vector<LogicalType> column_types;
	PdfWriteOptions write_opts;
};

struct PdfCopyGlobalState : public GlobalFunctionData {
	string buffer;
	mutex lock;
};

struct PdfCopyLocalState : public LocalFunctionData {
	string buffer;
};

static string PdfGetStringOption(const vector<Value> &set, const string &lopt) {
	if (set.empty()) {
		return string();
	}
	Value v = set[0];
	if (v.type().id() == LogicalTypeId::LIST) {
		auto children = ListValue::GetChildren(v);
		if (children.empty()) {
			return string();
		}
		v = children[0];
	}
	if (v.IsNull()) {
		return string();
	}
	if (v.type().id() != LogicalTypeId::VARCHAR) {
		throw BinderException("\"%s\" expects a string argument", lopt.c_str());
	}
	return v.GetValue<string>();
}

static double PdfGetDoubleOption(const vector<Value> &set, const string &lopt) {
	if (set.empty()) {
		throw BinderException("\"%s\" expects a numeric argument", lopt.c_str());
	}
	Value v = set[0];
	if (v.type().id() == LogicalTypeId::LIST) {
		auto children = ListValue::GetChildren(v);
		if (children.empty()) {
			throw BinderException("\"%s\" expects a numeric argument", lopt.c_str());
		}
		v = children[0];
	}
	if (v.IsNull()) {
		throw BinderException("\"%s\" expects a numeric argument", lopt.c_str());
	}
	try {
		Value d = v.DefaultCastAs(LogicalType::DOUBLE);
		return d.GetValue<double>();
	} catch (...) {
		throw BinderException("\"%s\" expects a numeric value", lopt.c_str());
	}
}

static unique_ptr<FunctionData> PdfCopyBind(ClientContext &context, CopyFunctionBindInput &input,
                                            const vector<Identifier> &names, const vector<LogicalType> &sql_types) {
	auto result = make_uniq<PdfCopyBindData>();
	result->file_path = input.info.file_path;
	for (auto &name : names) {
		result->column_names.push_back(name.GetIdentifierName());
	}
	result->column_types = sql_types;

	// Parse (case-insensitive keys: DuckDB populates via Lower in places; we Lower explicitly)
	// Unknown options now throw (house style); previously were silently ignored.
	for (auto &option : input.info.options) {
		string loption = StringUtil::Lower(option.first.GetIdentifierName());
		auto &set = option.second;
		if (loption == "title") {
			result->write_opts.title = PdfGetStringOption(set, loption);
		} else if (loption == "author") {
			result->write_opts.author = PdfGetStringOption(set, loption);
		} else if (loption == "header") {
			result->write_opts.header = PdfGetStringOption(set, loption);
		} else if (loption == "footer") {
			result->write_opts.footer = PdfGetStringOption(set, loption);
		} else if (loption == "font_size") {
			double fs = PdfGetDoubleOption(set, loption);
			if (!std::isfinite(fs) || fs < 4.0 || fs > 72.0) {
				throw BinderException("font_size must be between 4 and 72");
			}
			result->write_opts.font_size = fs;
		} else if (loption == "page_size") {
			string ps = StringUtil::Lower(PdfGetStringOption(set, loption));
			if (ps != "letter" && ps != "a4" && ps != "legal") {
				throw BinderException("page_size must be one of letter, a4, legal");
			}
			result->write_opts.page_size = ps;
		} else if (loption == "margin") {
			double m = PdfGetDoubleOption(set, loption);
			if (!std::isfinite(m) || m < 0.0 || m > 216.0) {
				throw BinderException("margin must be between 0 and 216");
			}
			result->write_opts.margin = m;
		} else {
			throw BinderException("Unrecognized option \"%s\" for COPY ... (FORMAT pdf)", option.first.c_str());
		}
	}

	// After options: if header or footer present, margin must be large enough to fit inside band
	if ((!result->write_opts.header.empty() || !result->write_opts.footer.empty()) &&
	    result->write_opts.margin < 24.0) {
		throw BinderException("margin too small for header/footer");
	}

	return std::move(result);
}

static unique_ptr<GlobalFunctionData> PdfCopyInitializeGlobal(ClientContext &context, FunctionData &bind_data,
                                                              const string &file_path) {
	auto result = make_uniq<PdfCopyGlobalState>();
	return std::move(result);
}

static unique_ptr<LocalFunctionData> PdfCopyInitializeLocal(ExecutionContext &context, FunctionData &bind_data) {
	return make_uniq<PdfCopyLocalState>();
}

static void PdfCopySink(ExecutionContext &context, FunctionData &bind_data, GlobalFunctionData &gstate,
                        LocalFunctionData &lstate, DataChunk &input) {
	auto &global = gstate.Cast<PdfCopyGlobalState>();
	lock_guard<mutex> glock(global.lock);

	idx_t ncols = input.ColumnCount();
	for (idx_t r = 0; r < input.size(); r++) {
		string line;
		for (idx_t c = 0; c < ncols; c++) {
			if (c > 0) {
				line += " "; // columns space-separated (documented)
			}
			Value val = input.GetValue(c, r);
			if (val.IsNull()) {
				continue;
			}
			try {
				Value str_val = val.DefaultCastAs(LogicalType::VARCHAR);
				if (!str_val.IsNull()) {
					line += StringValue::Get(str_val);
				}
			} catch (...) {
				line += val.ToString();
			}
		}
		line += "\n";
		global.buffer += line;
	}
}

static void PdfCopyCombine(ExecutionContext &context, FunctionData &bind_data, GlobalFunctionData &gstate,
                           LocalFunctionData &lstate) {
	// No-op: we append directly under lock in sink for simplicity and order safety.
	// (Per-local buffering + concat would also work; direct-to-global + lock is robust here.)
}

static CopyFunctionExecutionMode PdfCopyExecutionMode(bool preserve_insertion_order, bool supports_batch_index) {
	// Force serial to guarantee row order in the emitted text lines.
	return CopyFunctionExecutionMode::REGULAR_COPY_TO_FILE;
}

static void PdfCopyFinalize(ClientContext &context, FunctionData &bind_data, GlobalFunctionData &gstate) {
	auto &global = gstate.Cast<PdfCopyGlobalState>();
	auto &bind = bind_data.Cast<PdfCopyBindData>();
	string path = bind.file_path;
	if (path.empty()) {
		throw IOException("COPY ... TO (FORMAT pdf): output file path is empty");
	}
	PdfCheckAccess(context, path);
	AtomicPdfOutput staged(path);
	RenderTextToPdf(global.buffer, staged.TempPath(), bind.write_opts);
	staged.Commit();
}

//===--------------------------------------------------------------------===//
// pdf_to_markdown(path) — layout-aware GitHub-flavoured Markdown using
// poppler's positioned word list + font info (no AI). Headings by relative
// size, tables via ReconstructPageGrid, bold via "Bold" in font, lists by
// prefix, paragraphs by vertical gap. Deterministic geometry only.
//===--------------------------------------------------------------------===//

struct MdWord {
	double xMin = 0.0;
	double yMin = 0.0;
	double xMax = 0.0;
	double yMax = 0.0;
	string text;
	string font_name;
	double font_size = 0.0;
	int rotation = 0;
};

static string DocToMarkdown(ClientContext &context, const string &path) {
	std::lock_guard<std::recursive_mutex> poppler_guard(PopplerMutex());
	auto handle = LoadRenderDoc("pdf_to_markdown", path, context);
	auto &doc = handle.doc;
	int n = doc->pages();

	std::vector<std::vector<MdWord>> pages_words(n);
	std::vector<double> page_widths(n, 0.0);
	std::vector<double> page_heights(n, 0.0);
	std::vector<double> all_font_sizes;
	for (int p = 0; p < n; p++) {
		unique_ptr<poppler::page> page(doc->create_page(p));
		if (!page) {
			continue;
		}
		page_widths[p] = page->page_rect().width();
		page_heights[p] = page->page_rect().height();
		std::vector<MdWord> page_words;
		for (auto &b : MergeSpacelessBoxes(page->text_list(poppler::page::text_list_include_font))) {
			MdWord w;
			w.xMin = b.x0;
			w.yMin = b.y0;
			w.xMax = b.x1;
			w.yMax = b.y1;
			w.text = b.text;
			w.rotation = b.rotation;
			if (b.has_font) {
				w.font_name = b.font_name;
				w.font_size = b.font_size;
			} else {
				w.font_size = (b.y1 - b.y0 > 0 ? b.y1 - b.y0 : 10.0);
			}
			if (w.font_size > 0) {
				all_font_sizes.push_back(w.font_size);
			}
			page_words.push_back(std::move(w));
		}
		pages_words[p] = std::move(page_words);
	}

	// Phase 2: body = mode of sizes rounded to nearest 0.5pt; smallest on tie
	double body_size = 10.0;
	if (!all_font_sizes.empty()) {
		std::vector<double> rounded;
		rounded.reserve(all_font_sizes.size());
		for (double fs : all_font_sizes) {
			rounded.push_back(std::round(fs * 2.0) / 2.0);
		}
		std::sort(rounded.begin(), rounded.end());
		double cur = rounded[0];
		int cnt = 1;
		int best_cnt = 1;
		double best = cur;
		for (size_t k = 1; k < rounded.size(); ++k) {
			if (std::fabs(rounded[k] - cur) < 0.001) {
				++cnt;
			} else {
				if (cnt > best_cnt || (cnt == best_cnt && cur < best)) {
					best_cnt = cnt;
					best = cur;
				}
				cur = rounded[k];
				cnt = 1;
			}
		}
		if (cnt > best_cnt || (cnt == best_cnt && cur < best)) {
			best = cur;
		}
		body_size = best;
	}

	// Phase 3: distinct heading sizes (>=1.15*body), sorted descending
	std::vector<double> heading_sizes;
	for (double fs : all_font_sizes) {
		double r = std::round(fs * 2.0) / 2.0;
		if (r >= 1.15 * body_size) {
			bool has = false;
			for (double v : heading_sizes) {
				if (std::fabs(v - r) < 0.01) {
					has = true;
					break;
				}
			}
			if (!has) {
				heading_sizes.push_back(r);
			}
		}
	}
	std::sort(heading_sizes.begin(), heading_sizes.end());
	std::reverse(heading_sizes.begin(), heading_sizes.end());

	auto get_heading_level = [&](double fs) -> int {
		double r = std::round(fs * 2.0) / 2.0;
		for (size_t i = 0; i < heading_sizes.size(); ++i) {
			if (std::fabs(r - heading_sizes[i]) < 0.01) {
				return (int)std::min<size_t>(i + 1, 4);
			}
		}
		return 0;
	};

	auto join_plain = [](const std::vector<MdWord> &row) -> string {
		string s;
		for (size_t i = 0; i < row.size(); ++i) {
			if (i > 0)
				s += " ";
			s += row[i].text;
		}
		return s;
	};

	auto format_row = [](const std::vector<MdWord> &row) -> string {
		string s;
		size_t i = 0;
		size_t m = row.size();
		while (i < m) {
			bool is_bold = row[i].font_name.find("Bold") != string::npos;
			if (is_bold) {
				string bspan;
				size_t j = i;
				while (j < m && row[j].font_name.find("Bold") != string::npos) {
					if (!bspan.empty())
						bspan += " ";
					bspan += row[j].text;
					++j;
				}
				if (!s.empty())
					s += " ";
				s += "**" + bspan + "**";
				i = j;
			} else {
				if (!s.empty())
					s += " ";
				s += row[i].text;
				++i;
			}
		}
		return s;
	};

	auto escape_pipe = [](const string &s) -> string {
		string o;
		o.reserve(s.size() + 4);
		for (char c : s) {
			if (c == '|')
				o += "\\|";
			else
				o += c;
		}
		return o;
	};

	auto emit_grid_table = [&](const std::vector<std::vector<string>> &grid, string &out_ref) {
		if (grid.empty())
			return;
		out_ref += "|";
		for (const auto &c : grid[0]) {
			out_ref += escape_pipe(c) + "|";
		}
		out_ref += "\n|";
		for (size_t c = 0; c < grid[0].size(); ++c) {
			out_ref += "---|";
		}
		out_ref += "\n";
		for (size_t ri = 1; ri < grid.size(); ++ri) {
			out_ref += "|";
			for (const auto &c : grid[ri]) {
				out_ref += escape_pipe(c) + "|";
			}
			out_ref += "\n";
		}
		out_ref += "\n";
	};

	string out;
	for (int p = 0; p < n; p++) {
		if (p > 0)
			out += "\n\n";
		auto page_words = std::move(pages_words[p]);
		if (page_words.empty())
			continue;

		// Rows come from the shared layout engine, so markdown sees the same
		// lines — and the same column order — as read_pdf and read_pdf_lines.
		std::vector<LayoutWord> geom;
		geom.reserve(page_words.size());
		for (const auto &w : page_words) {
			LayoutWord g;
			g.x0 = w.xMin;
			g.y0 = w.yMin;
			g.x1 = w.xMax;
			g.y1 = w.yMax;
			g.font_size = w.font_size;
			g.rotation = w.rotation;
			g.text = w.text;
			geom.push_back(std::move(g));
		}
		std::vector<std::pair<double, double>> md_gutters;
		auto md_bands = LayoutColumnBands(geom, page_widths[p], page_heights[p], &md_gutters);
		auto md_lines = LayoutLineIds(geom, md_bands, md_gutters);
		int32_t md_line_count = 0;
		for (int32_t l : md_lines) {
			md_line_count = MaxValue<int32_t>(md_line_count, l);
		}
		std::vector<std::vector<MdWord>> rows(static_cast<size_t>(md_line_count));
		for (size_t i = 0; i < page_words.size(); i++) {
			if (md_lines[i] > 0) {
				rows[static_cast<size_t>(md_lines[i] - 1)].push_back(page_words[i]);
			}
		}
		double med_h = 0.0;
		{
			std::vector<double> heights;
			for (const auto &w : page_words) {
				if (w.yMax - w.yMin > 0) {
					heights.push_back(w.yMax - w.yMin);
				}
			}
			med_h = Median(std::move(heights));
			if (med_h <= 0) {
				med_h = 10.0;
			}
		}
		for (auto &r : rows) {
			std::sort(r.begin(), r.end(), [](const MdWord &a, const MdWord &b) {
				return LayoutReadingKey(a.rotation, a.xMin, a.yMin, a.xMax, a.yMax) <
				       LayoutReadingKey(b.rotation, b.xMin, b.yMin, b.xMax, b.yMax);
			});
		}

		// table detection + y-suppression zone(s)
		// Collect words only from blocks of *consecutive* rows that have large
		// internal x-gaps (column-like spacing >100pt). This lets ReconstructPageGrid
		// see a clean >=3-row multi-col block even on mixed pages (prose sentences
		// and title have gaps too but isolated or <3 rows after y cluster -> gate fails).
		struct MarkdownTableBlock {
			std::vector<PdfWord> words;
			std::vector<std::vector<string>> grid;
			bool emitted = false;
		};
		std::vector<MarkdownTableBlock> table_blocks;
		std::vector<MdWord> cur_b;
		double previous_bottom = 0.0;
		auto finish_block = [&]() {
			if (cur_b.empty())
				return;
			std::vector<PdfWord> test_pw;
			for (const auto &m : cur_b) {
				PdfWord pw;
				pw.xMin = m.xMin;
				pw.yMin = m.yMin;
				pw.xMax = m.xMax;
				pw.yMax = m.yMax;
				pw.text = m.text;
				test_pw.push_back(std::move(pw));
			}
			auto test_g = ReconstructPageGrid(test_pw);
			if (test_g.size() >= 3) {
				MarkdownTableBlock block;
				block.words = std::move(test_pw);
				block.grid = std::move(test_g);
				table_blocks.push_back(std::move(block));
			}
			cur_b.clear();
		};
		auto detect_tables = [&](const std::vector<std::vector<MdWord>> &candidate_rows) {
			for (const auto &r : candidate_rows) {
				bool is_cand = false;
				if (r.size() >= 2) {
					std::vector<double> xs;
					for (const auto &w : r)
						xs.push_back(w.xMin);
					std::sort(xs.begin(), xs.end());
					double mg = 0;
					for (size_t j = 1; j < xs.size(); ++j)
						mg = std::max(mg, xs[j] - xs[j - 1]);
					is_cand = mg > 100.0;
				}
				if (!is_cand) {
					finish_block();
					continue;
				}
				double row_top = r.front().yMin, row_bottom = r.front().yMax;
				for (const auto &w : r) {
					row_top = std::min(row_top, w.yMin);
					row_bottom = std::max(row_bottom, w.yMax);
				}
				if (!cur_b.empty() && (row_top - previous_bottom > 3.0 * med_h || row_top < previous_bottom - med_h))
					finish_block();
				cur_b.insert(cur_b.end(), r.begin(), r.end());
				previous_bottom = row_bottom;
			}
			finish_block();
		};
		detect_tables(rows);
		if (table_blocks.empty()) {
			// A page made entirely of tables can be mistaken for separate
			// newspaper columns. Retry with physical y-aligned rows.
			auto physical = page_words;
			std::sort(physical.begin(), physical.end(), [](const MdWord &a, const MdWord &b) {
				return a.yMin == b.yMin ? a.xMin < b.xMin : a.yMin < b.yMin;
			});
			std::vector<std::vector<MdWord>> physical_rows;
			double anchor = 0;
			for (const auto &word : physical) {
				if (physical_rows.empty() || std::fabs(word.yMin - anchor) > med_h * 0.5) {
					physical_rows.emplace_back();
					anchor = word.yMin;
				}
				physical_rows.back().push_back(word);
			}
			detect_tables(physical_rows);
		}

		// Suppress only words actually consumed by the detected table. A
		// y-only band would discard unrelated prose in a neighboring column.
		string para_buf;
		double prev_ymax = -1e9;
		for (const auto &original_row : rows) {
			std::vector<MdWord> row;
			for (const auto &word : original_row) {
				bool in_table = false;
				for (auto &block : table_blocks) {
					for (const auto &table_word : block.words) {
						if (word.xMin == table_word.xMin && word.yMin == table_word.yMin &&
						    word.xMax == table_word.xMax && word.yMax == table_word.yMax &&
						    word.text == table_word.text) {
							in_table = true;
							if (!block.emitted) {
								if (!para_buf.empty()) {
									out += para_buf + "\n\n";
									para_buf.clear();
								}
								emit_grid_table(block.grid, out);
								block.emitted = true;
								prev_ymax = -1e9;
							}
							break;
						}
					}
					if (in_table)
						break;
				}
				if (!in_table)
					row.push_back(word);
			}
			if (row.empty())
				continue;
			double rymin = 1e9, rymax = -1e9;
			for (const auto &w : row) {
				rymin = std::min(rymin, w.yMin);
				rymax = std::max(rymax, w.yMax);
			}

			std::vector<double> fsr;
			for (const auto &w : row) {
				if (w.font_size > 0)
					fsr.push_back(w.font_size);
			}
			double mfs = Median(fsr);
			if (mfs <= 0)
				mfs = 10.0;

			string formatted = format_row(row);
			string plain = join_plain(row);

			int hl = 0;
			if (mfs >= 1.15 * body_size) {
				hl = get_heading_level(mfs);
			}
			bool is_h = hl > 0;

			bool is_l = ElemIsListMarkerLine(plain);
			if (is_l) {
				formatted = ElemMarkdownListLine(plain);
			}

			if (is_h) {
				if (!para_buf.empty()) {
					out += para_buf + "\n\n";
					para_buf.clear();
				}
				string htext = join_plain(row);
				out += string(hl, '#') + " " + htext + "\n\n";
				prev_ymax = -1e9;
				continue;
			}
			if (is_l) {
				if (!para_buf.empty()) {
					out += para_buf + "\n\n";
					para_buf.clear();
				}
				out += formatted + "\n";
				prev_ymax = -1e9;
				continue;
			}

			// body paragraph accumulation
			double gap = (prev_ymax > -1e8) ? (rymin - prev_ymax) : 99999.0;
			bool same_p = !para_buf.empty() && (gap < 1.5 * med_h);
			if (!same_p && !para_buf.empty()) {
				out += para_buf + "\n\n";
				para_buf.clear();
			}
			if (!para_buf.empty())
				para_buf += " ";
			para_buf += formatted;
			prev_ymax = rymax;
		}
		if (!para_buf.empty()) {
			out += para_buf + "\n";
		}
	}
	return out;
}

//===--------------------------------------------------------------------===//
// Document-level operations via qpdf: pdf_merge / pdf_split / pdf_rotate
//
// These are FILE-level structural transforms (like the write path): inputs
// and outputs are local filesystem paths, kept exactly as given — no
// normalization, no VFS. Overwrite semantics match COPY TO (existing output
// is replaced); a missing output DIRECTORY is an error, never created.
//
// Locking: every whole qpdf operation runs under one dedicated global lock
// (QpdfMutex, inside qpdf_ops.cpp). This is deliberately NOT PopplerMutex:
// qpdf and poppler share no state, so the two libraries may run concurrently
// with each other, just not with themselves.
//===--------------------------------------------------------------------===//

// Parent directory of a path, honoring both separators; empty string means
// "bare filename in the current directory" (nothing to validate).
static string PdfOpsParentDir(const string &path) {
	auto pos = path.find_last_of("/\\");
	if (pos == string::npos) {
		return string();
	}
	return path.substr(0, pos);
}

// Filename without directory and without the last extension: '/a/b/x.pdf' -> 'x'.
static string PdfOpsStem(const string &path) {
	auto slash = path.find_last_of("/\\");
	string base = (slash == string::npos) ? path : path.substr(slash + 1);
	auto dot = base.find_last_of('.');
	if (dot != string::npos && dot > 0) {
		base = base.substr(0, dot);
	}
	return base;
}

// pdf_write_page_images writes out_dir/<stem>/pN.png. A stem of '.' or '..'
// (from filenames like '..pdf' / '...pdf') resolves to out_dir itself or its
// parent, so preview files would land outside the caller-supplied directory.
static void PdfOpsCheckOutputStem(const char *fn, const string &stem, const string &path) {
	if (stem.empty()) {
		throw InvalidInputException("%s: could not derive a stem from '%s'", fn, path);
	}
	if (stem == "." || stem == "..") {
		throw InvalidInputException("%s: refusing output stem '%s' from '%s' (would write outside out_dir/<stem>/)", fn,
		                            stem, path);
	}
}

static void PdfOpsCheckInputExists(const char *fn, const string &path) {
	auto fs = FileSystem::CreateLocal();
	if (!fs->FileExists(path)) {
		throw InvalidInputException("%s: input file '%s' does not exist", fn, path);
	}
}

static void PdfOpsCheckOutputDir(const char *fn, const string &dir) {
	if (dir.empty()) {
		return; // bare filename resolves to the process working directory
	}
	auto fs = FileSystem::CreateLocal();
	if (!fs->DirectoryExists(dir)) {
		throw InvalidInputException("%s: output directory '%s' does not exist", fn, dir);
	}
}

// pdf_merge(inputs LIST(VARCHAR), output VARCHAR) -> VARCHAR (the output path).
// Concatenates the inputs' pages in list order. Build the list in SQL — the
// glob recipe is: SELECT list(DISTINCT filename ORDER BY filename) FROM
// pdf_info('dir/*.pdf').
// Compare file identity, not just spelling: qpdf reads input lazily.
static bool PdfSameFile(const string &a, const string &b) {
	if (a == b)
		return true;
#ifdef _WIN32
	auto open_identity = [](const string &path) {
		return CreateFileA(path.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
		                   nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
	};
	HANDLE ah = open_identity(a), bh = open_identity(b);
	BY_HANDLE_FILE_INFORMATION ai, bi;
	bool same = ah != INVALID_HANDLE_VALUE && bh != INVALID_HANDLE_VALUE && GetFileInformationByHandle(ah, &ai) &&
	            GetFileInformationByHandle(bh, &bi) && ai.dwVolumeSerialNumber == bi.dwVolumeSerialNumber &&
	            ai.nFileIndexHigh == bi.nFileIndexHigh && ai.nFileIndexLow == bi.nFileIndexLow;
	if (ah != INVALID_HANDLE_VALUE)
		CloseHandle(ah);
	if (bh != INVALID_HANDLE_VALUE)
		CloseHandle(bh);
	if (same)
		return true;
	char ap[_MAX_PATH], bp[_MAX_PATH];
	return _fullpath(ap, a.c_str(), _MAX_PATH) && _fullpath(bp, b.c_str(), _MAX_PATH) && _stricmp(ap, bp) == 0;
#else
	struct stat as, bs;
	return stat(a.c_str(), &as) == 0 && stat(b.c_str(), &bs) == 0 && as.st_dev == bs.st_dev && as.st_ino == bs.st_ino;
#endif
}

static string PdfMergeImpl(const vector<string> &inputs, const string &output) {
	if (inputs.empty()) {
		throw InvalidInputException("pdf_merge: input list is empty");
	}
	for (auto &in_path : inputs) {
		PdfOpsCheckInputExists("pdf_merge", in_path);
		// Same contract as pdf_rotate / PdfOpsCheckInOut: qpdf pulls source
		// objects lazily during write, and overwriting an input destroys it.
		if (PdfSameFile(in_path, output)) {
			throw InvalidInputException("pdf_merge: output path must differ from input path '%s'", output);
		}
	}
	PdfOpsCheckOutputDir("pdf_merge", PdfOpsParentDir(output));
	try {
		AtomicPdfOutput staged(output);
		pdf_qpdf::Merge(inputs, staged.TempPath());
		staged.Commit();
	} catch (const std::exception &e) {
		throw InvalidInputException("pdf_merge: %s", string(e.what()));
	}
	return output;
}

static void PdfMergeFun(DataChunk &args, ExpressionState &state, Vector &result) {
	for (idx_t row = 0; row < args.size(); ++row) {
		auto inputs = args.GetValue(0, row), output = args.GetValue(1, row);
		if (inputs.IsNull() || output.IsNull())
			continue;
		PdfCheckAccess(state.GetContext(), StringValue::Get(output));
		for (const auto &item : ListValue::GetChildren(inputs))
			if (!item.IsNull())
				PdfCheckAccess(state.GetContext(), StringValue::Get(item));
	}
	// Value-based row loop: this is a file operation executed a handful of
	// times per query, not a hot path — clarity over vectorized throughput.
	result.SetVectorType(VectorType::FLAT_VECTOR);
	for (idx_t row = 0; row < args.size(); row++) {
		Value list_val = args.GetValue(0, row);
		Value out_val = args.GetValue(1, row);
		if (list_val.IsNull() || out_val.IsNull()) {
			FlatVector::SetNull(result, row, true);
			continue;
		}
		vector<string> inputs;
		for (auto &child : ListValue::GetChildren(list_val)) {
			if (child.IsNull()) {
				throw InvalidInputException("pdf_merge: input list contains a NULL path");
			}
			inputs.push_back(StringValue::Get(child));
		}
		result.SetValue(row, Value(PdfMergeImpl(inputs, StringValue::Get(out_val))));
	}
}

// pdf_rotate(input, output, degrees[, pages]) -> VARCHAR (the output path).
// degrees must be a multiple of 90 (added to each page's existing rotation);
// pages is 'all' (default) or a qpdf-style numeric range like '1-3,7' /
// 'z' (last page) / 'r2' (second-to-last).
static string PdfRotateImpl(const string &input, const string &output, int32_t degrees, const string &pages_spec) {
	if (degrees % 90 != 0) {
		throw InvalidInputException("pdf_rotate: degrees must be a multiple of 90 (got %d)", degrees);
	}
	PdfOpsCheckInputExists("pdf_rotate", input);
	PdfOpsCheckOutputDir("pdf_rotate", PdfOpsParentDir(output));
	if (PdfSameFile(input, output)) {
		// qpdf reads the source lazily during write; writing over it would corrupt.
		throw InvalidInputException("pdf_rotate: output path must differ from input path '%s'", input);
	}
	try {
		// 'all' short-circuits here; anything else is qpdf's own CLI range
		// grammar, parsed inside pdf_qpdf::Rotate (throws with a descriptive
		// message on malformed / out-of-range specs).
		bool all_pages = StringUtil::Lower(pages_spec) == "all";
		AtomicPdfOutput staged(output);
		pdf_qpdf::Rotate(input, staged.TempPath(), degrees, all_pages, pages_spec);
		staged.Commit();
	} catch (const std::exception &e) {
		throw InvalidInputException("pdf_rotate: %s", string(e.what()));
	}
	return output;
}

// pdf_split(input, output_dir) -> TABLE(page INTEGER, file VARCHAR).
// Writes one single-page PDF per page as <output_dir>/<input_stem>_p<N>.pdf
// (N zero-padded to the page-count width); one row per emitted file.
struct PdfSplitBindData : public TableFunctionData {
	string input;
	string output_dir;
};

struct PdfSplitState : public GlobalTableFunctionState {
	bool executed = false;
	idx_t emit_idx = 0;
	std::vector<std::pair<int, string>> emitted; // (page, file)
	idx_t MaxThreads() const override {
		return 1;
	}
};

static unique_ptr<FunctionData> PdfSplitBind(ClientContext &context, TableFunctionBindInput &input,
                                             vector<LogicalType> &return_types, vector<Identifier> &names) {
	auto result = make_uniq<PdfSplitBindData>();
	result->input = StringValue::Get(input.inputs[0]);
	result->output_dir = StringValue::Get(input.inputs[1]);
	return_types = {LogicalType::INTEGER, LogicalType::VARCHAR};
	names = {"page", "file"};
	return std::move(result);
}

static unique_ptr<GlobalTableFunctionState> PdfSplitInit(ClientContext &, TableFunctionInitInput &) {
	return make_uniq<PdfSplitState>();
}

static void PdfSplitExecute(const string &input, const string &output_dir,
                            std::vector<std::pair<int, string>> &emitted) {
	PdfOpsCheckInputExists("pdf_split", input);
	{
		auto fs = FileSystem::CreateLocal();
		if (!fs->DirectoryExists(output_dir)) {
			throw InvalidInputException("pdf_split: output directory '%s' does not exist", output_dir);
		}
	}
	try {
		pdf_qpdf::Split(input, output_dir, PdfOpsStem(input), emitted);
	} catch (const std::exception &e) {
		throw InvalidInputException("pdf_split: %s", string(e.what()));
	}
}

static void PdfSplitScan(ClientContext &context, TableFunctionInput &data_p, DataChunk &output) {
	auto &bind = data_p.bind_data->Cast<PdfSplitBindData>();
	auto &st = data_p.global_state->Cast<PdfSplitState>();
	if (!st.executed) {
		// Side effects happen at scan time (not bind), so EXPLAIN writes nothing.
		PdfCheckAccess(context, bind.input);
		PdfCheckAccess(context, bind.output_dir, FileType::FILE_TYPE_DIR);
		PdfSplitExecute(bind.input, bind.output_dir, st.emitted);
		st.executed = true;
	}
	idx_t count = 0;
	while (count < STANDARD_VECTOR_SIZE && st.emit_idx < st.emitted.size()) {
		OutInt32(output.data[0], count, st.emitted[st.emit_idx].first);
		OutString(output.data[1], count, st.emitted[st.emit_idx].second);
		st.emit_idx++;
		count++;
	}
	output.SetChildCardinality(count);
}

//===--------------------------------------------------------------------===//
// pdf_split_blank(input, output_dir[, blank_threshold]) -> TABLE(document
// INTEGER, first_page INTEGER, last_page INTEGER, page_count INTEGER, file
// VARCHAR).
//
// Mailroom batch splitting: an office scanner produces ONE PDF that is really
// N documents separated by blank sheets. A page is a SEPARATOR when it has no
// extractable text AND its raster is (near-)white — text-empty alone would
// false-positive on a full-page-image scan (e.g. a scanned photo with no OCR
// layer). Detection runs here, on the poppler side; the qpdf side
// (pdf_qpdf::SplitRanges, qpdf_ops.cpp) only extracts the already-computed
// content-page ranges into separate files, exactly like pdf_split /
// pdf_qpdf::Split above but for multi-page ranges instead of one page each.
//===--------------------------------------------------------------------===//

// Renders the page at a low DPI (detection doesn't need print resolution) and
// reports whether the fraction of near-white pixels meets `threshold`. Shares
// the exact render hints as OcrPage / RenderPageToPngBytes; reads the raw
// argb32 buffer directly instead of round-tripping through PNG or tesseract.
static bool PageRendersNearWhite(poppler::page *page, double threshold) {
	PopplerDocGuard poppler_guard;
	PreparePopplerForRendering();
	poppler::page_renderer renderer;
	renderer.set_render_hint(poppler::page_renderer::antialiasing, true);
	renderer.set_render_hint(poppler::page_renderer::text_antialiasing, true);

	const int32_t kBlankCheckDpi = 72; // low-res is enough to tell blank from content
	poppler::image img = renderer.render_page(page, kBlankCheckDpi, kBlankCheckDpi);
	if (!img.is_valid() || img.width() <= 0 || img.height() <= 0) {
		// Can't render — never claim blank on a page we couldn't inspect.
		return false;
	}

	const int width = img.width();
	const int height = img.height();
	const int stride = img.bytes_per_row();
	const auto *data = reinterpret_cast<const unsigned char *>(img.const_data());
	const unsigned char kNearWhiteChannel = 250; // out of 255, per color channel
	int64_t white_pixels = 0;
	const int64_t total_pixels = static_cast<int64_t>(width) * static_cast<int64_t>(height);
	for (int y = 0; y < height; y++) {
		const unsigned char *row = data + static_cast<size_t>(y) * static_cast<size_t>(stride);
		for (int x = 0; x < width; x++) {
			// poppler renders argb32; alpha is always opaque for a page raster, so
			// checking the first 3 bytes (order-agnostic for a whiteness test —
			// white is 255 on every channel regardless of byte order) is enough.
			const unsigned char *px = row + static_cast<size_t>(x) * 4;
			if (px[0] >= kNearWhiteChannel && px[1] >= kNearWhiteChannel && px[2] >= kNearWhiteChannel) {
				white_pixels++;
			}
		}
	}
	return total_pixels > 0 && (static_cast<double>(white_pixels) / static_cast<double>(total_pixels)) >= threshold;
}

struct PdfSplitBlankBindData : public TableFunctionData {
	string input;
	string output_dir;
	double blank_threshold = 0.995;
};

struct PdfSplitBlankEmitted {
	int document = 0;
	int first_page = 0;
	int last_page = 0;
	int page_count = 0;
	string file;
};

struct PdfSplitBlankState : public GlobalTableFunctionState {
	bool executed = false;
	idx_t emit_idx = 0;
	std::vector<PdfSplitBlankEmitted> emitted;
	idx_t MaxThreads() const override {
		return 1;
	}
};

static unique_ptr<FunctionData> PdfSplitBlankBind(ClientContext &context, TableFunctionBindInput &input,
                                                  vector<LogicalType> &return_types, vector<Identifier> &names) {
	auto result = make_uniq<PdfSplitBlankBindData>();
	result->input = StringValue::Get(input.inputs[0]);
	result->output_dir = StringValue::Get(input.inputs[1]);
	for (auto &kv : input.named_parameters) {
		auto key = StringUtil::Lower(kv.first.GetIdentifierName());
		if (key == "blank_threshold") {
			result->blank_threshold = DoubleValue::Get(kv.second);
		}
	}
	if (!(result->blank_threshold > 0.0) || result->blank_threshold > 1.0) {
		throw InvalidInputException("pdf_split_blank: blank_threshold must be in (0, 1] (got %f)",
		                            result->blank_threshold);
	}
	return_types = {LogicalType::INTEGER, LogicalType::INTEGER, LogicalType::INTEGER, LogicalType::INTEGER,
	                LogicalType::VARCHAR};
	names = {"document", "first_page", "last_page", "page_count", "file"};
	return std::move(result);
}

static unique_ptr<GlobalTableFunctionState> PdfSplitBlankInit(ClientContext &, TableFunctionInitInput &) {
	return make_uniq<PdfSplitBlankState>();
}

// Detects separator pages, then delegates the actual file writing to qpdf.
static void PdfSplitBlankExecute(ClientContext &context, const string &input, const string &output_dir,
                                 double blank_threshold, std::vector<PdfSplitBlankEmitted> &emitted) {
	PdfCheckAccess(context, input);
	PdfCheckAccess(context, output_dir, FileType::FILE_TYPE_DIR);
	PdfOpsCheckInputExists("pdf_split_blank", input);
	{
		auto fs = FileSystem::CreateLocal();
		if (!fs->DirectoryExists(output_dir)) {
			throw InvalidInputException("pdf_split_blank: output directory '%s' does not exist", output_dir);
		}
	}

	string bytes;
	ReadAllBytes(context, input, bytes);
	auto doc = LoadDoc(bytes, "", input);
	const int page_count = doc->pages();

	std::vector<bool> is_separator(page_count, false);
	{
		PopplerDocGuard poppler_guard;
		for (int i = 0; i < page_count; i++) {
			unique_ptr<poppler::page> page(doc->create_page(i));
			if (!page) {
				continue; // unreadable page: never treat as a separator
			}
			string text = PopplerPageText(*page, poppler::page::physical_layout);
			bool text_blank = !pdf_ocr::HasGlyphs(text);
			is_separator[i] = text_blank && PageRendersNearWhite(page.get(), blank_threshold);
		}
	}

	// Contiguous runs of non-separator pages, 1-based inclusive. Leading /
	// trailing / consecutive separator pages simply never open (or immediately
	// close without opening) a run, so no empty document is ever emitted; an
	// all-blank file leaves `ranges` empty, so zero rows are emitted.
	std::vector<std::pair<int, int>> ranges;
	int range_start = -1;
	for (int i = 0; i < page_count; i++) {
		if (!is_separator[i]) {
			if (range_start == -1) {
				range_start = i;
			}
		} else if (range_start != -1) {
			ranges.emplace_back(range_start + 1, i);
			range_start = -1;
		}
	}
	if (range_start != -1) {
		ranges.emplace_back(range_start + 1, page_count);
	}

	std::vector<string> files;
	try {
		pdf_qpdf::SplitRanges(input, output_dir, PdfOpsStem(input), ranges, files);
	} catch (const std::exception &e) {
		throw InvalidInputException("pdf_split_blank: %s", string(e.what()));
	}

	for (size_t k = 0; k < ranges.size(); k++) {
		PdfSplitBlankEmitted row;
		row.document = static_cast<int>(k) + 1;
		row.first_page = ranges[k].first;
		row.last_page = ranges[k].second;
		row.page_count = ranges[k].second - ranges[k].first + 1;
		row.file = files[k];
		emitted.push_back(std::move(row));
	}
}

static void PdfSplitBlankScan(ClientContext &context, TableFunctionInput &data_p, DataChunk &output) {
	auto &bind = data_p.bind_data->Cast<PdfSplitBlankBindData>();
	auto &st = data_p.global_state->Cast<PdfSplitBlankState>();
	if (!st.executed) {
		// Side effects happen at scan time (not bind), so EXPLAIN writes nothing.
		PdfSplitBlankExecute(context, bind.input, bind.output_dir, bind.blank_threshold, st.emitted);
		st.executed = true;
	}
	idx_t count = 0;
	while (count < STANDARD_VECTOR_SIZE && st.emit_idx < st.emitted.size()) {
		auto &row = st.emitted[st.emit_idx];
		OutInt32(output.data[0], count, row.document);
		OutInt32(output.data[1], count, row.first_page);
		OutInt32(output.data[2], count, row.last_page);
		OutInt32(output.data[3], count, row.page_count);
		OutString(output.data[4], count, row.file);
		st.emit_idx++;
		count++;
	}
	output.SetChildCardinality(count);
}

//===--------------------------------------------------------------------===//
// qpdf suite: pdf_compress / pdf_encrypt / pdf_decrypt / pdf_pages
//
// Same conventions as pdf_merge/pdf_rotate: local filesystem paths exactly as
// given, existing output overwritten, missing output directory is an error,
// in-place (input == output) refused because qpdf reads the source lazily
// during write, and the whole operation runs under QpdfMutex (in qpdf_ops.cpp).
//===--------------------------------------------------------------------===//

static void PdfOpsCheckInOut(const char *fn, const string &input, const string &output);

struct PdfOcrRow {
	int page = 0;
	bool had_text_layer = false;
	bool ocr_applied = false;
	int words = 0;
	bool has_confidence = false;
	double mean_confidence = 0;
	double seconds = 0;
};

struct PdfOcrBindData : public TableFunctionData {
	string input;
	string output;
	PdfOptions opt;
	bool force = false;
};

struct PdfOcrState : public GlobalTableFunctionState {
	bool executed = false;
	idx_t emit_idx = 0;
	std::vector<PdfOcrRow> rows;
	idx_t MaxThreads() const override {
		return 1;
	}
};

static string PdfOcrTempBase(int page, int pass) {
#ifdef _WIN32
	const char sep = '\\';
#else
	const char sep = '/';
#endif
	return TempDir() + sep + "pdf_ocr_" + BaseUUID::ToString(UUID::GenerateRandomUUID()) + "_p" + std::to_string(page) +
	       "_pass" + std::to_string(pass);
}

static pdf_ocr::PdfResult RenderOcrLayer(poppler::page *page, const PdfOptions &po, int dpi, const string &base) {
	auto opt = MakeOcrOptions(po, false);
	opt.dpi = dpi;
	poppler::image image = RenderPageForOcr(page, dpi);
	if (!image.is_valid()) {
		throw IOException("pdf_ocr: failed to render page");
	}
	try {
		return pdf_ocr::RenderSearchablePdf(reinterpret_cast<const unsigned char *>(image.const_data()), image.width(),
		                                    image.height(), image.bytes_per_row(), PopplerFormatToOcr(image.format()),
		                                    base, opt);
	} catch (const std::exception &e) {
		throw IOException("pdf_ocr: %s", string(e.what()));
	}
}

static void PdfOcrExecute(ClientContext &context, const string &input, const string &output, const PdfOptions &po,
                          bool force, std::vector<PdfOcrRow> &rows) {
	PdfCheckAccess(context, input);
	PdfCheckAccess(context, output);
	PdfOpsCheckInOut("pdf_ocr", input, output);
	string bytes;
	ReadPdfInput(context, "pdf_ocr", input, bytes);
	auto doc = LoadDoc(bytes, po.password, input);
	if (StringUtil::Lower(po.ocr_backend) != "tesseract") {
		throw InvalidInputException("pdf_ocr: the searchable-PDF renderer requires ocr_backend := 'tesseract'");
	}

	std::vector<string> layers(static_cast<size_t>(doc->pages()));
	std::vector<TempFileGuard> temp_files;
	rows.reserve(static_cast<size_t>(doc->pages()));
	for (int page_idx = 0; page_idx < doc->pages(); page_idx++) {
		context.BlockingInterruptCheck();
		unique_ptr<poppler::page> page;
		double width = 0;
		bool had_text_layer = false;
		bool native_not_usable = false;
		int native_words = 0;
		size_t readable_native_words = 0;
		{
			PopplerDocGuard poppler_guard;
			page.reset(doc->create_page(page_idx));
			if (!page) {
				throw IOException("pdf_ocr: could not read page %d", page_idx + 1);
			}
			width = page->page_rect().width();
			double height = page->page_rect().height();
			auto native_boxes = MergeSpacelessBoxes(page->text_list(poppler::page::text_list_include_font));
			auto layout_words = LayoutWordsFromBoxes(native_boxes);
			for (const auto &word : layout_words) {
				if (pdf_ocr::HasGlyphs(word.text)) {
					native_words++;
				}
			}
			had_text_layer = pdf_ocr::HasGlyphs(LayoutPageText(layout_words, width, height));
			// A page stamped with a page number or Bates label over a scan, or
			// one whose text layer is unreadable, reads as text, so the skip
			// below would leave the page un-OCR'd. The read_pdf grains already
			// see through both.
			native_not_usable = had_text_layer && (TextLayerIsUnreadable(TallyBoxes(native_boxes)) ||
			                                       NativeLayerIsAStampOverAScan(page.get(), native_boxes));
			readable_native_words = ReadableWordCount(native_boxes);
		}

		PdfOcrRow row;
		row.page = page_idx + 1;
		row.had_text_layer = had_text_layer;
		row.words = native_words;
		const bool selected = row.page >= po.first_page && (po.last_page < 0 || row.page <= po.last_page);
		if (!selected || (had_text_layer && !force && !native_not_usable)) {
			rows.push_back(row);
			continue;
		}

		const auto started = std::chrono::steady_clock::now();
		int attempt = 0;
		std::vector<std::pair<int32_t, string>> attempt_paths;
		auto [first, first_dpi] = OcrAtCandidateDpis<pdf_ocr::PdfResult>(po, [&](int32_t candidate_dpi) {
			const string base = PdfOcrTempBase(row.page, ++attempt);
			const string path = base + ".pdf";
			temp_files.emplace_back(path);
			attempt_paths.emplace_back(candidate_dpi, path);
			auto result = RenderOcrLayer(page.get(), po, candidate_dpi, base);
			return result;
		});
		string chosen_path;
		for (const auto &candidate : attempt_paths) {
			if (candidate.first == first_dpi) {
				chosen_path = candidate.second;
				break;
			}
		}
		pdf_ocr::PdfResult chosen = first;
		if (!po.ocr_dpi_was_list && po.ocr_retry && first.confidence < 55 && po.ocr_dpi < 400) {
			const string second_base = PdfOcrTempBase(row.page, 2);
			const string second_path = second_base + ".pdf";
			temp_files.emplace_back(second_path);
			auto second = RenderOcrLayer(page.get(), po, po.ocr_dpi * 2, second_base);
			if (second.confidence > chosen.confidence) {
				chosen_path = second_path;
				chosen = second;
			}
		}
		// OCR wins only when it read more than the native layer's readable
		// words, mirroring the read_pdf grains — otherwise the added layer is
		// OCR noise next to a stamp. force_ocr keeps its unconditional behaviour.
		if (!force && native_not_usable && static_cast<size_t>(chosen.words) <= readable_native_words) {
			rows.push_back(row);
			continue;
		}
		row.ocr_applied = true;
		row.words = chosen.words;
		row.mean_confidence = chosen.confidence;
		row.has_confidence = true;
		row.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
		layers[static_cast<size_t>(page_idx)] = chosen_path;
		rows.push_back(row);
	}

	try {
		AtomicPdfOutput staged(output);
		pdf_qpdf::AddTextLayers(input, staged.TempPath(), layers, po.password);
		staged.Commit();
	} catch (const std::exception &e) {
		throw InvalidInputException("pdf_ocr: %s", string(e.what()));
	}
}

static unique_ptr<FunctionData> PdfOcrBind(ClientContext &context, TableFunctionBindInput &input,
                                           vector<LogicalType> &return_types, vector<Identifier> &names) {
	auto result = make_uniq<PdfOcrBindData>();
	result->input = StringValue::Get(input.inputs[0]);
	result->output = StringValue::Get(input.inputs[1]);
	ParseNamed(input.named_parameters, result->opt);
	PdfCheckOcrPaths(context, result->opt);
	for (auto &kv : input.named_parameters) {
		if (StringUtil::Lower(kv.first.GetIdentifierName()) == "force") {
			result->force = BooleanValue::Get(kv.second);
		}
	}
	return_types = {LogicalType::INTEGER, LogicalType::BOOLEAN, LogicalType::BOOLEAN, LogicalType::INTEGER,
	                LogicalType::DOUBLE,  LogicalType::DOUBLE,  LogicalType::VARCHAR};
	names = {"page", "had_text_layer", "ocr_applied", "words", "mean_confidence", "seconds", "out_path"};
	return std::move(result);
}

static unique_ptr<GlobalTableFunctionState> PdfOcrInit(ClientContext &, TableFunctionInitInput &) {
	return make_uniq<PdfOcrState>();
}

static void PdfOcrScan(ClientContext &context, TableFunctionInput &data_p, DataChunk &output) {
	auto &bind = data_p.bind_data->Cast<PdfOcrBindData>();
	auto &state = data_p.global_state->Cast<PdfOcrState>();
	if (!state.executed) {
		PdfOcrExecute(context, bind.input, bind.output, bind.opt, bind.force, state.rows);
		state.executed = true;
	}
	idx_t count = 0;
	while (count < STANDARD_VECTOR_SIZE && state.emit_idx < state.rows.size()) {
		auto &row = state.rows[state.emit_idx++];
		OutInt32(output.data[0], count, row.page);
		OutBool(output.data[1], count, row.had_text_layer);
		OutBool(output.data[2], count, row.ocr_applied);
		OutInt32(output.data[3], count, row.words);
		if (row.has_confidence) {
			OutDouble(output.data[4], count, row.mean_confidence);
		} else {
			OutDoubleNull(output.data[4], count);
		}
		OutDouble(output.data[5], count, row.seconds);
		OutString(output.data[6], count, bind.output);
		count++;
	}
	output.SetChildCardinality(count);
}

// Shared preamble for the single-input scalar ops.
static void PdfOpsCheckInOut(const char *fn, const string &input, const string &output) {
	PdfOpsCheckInputExists(fn, input);
	PdfOpsCheckOutputDir(fn, PdfOpsParentDir(output));
	if (PdfSameFile(input, output)) {
		// qpdf reads the source lazily during write; writing over it would corrupt.
		throw InvalidInputException("%s: output path must differ from input path '%s'", fn, input);
	}
}

// pdf_compress(input, output) -> VARCHAR (the output path).
// Structural optimization only: object streams, stream recompression, and
// linearization ("fast web view"). Image data is carried over as-is — this
// does NOT downsample or re-encode images.
template <class WRITE>
static string PdfStagedOperation(const char *name, const string &input, const string &output, WRITE write) {
	PdfOpsCheckInOut(name, input, output);
	try {
		AtomicPdfOutput staged(output);
		write(staged.TempPath());
		staged.Commit();
	} catch (const std::exception &e) {
		throw InvalidInputException("%s: %s", name, string(e.what()));
	}
	return output;
}

static string PdfCompressImpl(const string &input, const string &output) {
	return PdfStagedOperation("pdf_compress", input, output,
	                          [&](const string &path) { pdf_qpdf::Compress(input, path); });
}

// pdf_encrypt(input, output, user_password[, owner_password]) -> VARCHAR.
// AES-256 (R6) — the only password scheme the PDF 2.0 spec still endorses;
// qpdf's built-in native crypto provider implements it, so no external
// crypto library is needed. All permissions are allowed; an empty owner
// password falls back to the user password.
static string PdfEncryptImpl(const string &input, const string &output, const string &user_password,
                             const string &owner_password) {
	const string &owner = owner_password.empty() ? user_password : owner_password;
	return PdfStagedOperation("pdf_encrypt", input, output,
	                          [&](const string &path) { pdf_qpdf::Encrypt(input, path, user_password, owner); });
}

// pdf_decrypt(input, output, password) -> VARCHAR. Opens with the password
// (user or owner) and writes an unencrypted copy. A wrong password surfaces
// qpdf's "invalid password" as an InvalidInput error.
static string PdfDecryptImpl(const string &input, const string &output, const string &password) {
	return PdfStagedOperation("pdf_decrypt", input, output,
	                          [&](const string &path) { pdf_qpdf::Decrypt(input, path, password); });
}

// pdf_pages(input, output, ranges) -> VARCHAR. Extracts the page subset
// selected by a qpdf-style numeric range ('1-3,7' / 'z' = last / 'r2' =
// second-to-last) into a new document, in range order (repeats allowed).
static string PdfPagesImpl(const string &input, const string &output, const string &ranges) {
	return PdfStagedOperation("pdf_pages", input, output,
	                          [&](const string &path) { pdf_qpdf::Pages(input, path, ranges); });
}

// pdf_watermark(input, output, text[, opacity]) -> VARCHAR (the output path).
// Stamps `text` as a large diagonal gray watermark, on top of every page's
// content, as real (selectable) Helvetica text. `opacity` is the fill alpha,
// default 0.30, and must be in (0, 1].
static string PdfWatermarkImpl(const string &input, const string &output, const string &text, double opacity) {
	PdfOpsCheckInOut("pdf_watermark", input, output);
	if (!(opacity > 0.0 && opacity <= 1.0)) {
		throw InvalidInputException("pdf_watermark: opacity must be in (0, 1] (got %f)", opacity);
	}
	try {
		AtomicPdfOutput staged(output);
		pdf_qpdf::Watermark(input, staged.TempPath(), text, opacity);
		staged.Commit();
	} catch (const std::exception &e) {
		throw InvalidInputException("pdf_watermark: %s", string(e.what()));
	}
	return output;
}

// pdf_bates(input, output, prefix, start_number) -> VARCHAR (the output path).
// Bates numbering: stamps prefix + a zero-padded (min 6 digits) sequential
// number at the bottom-right of each page as real Helvetica text.
static string PdfBatesImpl(const string &input, const string &output, const string &prefix, int64_t start_number) {
	return PdfStagedOperation("pdf_bates", input, output, [&](const string &path) {
		pdf_qpdf::Bates(input, path, prefix, static_cast<long long>(start_number), nullptr);
	});
}

//===--------------------------------------------------------------------===//
// qpdf suite: pdf_form_fields / pdf_annotations (table functions)
//
// One VARCHAR path/glob argument resolved through the same ResolveFiles used
// by read_pdf. Rows are materialized on the first scan call (side effects and
// file reads at scan time, not bind — EXPLAIN touches nothing), serially,
// under QpdfMutex (in qpdf_ops.cpp).
//===--------------------------------------------------------------------===//

// Strip the leading '/' from a PDF name ('/Link' -> 'Link'); empty stays empty.
static string PdfNameToText(const string &name) {
	if (!name.empty() && name[0] == '/') {
		return name.substr(1);
	}
	return name;
}

struct PdfQpdfRowsBindData : public TableFunctionData {
	vector<string> files;
};

struct PdfQpdfRowsState : public GlobalTableFunctionState {
	bool executed = false;
	idx_t emit_idx = 0;
	std::vector<std::vector<Value>> rows;
	idx_t MaxThreads() const override {
		return 1;
	}
};

static unique_ptr<GlobalTableFunctionState> PdfQpdfRowsInit(ClientContext &, TableFunctionInitInput &) {
	return make_uniq<PdfQpdfRowsState>();
}

static void PdfQpdfRowsEmit(PdfQpdfRowsState &st, DataChunk &output) {
	idx_t count = 0;
	while (count < STANDARD_VECTOR_SIZE && st.emit_idx < st.rows.size()) {
		auto &row = st.rows[st.emit_idx];
		for (idx_t col = 0; col < row.size(); col++) {
			output.SetValue(col, count, row[col]);
		}
		st.emit_idx++;
		count++;
	}
	output.SetChildCardinality(count);
}

// pdf_form_fields(files) -> one row per AcroForm field. page is NULL when the
// field has no widget annotation on any page; value is NULL when /V is unset.
static unique_ptr<FunctionData> PdfFormFieldsBind(ClientContext &context, TableFunctionBindInput &input,
                                                  vector<LogicalType> &return_types, vector<Identifier> &names) {
	auto result = make_uniq<PdfQpdfRowsBindData>();
	result->files = ResolveFiles(context, StringValue::Get(input.inputs[0]));
	return_types = {LogicalType::VARCHAR, LogicalType::INTEGER, LogicalType::VARCHAR,
	                LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::BOOLEAN};
	names = {"file", "page", "field_name", "field_type", "value", "is_required"};
	return std::move(result);
}

static string PdfFormFieldTypeText(const string &raw_type) {
	if (raw_type == "/Tx") {
		return "text";
	}
	if (raw_type == "/Btn") {
		return "button";
	}
	if (raw_type == "/Ch") {
		return "choice";
	}
	if (raw_type == "/Sig") {
		return "signature";
	}
	return raw_type; // unknown: pass qpdf's raw name through untouched
}

static void PdfFormFieldsExecute(ClientContext &context, const string &path, std::vector<std::vector<Value>> &rows) {
	string bytes;
	ReadPdfInput(context, "pdf_form_fields", path, bytes);
	std::vector<pdf_qpdf::FormField> fields;
	try {
		fields = pdf_qpdf::ReadFormFields(bytes);
	} catch (const std::exception &e) {
		throw InvalidInputException("pdf_form_fields: %s", string(e.what()));
	}
	for (auto &field : fields) {
		// A field with no widget annotation on any page keeps page NULL.
		Value page_val = field.has_page ? Value::INTEGER(field.page) : Value(LogicalType::INTEGER);
		Value value_val = field.has_value ? Value(field.value) : Value(LogicalType::VARCHAR);
		rows.push_back({Value(path), page_val, Value(field.name), Value(PdfFormFieldTypeText(field.type)), value_val,
		                Value::BOOLEAN(field.is_required)});
	}
}

static void PdfFormFieldsScan(ClientContext &context, TableFunctionInput &data_p, DataChunk &output) {
	auto &bind = data_p.bind_data->Cast<PdfQpdfRowsBindData>();
	auto &st = data_p.global_state->Cast<PdfQpdfRowsState>();
	if (!st.executed) {
		for (auto &path : bind.files) {
			PdfFormFieldsExecute(context, path, st.rows);
		}
		st.executed = true;
	}
	PdfQpdfRowsEmit(st, output);
}

// pdf_annotations(files) -> one row per page annotation. uri is populated for
// Link annotations with an /A /URI action; contents is NULL when absent. This
// one function covers both "extract comments/highlights" and "extract
// hyperlinks" (WHERE subtype = 'Link').
static unique_ptr<FunctionData> PdfAnnotationsBind(ClientContext &context, TableFunctionBindInput &input,
                                                   vector<LogicalType> &return_types, vector<Identifier> &names) {
	auto result = make_uniq<PdfQpdfRowsBindData>();
	result->files = ResolveFiles(context, StringValue::Get(input.inputs[0]));
	return_types = {LogicalType::VARCHAR, LogicalType::INTEGER, LogicalType::VARCHAR,
	                LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::DOUBLE,
	                LogicalType::DOUBLE,  LogicalType::DOUBLE,  LogicalType::DOUBLE};
	names = {"file", "page", "subtype", "contents", "uri", "rect_x0", "rect_y0", "rect_x1", "rect_y1"};
	return std::move(result);
}

static void PdfAnnotationsExecute(ClientContext &context, const string &path, std::vector<std::vector<Value>> &rows) {
	string bytes;
	ReadPdfInput(context, "pdf_annotations", path, bytes);
	std::vector<pdf_qpdf::Annotation> annotations;
	try {
		annotations = pdf_qpdf::ReadAnnotations(bytes);
	} catch (const std::exception &e) {
		throw InvalidInputException("pdf_annotations: %s", string(e.what()));
	}
	for (auto &annot : annotations) {
		Value contents_val = annot.has_contents ? Value(annot.contents) : Value(LogicalType::VARCHAR);
		Value uri_val = annot.has_uri ? Value(annot.uri) : Value(LogicalType::VARCHAR);
		rows.push_back({Value(path), Value::INTEGER(annot.page), Value(PdfNameToText(annot.subtype)), contents_val,
		                uri_val, Value::DOUBLE(annot.rect_x0), Value::DOUBLE(annot.rect_y0),
		                Value::DOUBLE(annot.rect_x1), Value::DOUBLE(annot.rect_y1)});
	}
}

static void PdfAnnotationsScan(ClientContext &context, TableFunctionInput &data_p, DataChunk &output) {
	auto &bind = data_p.bind_data->Cast<PdfQpdfRowsBindData>();
	auto &st = data_p.global_state->Cast<PdfQpdfRowsState>();
	if (!st.executed) {
		for (auto &path : bind.files) {
			PdfAnnotationsExecute(context, path, st.rows);
		}
		st.executed = true;
	}
	PdfQpdfRowsEmit(st, output);
}

//===--------------------------------------------------------------------===//
// pdf_signatures(files) -> one row per filled AcroForm /Sig field.
//
// The qpdf signature-dictionary walk, ByteRange coverage, and OpenSSL CMS
// verification all live in qpdf_ops.cpp (the C++17 qpdf/openssl TU). This file
// only resolves the file glob, parses the raw /M date into a TIMESTAMP, and
// shapes the plain SignatureInfo structs into rows.
//===--------------------------------------------------------------------===//

struct PdfSignaturesBindData : public TableFunctionData {
	vector<string> files;
	string password;
};

// Parse a PDF date string (D:YYYYMMDDHHmmSS[offset...]) into a TIMESTAMP.
// Returns NULL on missing/unparseable input. Offset is ignored — values are
// surfaced as naive local timestamps matching the wall-clock fields in /M.
static Value PdfParseDateOrNull(const string &raw) {
	if (raw.empty()) {
		return Value(LogicalType::TIMESTAMP);
	}
	// Strip optional leading "D:"
	const char *p = raw.c_str();
	if (raw.size() >= 2 && (p[0] == 'D' || p[0] == 'd') && p[1] == ':') {
		p += 2;
	}
	// Need at least YYYYMMDD
	size_t len = strlen(p);
	if (len < 8) {
		return Value(LogicalType::TIMESTAMP);
	}
	auto take = [&](int n, int &out) -> bool {
		if (len < (size_t)n) {
			return false;
		}
		int v = 0;
		for (int i = 0; i < n; i++) {
			if (!std::isdigit(static_cast<unsigned char>(p[i]))) {
				return false;
			}
			v = v * 10 + (p[i] - '0');
		}
		out = v;
		p += n;
		len -= n;
		return true;
	};
	int year = 0, month = 0, day = 0, hour = 0, minute = 0, second = 0;
	if (!take(4, year) || !take(2, month) || !take(2, day)) {
		return Value(LogicalType::TIMESTAMP);
	}
	if (len >= 2) {
		take(2, hour);
	}
	if (len >= 2) {
		take(2, minute);
	}
	if (len >= 2) {
		take(2, second);
	}
	if (month < 1 || month > 12 || day < 1 || day > 31) {
		return Value(LogicalType::TIMESTAMP);
	}
	date_t date;
	if (!Date::TryFromDate((int32_t)year, (int32_t)month, (int32_t)day, date)) {
		return Value(LogicalType::TIMESTAMP);
	}
	dtime_t time = Time::FromTime((int32_t)hour, (int32_t)minute, (int32_t)second, 0);
	timestamp_t ts;
	if (!Timestamp::TryFromDatetime(date, time, ts)) {
		return Value(LogicalType::TIMESTAMP);
	}
	return Value::TIMESTAMP(ts);
}

static unique_ptr<FunctionData> PdfSignaturesBind(ClientContext &context, TableFunctionBindInput &input,
                                                  vector<LogicalType> &return_types, vector<Identifier> &names) {
	auto result = make_uniq<PdfSignaturesBindData>();
	result->files = ResolveFiles(context, StringValue::Get(input.inputs[0]));
	for (auto &kv : input.named_parameters) {
		auto key = StringUtil::Lower(kv.first.GetIdentifierName());
		if (key == "password") {
			result->password = StringValue::Get(kv.second);
		}
	}
	// `file` is included for glob parity with pdf_form_fields / pdf_annotations.
	return_types = {LogicalType::VARCHAR,   LogicalType::VARCHAR, LogicalType::VARCHAR,
	                LogicalType::TIMESTAMP, LogicalType::VARCHAR, LogicalType::VARCHAR,
	                LogicalType::VARCHAR,   LogicalType::BOOLEAN, LogicalType::BOOLEAN};
	names = {"file",   "field_name", "subfilter",         "signing_time", "signer_name",
	         "reason", "location",   "covers_whole_file", "verified"};
	return std::move(result);
}

static void PdfSignaturesExecute(ClientContext &context, const string &path, const string &password,
                                 std::vector<std::vector<Value>> &rows) {
	string bytes;
	ReadPdfInput(context, "pdf_signatures", path, bytes);
	std::vector<pdf_qpdf::SignatureInfo> sigs;
	try {
		sigs = pdf_qpdf::ReadSignatures(bytes, password);
	} catch (const std::exception &e) {
		throw InvalidInputException("pdf_signatures: %s", string(e.what()));
	}
	for (auto &sig : sigs) {
		// Empty string from the boundary means SQL NULL.
		Value subfilter = sig.subfilter.empty() ? Value(LogicalType::VARCHAR) : Value(sig.subfilter);
		Value signing_time = PdfParseDateOrNull(sig.signing_time_raw);
		Value signer_name = sig.signer_name.empty() ? Value(LogicalType::VARCHAR) : Value(sig.signer_name);
		Value reason = sig.reason.empty() ? Value(LogicalType::VARCHAR) : Value(sig.reason);
		Value location = sig.location.empty() ? Value(LogicalType::VARCHAR) : Value(sig.location);
		// verified is NULL when the signature dict carried no usable /Contents.
		Value verified = sig.has_verified ? Value::BOOLEAN(sig.verified) : Value(LogicalType::BOOLEAN);
		rows.push_back({Value(path), Value(sig.field_name), subfilter, signing_time, signer_name, reason, location,
		                Value::BOOLEAN(sig.covers_whole_file), verified});
	}
}

static void PdfSignaturesScan(ClientContext &context, TableFunctionInput &data_p, DataChunk &output) {
	auto &bind = data_p.bind_data->Cast<PdfSignaturesBindData>();
	auto &st = data_p.global_state->Cast<PdfQpdfRowsState>();
	if (!st.executed) {
		for (auto &path : bind.files) {
			PdfSignaturesExecute(context, path, bind.password, st.rows);
		}
		st.executed = true;
	}
	PdfQpdfRowsEmit(st, output);
}

// pdf_sign(input, output, cert_path, key_path) -> one row {output, field_name}.
//
// Creates an adbe.pkcs7.detached CMS signature over the whole file. The qpdf
// field construction, deterministic write, ByteRange patch, and OpenSSL CMS_sign
// all live in qpdf_ops.cpp (the C++17 qpdf/openssl TU). This file only validates
// paths, resolves the named parameters, and shapes the single result row. The
// signed output verifies through pdf_signatures with covers_whole_file = true and
// verified = true.
//===--------------------------------------------------------------------===//

struct PdfSignBindData : public TableFunctionData {
	string input;
	string output;
	string cert_path;
	string key_path;
	string key_password;
	string reason;
	string location;
	string signer_name;
	string field_name = "Signature1";
	string password;
};

static unique_ptr<FunctionData> PdfSignBind(ClientContext &context, TableFunctionBindInput &input,
                                            vector<LogicalType> &return_types, vector<Identifier> &names) {
	auto result = make_uniq<PdfSignBindData>();
	result->input = StringValue::Get(input.inputs[0]);
	result->output = StringValue::Get(input.inputs[1]);
	result->cert_path = StringValue::Get(input.inputs[2]);
	result->key_path = StringValue::Get(input.inputs[3]);
	for (auto &kv : input.named_parameters) {
		auto key = StringUtil::Lower(kv.first.GetIdentifierName());
		if (kv.second.IsNull()) {
			continue;
		}
		if (key == "key_password") {
			result->key_password = StringValue::Get(kv.second);
		} else if (key == "reason") {
			result->reason = StringValue::Get(kv.second);
		} else if (key == "location") {
			result->location = StringValue::Get(kv.second);
		} else if (key == "signer_name") {
			result->signer_name = StringValue::Get(kv.second);
		} else if (key == "field_name") {
			result->field_name = StringValue::Get(kv.second);
		} else if (key == "password") {
			result->password = StringValue::Get(kv.second);
		}
	}
	if (result->field_name.empty()) {
		result->field_name = "Signature1";
	}
	return_types = {LogicalType::VARCHAR, LogicalType::VARCHAR};
	names = {"output", "field_name"};
	return std::move(result);
}

static void PdfSignScan(ClientContext &context, TableFunctionInput &data_p, DataChunk &output) {
	auto &bind = data_p.bind_data->Cast<PdfSignBindData>();
	auto &st = data_p.global_state->Cast<PdfQpdfRowsState>();
	if (!st.executed) {
		PdfCheckAccess(context, bind.input);
		PdfCheckAccess(context, bind.output);
		PdfCheckAccess(context, bind.cert_path);
		PdfCheckAccess(context, bind.key_path);
		PdfOpsCheckInOut("pdf_sign", bind.input, bind.output);
		PdfOpsCheckInputExists("pdf_sign", bind.cert_path);
		PdfOpsCheckInputExists("pdf_sign", bind.key_path);
		try {
			AtomicPdfOutput staged(bind.output);
			pdf_qpdf::SignDetached(bind.input, staged.TempPath(), bind.cert_path, bind.key_path, bind.key_password,
			                       bind.reason, bind.location, bind.signer_name, bind.field_name, bind.password);
			staged.Commit();
		} catch (const std::exception &e) {
			throw InvalidInputException("pdf_sign: %s", string(e.what()));
		}
		st.rows.push_back({Value(bind.output), Value(bind.field_name)});
		st.executed = true;
	}
	PdfQpdfRowsEmit(st, output);
}

//===--------------------------------------------------------------------===//
// pdf_redact(input, output, redactions[, dpi := 200, password := '...'])
//   -> TABLE(page INTEGER, redacted BOOLEAN, boxes_applied INTEGER)
//
// TRUE (raster) redaction — the redacted text is removed, not merely hidden
// behind a drawn rectangle. `redactions` is a LIST(STRUCT(page INTEGER,
// x DOUBLE, y DOUBLE, w DOUBLE, h DOUBLE)) in PDF POINTS with the ORIGIN at the
// page's BOTTOM-LEFT (standard PDF user space): (x, y) is the lower-left corner
// of the box, w/h its width/height. `page` is 1-based.
//
// Every page carrying at least one box is re-rendered to an RGB raster (poppler,
// the same renderer read_pdf/pdf_to_png use), the boxes are painted solid black
// in the raster, and the page is rebuilt (qpdf side) as an image-only page whose
// only content is that raster. The whole page becomes an image, so NO text from
// a redacted page is extractable afterwards. Pages with no boxes are copied
// through untouched and keep their live text.
//
// Two separately-named entry points (read_lines / read_lines_lateral pattern):
//   - pdf_redact          classic table function; bind-time constant args;
//                         named parameters dpi/password work.
//   - pdf_redact_lateral  pure in-out table function; column-ref args only;
//                         no named parameters (dpi=200, password='').
//
// Side effects (rendering + file write) happen at execute/scan time, not bind,
// so a bare EXPLAIN writes nothing.
//===--------------------------------------------------------------------===//
struct RedactBox {
	int page = 0; // 1-based
	double x = 0, y = 0, w = 0, h = 0;
};

struct PdfRedactBindData : public TableFunctionData {
	string input;
	string output;
	string password;
	int32_t dpi = 200;
	vector<RedactBox> boxes;
};

struct PdfRedactState : public GlobalTableFunctionState {
	bool executed = false;
	idx_t emit_idx = 0;
	std::vector<std::vector<Value>> rows;
	idx_t MaxThreads() const override {
		return 1;
	}
};

// Lateral (pure in-out) bind data is schema-only; dpi/password are fixed defaults.
struct PdfRedactLateralBindData : public TableFunctionData {};

// Per-thread local state for pdf_redact_lateral (NOT global state).
struct PdfRedactLateralState : public LocalTableFunctionState {
	idx_t current_row = 0;
	bool row_active = false;
	idx_t emit_idx = 0;
	std::vector<std::vector<Value>> page_rows;
};

// Read a STRUCT field by (case-insensitive) name; throws if absent.
static const Value &RedactStructField(const vector<string> &field_names, const vector<Value> &field_vals,
                                      const char *name) {
	for (idx_t i = 0; i < field_names.size(); i++) {
		if (StringUtil::Lower(field_names[i]) == name) {
			return field_vals[i];
		}
	}
	throw InvalidInputException("pdf_redact: redaction struct is missing required field '%s' "
	                            "(expected STRUCT(page INTEGER, x DOUBLE, y DOUBLE, w DOUBLE, h DOUBLE))",
	                            name);
}

static vector<RedactBox> ParseRedactBoxes(const Value &list_val) {
	vector<RedactBox> boxes;
	if (list_val.IsNull()) {
		return boxes;
	}
	auto &child_type = ListType::GetChildType(list_val.type());
	if (child_type.id() != LogicalTypeId::STRUCT) {
		throw InvalidInputException("pdf_redact: `redactions` must be a LIST of "
		                            "STRUCT(page INTEGER, x DOUBLE, y DOUBLE, w DOUBLE, h DOUBLE)");
	}
	auto &struct_children = StructType::GetChildTypes(child_type);
	vector<string> field_names;
	for (auto &kv : struct_children) {
		field_names.push_back(kv.first.GetIdentifierName());
	}
	for (auto &el : ListValue::GetChildren(list_val)) {
		if (el.IsNull()) {
			throw InvalidInputException("pdf_redact: `redactions` list contains a NULL entry");
		}
		auto &field_vals = StructValue::GetChildren(el);
		RedactBox box;
		box.page =
		    IntegerValue::Get(RedactStructField(field_names, field_vals, "page").DefaultCastAs(LogicalType::INTEGER));
		box.x = DoubleValue::Get(RedactStructField(field_names, field_vals, "x").DefaultCastAs(LogicalType::DOUBLE));
		box.y = DoubleValue::Get(RedactStructField(field_names, field_vals, "y").DefaultCastAs(LogicalType::DOUBLE));
		box.w = DoubleValue::Get(RedactStructField(field_names, field_vals, "w").DefaultCastAs(LogicalType::DOUBLE));
		box.h = DoubleValue::Get(RedactStructField(field_names, field_vals, "h").DefaultCastAs(LogicalType::DOUBLE));
		if (box.page < 1) {
			throw InvalidInputException("pdf_redact: redaction page must be >= 1 (got %d)", box.page);
		}
		// Zero/negative extent is never a true redaction (was accepted but left
		// secrets extractable). Reject so callers cannot think a w=0 box scrubbed text.
		if (!std::isfinite(box.x) || !std::isfinite(box.y) || !std::isfinite(box.w) || !std::isfinite(box.h) ||
		    !std::isfinite(box.x + box.w) || !std::isfinite(box.y + box.h)) {
			throw InvalidInputException("pdf_redact: redaction coordinates must be finite");
		}
		if (!(box.w > 0.0) || !(box.h > 0.0)) {
			throw InvalidInputException("pdf_redact: redaction box w and h must be > 0 (got w=%f h=%f on page %d)",
			                            box.w, box.h, box.page);
		}
		boxes.push_back(box);
	}
	return boxes;
}

static unique_ptr<FunctionData> PdfRedactBind(ClientContext &context, TableFunctionBindInput &input,
                                              vector<LogicalType> &return_types, vector<Identifier> &names) {
	auto result = make_uniq<PdfRedactBindData>();
	result->input = StringValue::Get(input.inputs[0]);
	result->output = StringValue::Get(input.inputs[1]);
	result->boxes = ParseRedactBoxes(input.inputs[2]);

	for (auto &kv : input.named_parameters) {
		auto key = StringUtil::Lower(kv.first.GetIdentifierName());
		if (key == "dpi") {
			result->dpi = IntegerValue::Get(kv.second.DefaultCastAs(LogicalType::INTEGER));
		} else if (key == "password") {
			result->password = StringValue::Get(kv.second);
		}
	}
	if (result->dpi < 1 || result->dpi > 2400) {
		throw InvalidInputException("pdf_redact: dpi must be between 1 and 2400 (got %d)", result->dpi);
	}

	return_types = {LogicalType::INTEGER, LogicalType::BOOLEAN, LogicalType::INTEGER};
	names = {"page", "redacted", "boxes_applied"};
	return std::move(result);
}

static unique_ptr<GlobalTableFunctionState> PdfRedactInit(ClientContext &, TableFunctionInitInput &) {
	return make_uniq<PdfRedactState>();
}

// Fail loudly when poppler cannot resolve display fonts during redaction
// rasterization. Callback + flag live in poppler_private_ops.cpp (C++17);
// base-14 registration in base14_font_data.cpp (C++17). See base14_fonts.hpp.

// Render one page to RGB and paint the given boxes black. `boxes` are in PDF
// points, origin bottom-left. Fills the RebuiltPage (top-down RGB, media dims).
static pdf_qpdf::RebuiltPage RenderRedactedPage(poppler::document &doc, int page_idx0, int dpi,
                                                const vector<const RedactBox *> &boxes,
                                                const pdf_qpdf::RedactGeometry &geom) {
	std::lock_guard<std::recursive_mutex> poppler_guard(PopplerMutex());
	EnsurePopplerErrorCallback();
	// Register base-14 *before* first render; re-run once if poppler still
	// reports missing fonts (first document open can race globalParams).
	PreparePopplerForRendering();
	ResetPopplerMissingDisplayFont();

	unique_ptr<poppler::page> page(doc.create_page(page_idx0));
	if (!page) {
		throw IOException("pdf_redact: could not read page %d", page_idx0 + 1);
	}
	poppler::page_renderer renderer;
	renderer.set_render_hint(poppler::page_renderer::antialiasing, true);
	renderer.set_render_hint(poppler::page_renderer::text_antialiasing, true);
	poppler::image img = renderer.render_page(page.get(), dpi, dpi);
	if (PopplerMissingDisplayFont()) {
		// Retry once. Windows also refreshes the base-14 registration.
		PreparePopplerForRendering();
		ResetPopplerMissingDisplayFont();
		img = renderer.render_page(page.get(), dpi, dpi);
	}
	// Fail loudly only if still missing after retry — silent blank redacts are
	// worse. With bundled binary PFB base-14 this should not fire for
	// Helvetica/Times/Courier PDFs.
	if (PopplerMissingDisplayFont()) {
		throw IOException(
		    "pdf_redact: poppler could not find display fonts for this PDF's fonts — the rendered page would be "
		    "blank/corrupted. Bundled base-14 substitutes (Helvetica/Times/Courier/Symbol/ZapfDingbats) are already "
		    "registered; this PDF likely uses a non-standard font that is neither embedded nor substitutable. Install "
		    "fontconfig + a broader font package (e.g. fonts-liberation) or embed fonts in the source PDF and retry.");
	}
	if (!img.is_valid()) {
		throw IOException("pdf_redact: failed to render page %d", page_idx0 + 1);
	}

	const int W = img.width();
	const int H = img.height();
	const int bpr = img.bytes_per_row();
	const char *data = img.const_data();
	const poppler::image::format_enum fmt = img.format();

	pdf_qpdf::RebuiltPage out;
	out.redacted = true;
	out.width = W;
	out.height = H;
	out.media_w = W * 72.0 / dpi;
	out.media_h = H * 72.0 / dpi;
	out.rgb.resize(static_cast<size_t>(W) * static_cast<size_t>(H) * 3);

	for (int y = 0; y < H; y++) {
		const unsigned char *row = reinterpret_cast<const unsigned char *>(data) + static_cast<size_t>(y) * bpr;
		for (int x = 0; x < W; x++) {
			unsigned char r = 0, g = 0, b = 0;
			switch (fmt) {
			case poppler::image::format_argb32: {
				uint32_t px;
				std::memcpy(&px, row + static_cast<size_t>(x) * 4, sizeof(px));
				r = (px >> 16) & 0xFF;
				g = (px >> 8) & 0xFF;
				b = px & 0xFF;
				break;
			}
			case poppler::image::format_rgb24:
				r = row[x * 3 + 0];
				g = row[x * 3 + 1];
				b = row[x * 3 + 2];
				break;
			case poppler::image::format_bgr24:
				b = row[x * 3 + 0];
				g = row[x * 3 + 1];
				r = row[x * 3 + 2];
				break;
			case poppler::image::format_gray8:
				r = g = b = row[x];
				break;
			case poppler::image::format_mono:
				r = g = b = (row[x / 8] & (0x80 >> (x % 8))) ? 0xFF : 0x00;
				break;
			default:
				throw IOException("pdf_redact: unsupported render format for page %d", page_idx0 + 1);
			}
			size_t o = (static_cast<size_t>(y) * W + x) * 3;
			out.rgb[o + 0] = static_cast<char>(r);
			out.rgb[o + 1] = static_cast<char>(g);
			out.rgb[o + 2] = static_cast<char>(b);
		}
	}

	// Map PDF user-space corners through CropBox and page rotation into the
	// renderer's upright raster. Scaling by the actual raster dimensions also
	// accounts for DPI rounding and /UserUnit scaling.
	auto clamp_pixel = [](double v, int hi) {
		return std::max(0.0, std::min(static_cast<double>(hi), v));
	};
	const double cw = geom.x1 - geom.x0, ch = geom.y1 - geom.y0;
	auto project = [&](double x, double y) -> std::pair<double, double> {
		x -= geom.x0;
		y -= geom.y0;
		switch (geom.rotation) {
		case 90:
			return {y / ch * W, x / cw * H};
		case 180:
			return {(cw - x) / cw * W, y / ch * H};
		case 270:
			return {(ch - y) / ch * W, (cw - x) / cw * H};
		default:
			return {x / cw * W, (ch - y) / ch * H};
		}
	};
	for (const RedactBox *box : boxes) {
		double minx = W, maxx = 0, miny = H, maxy = 0;
		for (int xi = 0; xi < 2; ++xi)
			for (int yi = 0; yi < 2; ++yi) {
				auto pt = project(box->x + xi * box->w, box->y + yi * box->h);
				minx = std::min(minx, pt.first);
				maxx = std::max(maxx, pt.first);
				miny = std::min(miny, pt.second);
				maxy = std::max(maxy, pt.second);
			}
		int px0 = static_cast<int>(std::floor(clamp_pixel(minx, W)));
		int px1 = static_cast<int>(std::ceil(clamp_pixel(maxx, W)));
		int ry0 = static_cast<int>(std::floor(clamp_pixel(miny, H)));
		int ry1 = static_cast<int>(std::ceil(clamp_pixel(maxy, H)));
		if (px0 >= px1 || ry0 >= ry1)
			throw InvalidInputException("pdf_redact: box does not intersect page CropBox");
		for (int y = ry0; y < ry1; y++)
			for (int x = px0; x < px1; x++) {
				size_t o = (static_cast<size_t>(y) * W + x) * 3;
				out.rgb[o] = out.rgb[o + 1] = out.rgb[o + 2] = 0;
			}
	}

	return out;
}

// Shared redaction core used by both pdf_redact (constant-arg scan) and
// pdf_redact_lateral (per-row in-out). Appends one result row per output page.
static void PdfRedactExecuteFile(ClientContext &context, const string &input_path, const string &output_path,
                                 const string &password, int32_t dpi, const vector<RedactBox> &boxes,
                                 std::vector<std::vector<Value>> &rows) {
	PdfCheckAccess(context, input_path);
	PdfCheckAccess(context, output_path);
	PdfOpsCheckInputExists("pdf_redact", input_path);
	PdfOpsCheckOutputDir("pdf_redact", PdfOpsParentDir(output_path));
	if (PdfSameFile(input_path, output_path)) {
		throw InvalidInputException("pdf_redact: output path must differ from input path '%s'", input_path);
	}

	string bytes;
	ReadAllBytes(context, input_path, bytes);
	auto doc = LoadDoc(bytes, password, input_path);
	const int page_count = doc->pages();

	for (auto &box : boxes) {
		if (box.page > page_count) {
			throw InvalidInputException("pdf_redact: redaction page %d is out of range (document has %d page%s)",
			                            box.page, page_count, page_count == 1 ? "" : "s");
		}
	}

	auto geometry = pdf_qpdf::ReadRedactGeometry(input_path, password);
	if (geometry.size() != static_cast<size_t>(page_count))
		throw InvalidInputException("pdf_redact: geometry page count mismatch");
	std::vector<pdf_qpdf::RebuiltPage> rebuilt(static_cast<size_t>(page_count));
	std::vector<int> box_counts(static_cast<size_t>(page_count), 0);
	for (int p = 1; p <= page_count; p++) {
		vector<const RedactBox *> page_boxes;
		for (auto &box : boxes) {
			if (box.page == p) {
				page_boxes.push_back(&box);
			}
		}
		if (page_boxes.empty()) {
			rebuilt[p - 1].redacted = false;
			continue;
		}
		rebuilt[p - 1] = RenderRedactedPage(*doc, p - 1, dpi, page_boxes, geometry[p - 1]);
		box_counts[p - 1] = static_cast<int>(page_boxes.size());
	}

	try {
		AtomicPdfOutput staged(output_path);
		pdf_qpdf::RebuildPagesAsImages(input_path, staged.TempPath(), rebuilt, password);
		staged.Commit();
	} catch (const std::exception &e) {
		throw InvalidInputException("pdf_redact: %s", string(e.what()));
	}

	for (int p = 1; p <= page_count; p++) {
		rows.push_back({Value::INTEGER(p), Value::BOOLEAN(rebuilt[p - 1].redacted), Value::INTEGER(box_counts[p - 1])});
	}
}

static void PdfRedactScan(ClientContext &context, TableFunctionInput &data_p, DataChunk &output) {
	auto &bind = data_p.bind_data->Cast<PdfRedactBindData>();
	auto &st = data_p.global_state->Cast<PdfRedactState>();
	if (!st.executed) {
		PdfRedactExecuteFile(context, bind.input, bind.output, bind.password, bind.dpi, bind.boxes, st.rows);
		st.executed = true;
	}
	idx_t count = 0;
	while (count < STANDARD_VECTOR_SIZE && st.emit_idx < st.rows.size()) {
		auto &row = st.rows[st.emit_idx];
		for (idx_t col = 0; col < row.size(); col++) {
			output.SetValue(col, count, row[col]);
		}
		st.emit_idx++;
		count++;
	}
	output.SetChildCardinality(count);
}

// =============================================================================
// Lateral join version: pdf_redact_lateral
// Pure in-out table function (function=nullptr). Named parameters don't work
// with in_out functions — dpi defaults to 200, password to ''.
// =============================================================================

static unique_ptr<FunctionData> PdfRedactLateralBind(ClientContext &, TableFunctionBindInput &,
                                                     vector<LogicalType> &return_types, vector<Identifier> &names) {
	return_types = {LogicalType::INTEGER, LogicalType::BOOLEAN, LogicalType::INTEGER};
	names = {"page", "redacted", "boxes_applied"};
	return make_uniq<PdfRedactLateralBindData>();
}

static unique_ptr<LocalTableFunctionState> PdfRedactLateralLocalInit(ExecutionContext &, TableFunctionInitInput &,
                                                                     GlobalTableFunctionState *) {
	return make_uniq<PdfRedactLateralState>();
}

// OperatorResultType protocol (mirrors ReadTextLinesLateralInOut):
//   - input.size()==0 → empty chunk + FINISHED
//   - never return FINISHED while carrying output rows
//   - HAVE_MORE_OUTPUT while the active row still has page rows, or the input
//     chunk still has unprocessed rows
//   - NEED_MORE_INPUT (after resetting current_row) when the chunk is fully
//     consumed (may still carry output rows — FINISHED alone requires empty)
static OperatorResultType PdfRedactLateralInOut(ExecutionContext &context, TableFunctionInput &data_p, DataChunk &input,
                                                DataChunk &output) {
	auto &state = data_p.local_state->Cast<PdfRedactLateralState>();

	if (input.size() == 0) {
		output.SetChildCardinality(0);
		return OperatorResultType::FINISHED;
	}

	if (input.ColumnCount() < 3) {
		throw InvalidInputException("pdf_redact_lateral: expected 3 arguments (input, output, redactions), got %llu",
		                            (unsigned long long)input.ColumnCount());
	}

	idx_t out_count = 0;
	while (out_count < STANDARD_VECTOR_SIZE) {
		if (!state.row_active) {
			if (state.current_row >= input.size()) {
				break;
			}

			const Value path_v = input.GetValue(0, state.current_row);
			const Value out_v = input.GetValue(1, state.current_row);
			const Value boxes_v = input.GetValue(2, state.current_row);

			// Skip NULL input path or NULL boxes (like read_lines_lateral skips NULL paths).
			if (path_v.IsNull() || boxes_v.IsNull()) {
				state.current_row++;
				continue;
			}
			if (out_v.IsNull()) {
				throw InvalidInputException("pdf_redact_lateral: output path must not be NULL");
			}

			const string input_path = StringValue::Get(path_v);
			const string output_path = StringValue::Get(out_v);
			vector<RedactBox> boxes = ParseRedactBoxes(boxes_v);

			state.page_rows.clear();
			// Lateral: fixed defaults (dpi=200, password='').
			PdfRedactExecuteFile(context.client, input_path, output_path, /*password=*/"", /*dpi=*/200, boxes,
			                     state.page_rows);
			state.row_active = true;
			state.emit_idx = 0;
		}

		while (out_count < STANDARD_VECTOR_SIZE && state.emit_idx < state.page_rows.size()) {
			auto &row = state.page_rows[state.emit_idx];
			for (idx_t col = 0; col < row.size(); col++) {
				output.SetValue(col, out_count, row[col]);
			}
			state.emit_idx++;
			out_count++;
		}

		if (state.emit_idx >= state.page_rows.size()) {
			state.row_active = false;
			state.page_rows.clear();
			state.emit_idx = 0;
			state.current_row++;
			if (out_count == 0) {
				// Zero-page edge case: advance without returning empty mid-chunk.
				continue;
			}
		}

		// Exit if we filled the vector or have no more work that packs into
		// remaining slots without a re-enter.
		if (out_count >= STANDARD_VECTOR_SIZE || state.row_active || state.current_row >= input.size()) {
			break;
		}
	}

	output.SetChildCardinality(out_count);

	// More page rows from the active input row?
	if (state.row_active) {
		return OperatorResultType::HAVE_MORE_OUTPUT;
	}
	// More input rows in this chunk?
	if (state.current_row < input.size()) {
		return OperatorResultType::HAVE_MORE_OUTPUT;
	}

	// Chunk fully consumed. Reset for the next input chunk. Do NOT return
	// FINISHED here — that requires an empty output chunk.
	state.current_row = 0;
	return OperatorResultType::NEED_MORE_INPUT;
}

//===--------------------------------------------------------------------===//
// pdf_images(files) -> one row per embedded raster image XObject per page.
//
// The page walk, filter-chain inspection, encoded-bytes passthrough, and PNG
// re-wrapping all live in qpdf_ops.cpp (the C++17 qpdf TU). This file resolves
// the file glob, parses the `password` named param, and shapes the plain
// EmbeddedImage structs into rows (emitting `data` as a BLOB).
//===--------------------------------------------------------------------===//

struct PdfImagesBindData : public TableFunctionData {
	vector<string> files;
	string password;
};

static unique_ptr<FunctionData> PdfImagesBind(ClientContext &context, TableFunctionBindInput &input,
                                              vector<LogicalType> &return_types, vector<Identifier> &names) {
	auto result = make_uniq<PdfImagesBindData>();
	result->files = ResolveFiles(context, StringValue::Get(input.inputs[0]));
	for (auto &kv : input.named_parameters) {
		auto key = StringUtil::Lower(kv.first.GetIdentifierName());
		if (key == "password") {
			result->password = StringValue::Get(kv.second);
		}
	}
	// `file` is included for glob parity with the other qpdf-backed table funcs.
	return_types = {LogicalType::VARCHAR, LogicalType::INTEGER, LogicalType::INTEGER, LogicalType::VARCHAR,
	                LogicalType::INTEGER, LogicalType::INTEGER, LogicalType::INTEGER, LogicalType::VARCHAR,
	                LogicalType::VARCHAR, LogicalType::BLOB};
	names = {"file",       "page",   "image_index", "name", "width", "height", "bits_per_component",
	         "colorspace", "format", "data"};
	return std::move(result);
}

static void PdfImagesExecute(ClientContext &context, const string &path, const string &password,
                             std::vector<std::vector<Value>> &rows) {
	string bytes;
	ReadPdfInput(context, "pdf_images", path, bytes);
	std::vector<pdf_qpdf::EmbeddedImage> imgs;
	try {
		imgs = pdf_qpdf::ReadImages(bytes, password);
	} catch (const std::exception &e) {
		throw InvalidInputException("pdf_images: %s", string(e.what()));
	}
	for (auto &img : imgs) {
		Value colorspace = img.colorspace.empty() ? Value(LogicalType::VARCHAR) : Value(img.colorspace);
		Value data = Value::BLOB(const_data_ptr_cast(img.data.data()), img.data.size());
		rows.push_back({Value(path), Value::INTEGER(img.page), Value::INTEGER(img.image_index), Value(img.name),
		                Value::INTEGER(img.width), Value::INTEGER(img.height), Value::INTEGER(img.bits_per_component),
		                colorspace, Value(img.format), data});
	}
}

static void PdfImagesScan(ClientContext &context, TableFunctionInput &data_p, DataChunk &output) {
	auto &bind = data_p.bind_data->Cast<PdfImagesBindData>();
	auto &st = data_p.global_state->Cast<PdfQpdfRowsState>();
	if (!st.executed) {
		for (auto &path : bind.files) {
			PdfImagesExecute(context, path, bind.password, st.rows);
		}
		st.executed = true;
	}
	PdfQpdfRowsEmit(st, output);
}

//===--------------------------------------------------------------------===//
// Registration
//===--------------------------------------------------------------------===//

//===--------------------------------------------------------------------===//
// Comprehensive poppler-cpp surface (high-value gaps)
//   pdf_pages_info  — per-page geometry / orientation / label
//   pdf_info        — includes permission bits + form/js/ids/mode
//   pdf_fonts       — embedded/external font inventory
//   pdf_destinations— named destination map
//   pdf_page_images — render every page to PNG (SQL handoff for SOTA OCR)
//   pdf_write_page_images — write page PNGs to out_dir/<stem>/p{N}.png
// Comprehensive qpdf surface (high-value gaps)
//   pdf_qpdf_info   — linearization / xref / encryption details
//   pdf_json        — structural JSON dump
//   pdf_repair      — content-normalization repair write
//===--------------------------------------------------------------------===//

static const char *OrientationName(poppler::page::orientation_enum o) {
	switch (o) {
	case poppler::page::landscape:
		return "landscape";
	case poppler::page::seascape:
		return "seascape";
	case poppler::page::upside_down:
		return "upside_down";
	case poppler::page::portrait:
	default:
		return "portrait";
	}
}

static int OrientationDegrees(poppler::page::orientation_enum o) {
	switch (o) {
	case poppler::page::landscape:
		return 90;
	case poppler::page::upside_down:
		return 180;
	case poppler::page::seascape:
		return 270;
	case poppler::page::portrait:
	default:
		return 0;
	}
}

static const char *PageModeName(poppler::document::page_mode_enum m) {
	switch (m) {
	case poppler::document::use_outlines:
		return "use_outlines";
	case poppler::document::use_thumbs:
		return "use_thumbs";
	case poppler::document::fullscreen:
		return "fullscreen";
	case poppler::document::use_oc:
		return "use_oc";
	case poppler::document::use_attach:
		return "use_attach";
	case poppler::document::use_none:
	default:
		return "use_none";
	}
}

static const char *PageLayoutName(poppler::document::page_layout_enum l) {
	switch (l) {
	case poppler::document::single_page:
		return "single_page";
	case poppler::document::one_column:
		return "one_column";
	case poppler::document::two_column_left:
		return "two_column_left";
	case poppler::document::two_column_right:
		return "two_column_right";
	case poppler::document::two_page_left:
		return "two_page_left";
	case poppler::document::two_page_right:
		return "two_page_right";
	case poppler::document::no_layout:
	default:
		return "no_layout";
	}
}

// poppler::document has both `enum class form_type` and a method form_type(),
// so the type name is hidden in this scope under C++11. Use the underlying int.
static const char *FormTypeName(int t) {
	// Values match poppler::document::form_type { none=0, acro=1, xfa=2 }.
	switch (t) {
	case 1:
		return "acro";
	case 2:
		return "xfa";
	case 0:
	default:
		return "none";
	}
}

static const char *FontTypeName(poppler::font_info::type_enum t) {
	switch (t) {
	case poppler::font_info::type1:
		return "type1";
	case poppler::font_info::type1c:
		return "type1c";
	case poppler::font_info::type1c_ot:
		return "type1c_ot";
	case poppler::font_info::type3:
		return "type3";
	case poppler::font_info::truetype:
		return "truetype";
	case poppler::font_info::truetype_ot:
		return "truetype_ot";
	case poppler::font_info::cid_type0:
		return "cid_type0";
	case poppler::font_info::cid_type0c:
		return "cid_type0c";
	case poppler::font_info::cid_type0c_ot:
		return "cid_type0c_ot";
	case poppler::font_info::cid_truetype:
		return "cid_truetype";
	case poppler::font_info::cid_truetype_ot:
		return "cid_truetype_ot";
	case poppler::font_info::unknown:
	default:
		return "unknown";
	}
}

static const char *DestinationTypeName(poppler::destination::type_enum t) {
	switch (t) {
	case poppler::destination::xyz:
		return "xyz";
	case poppler::destination::fit:
		return "fit";
	case poppler::destination::fit_h:
		return "fit_h";
	case poppler::destination::fit_v:
		return "fit_v";
	case poppler::destination::fit_r:
		return "fit_r";
	case poppler::destination::fit_b:
		return "fit_b";
	case poppler::destination::fit_b_h:
		return "fit_b_h";
	case poppler::destination::fit_b_v:
		return "fit_b_v";
	case poppler::destination::unknown:
	default:
		return "unknown";
	}
}

//---- pdf_pages_info -------------------------------------------------------
struct PdfPagesInfoRow {
	int page = 0;
	double width = 0, height = 0;
	double media_w = 0, media_h = 0;
	double crop_w = 0, crop_h = 0;
	int rotation = 0;
	string orientation;
	string label;
	double duration = -1;
};

struct PdfPagesInfoState : public GlobalTableFunctionState {
	idx_t file_idx = 0;
	idx_t row_idx = 0;
	string current_file;
	int page_count = 0;
	bool has_page_labels = false;
	std::vector<PdfPagesInfoRow> rows;
	idx_t MaxThreads() const override {
		return 1;
	}
};

static unique_ptr<FunctionData> PdfPagesInfoBind(ClientContext &context, TableFunctionBindInput &input,
                                                 vector<LogicalType> &return_types, vector<Identifier> &names) {
	return_types = {LogicalType::VARCHAR, LogicalType::INTEGER, LogicalType::INTEGER, LogicalType::DOUBLE,
	                LogicalType::DOUBLE,  LogicalType::DOUBLE,  LogicalType::DOUBLE,  LogicalType::DOUBLE,
	                LogicalType::DOUBLE,  LogicalType::INTEGER, LogicalType::VARCHAR, LogicalType::VARCHAR,
	                LogicalType::DOUBLE};
	names = {"file",       "page",        "page_count", "width",       "height", "media_width", "media_height",
	         "crop_width", "crop_height", "rotation",   "orientation", "label",  "duration"};
	return PdfInspectBindCommon(context, input);
}

static unique_ptr<GlobalTableFunctionState> PdfPagesInfoInit(ClientContext &, TableFunctionInitInput &) {
	return make_uniq<PdfPagesInfoState>();
}

static void PdfPagesInfoScan(ClientContext &context, TableFunctionInput &data_p, DataChunk &output) {
	std::lock_guard<std::recursive_mutex> poppler_guard(PopplerMutex());
	auto &bind = data_p.bind_data->Cast<PdfInspectBindData>();
	auto &st = data_p.global_state->Cast<PdfPagesInfoState>();
	idx_t count = 0;
	while (count < STANDARD_VECTOR_SIZE) {
		if (st.row_idx >= st.rows.size()) {
			if (st.file_idx >= bind.files.size()) {
				break;
			}
			st.rows.clear();
			st.row_idx = 0;
			st.current_file = bind.files[st.file_idx++];
			string bytes;
			ReadAllBytes(context, st.current_file, bytes);
			auto doc = LoadDoc(bytes, bind.opt.password, st.current_file);
			st.has_page_labels = pdf_qpdf::HasPageLabels(bytes, bind.opt.password);
			st.page_count = doc->pages();
			for (int i = 0; i < st.page_count; i++) {
				unique_ptr<poppler::page> page(doc->create_page(i));
				if (!page) {
					continue;
				}
				PdfPagesInfoRow row;
				row.page = i + 1;
				auto crop = page->page_rect(poppler::crop_box);
				auto media = page->page_rect(poppler::media_box);
				row.width = crop.width();
				row.height = crop.height();
				row.crop_w = crop.width();
				row.crop_h = crop.height();
				row.media_w = media.width();
				row.media_h = media.height();
				auto ori = page->orientation();
				row.orientation = OrientationName(ori);
				row.rotation = OrientationDegrees(ori);
				auto poppler_label = UStringToUtf8(page->label());
				if (st.has_page_labels) {
					row.label = std::move(poppler_label);
				}
				row.duration = page->duration();
				st.rows.push_back(std::move(row));
			}
			continue;
		}
		auto &row = st.rows[st.row_idx];
		OutString(output.data[0], count, st.current_file);
		OutInt32(output.data[1], count, row.page);
		OutInt32(output.data[2], count, st.page_count);
		OutDouble(output.data[3], count, row.width);
		OutDouble(output.data[4], count, row.height);
		OutDouble(output.data[5], count, row.media_w);
		OutDouble(output.data[6], count, row.media_h);
		OutDouble(output.data[7], count, row.crop_w);
		OutDouble(output.data[8], count, row.crop_h);
		OutInt32(output.data[9], count, row.rotation);
		OutString(output.data[10], count, row.orientation);
		OutStringOrNull(output.data[11], count, row.label);
		if (row.duration < 0) {
			OutDoubleNull(output.data[12], count);
		} else {
			OutDouble(output.data[12], count, row.duration);
		}
		st.row_idx++;
		count++;
	}
	output.SetChildCardinality(count);
}

//---- pdf_fonts ------------------------------------------------------------
struct PdfFontRow {
	int page = 0; // 1-based; 0 when unknown / document-level
	string name;
	string type;
	bool embedded = false;
	bool subset = false;
	string file;
};

struct PdfFontsState : public GlobalTableFunctionState {
	idx_t file_idx = 0;
	idx_t row_idx = 0;
	string current_file;
	std::vector<PdfFontRow> rows;
	idx_t MaxThreads() const override {
		return 1;
	}
};

static unique_ptr<FunctionData> PdfFontsBind(ClientContext &context, TableFunctionBindInput &input,
                                             vector<LogicalType> &return_types, vector<Identifier> &names) {
	return_types = {LogicalType::VARCHAR, LogicalType::INTEGER, LogicalType::VARCHAR, LogicalType::VARCHAR,
	                LogicalType::BOOLEAN, LogicalType::BOOLEAN, LogicalType::VARCHAR};
	names = {"file", "page", "name", "type", "embedded", "subset", "font_file"};
	return PdfInspectBindCommon(context, input);
}

static unique_ptr<GlobalTableFunctionState> PdfFontsInit(ClientContext &, TableFunctionInitInput &) {
	return make_uniq<PdfFontsState>();
}

static void PdfFontsScan(ClientContext &context, TableFunctionInput &data_p, DataChunk &output) {
	std::lock_guard<std::recursive_mutex> poppler_guard(PopplerMutex());
	auto &bind = data_p.bind_data->Cast<PdfInspectBindData>();
	auto &st = data_p.global_state->Cast<PdfFontsState>();
	idx_t count = 0;
	while (count < STANDARD_VECTOR_SIZE) {
		if (st.row_idx >= st.rows.size()) {
			if (st.file_idx >= bind.files.size()) {
				break;
			}
			st.rows.clear();
			st.row_idx = 0;
			st.current_file = bind.files[st.file_idx++];
			string bytes;
			ReadAllBytes(context, st.current_file, bytes);
			auto doc = LoadDoc(bytes, bind.opt.password, st.current_file);
			// Prefer the page-walking iterator so each font is tagged with the
			// page it first appears on; fall back to document::fonts() if the
			// iterator is unavailable.
			unique_ptr<poppler::font_iterator> it(doc->create_font_iterator(0));
			if (it) {
				while (it->has_next()) {
					int page0 = it->current_page();
					auto fonts = it->next();
					for (auto &fi : fonts) {
						PdfFontRow row;
						row.page = page0 + 1;
						row.name = fi.name();
						row.type = FontTypeName(fi.type());
						row.embedded = fi.is_embedded();
						row.subset = fi.is_subset();
						row.file = fi.file();
						st.rows.push_back(std::move(row));
					}
				}
			} else {
				for (auto &fi : doc->fonts()) {
					PdfFontRow row;
					row.page = 0;
					row.name = fi.name();
					row.type = FontTypeName(fi.type());
					row.embedded = fi.is_embedded();
					row.subset = fi.is_subset();
					row.file = fi.file();
					st.rows.push_back(std::move(row));
				}
			}
			continue;
		}
		auto &row = st.rows[st.row_idx];
		OutString(output.data[0], count, st.current_file);
		if (row.page > 0) {
			OutInt32(output.data[1], count, row.page);
		} else {
			OutInt32Null(output.data[1], count);
		}
		OutStringOrNull(output.data[2], count, row.name);
		OutString(output.data[3], count, row.type);
		OutBool(output.data[4], count, row.embedded);
		OutBool(output.data[5], count, row.subset);
		OutStringOrNull(output.data[6], count, row.file);
		st.row_idx++;
		count++;
	}
	output.SetChildCardinality(count);
}

//---- pdf_destinations -----------------------------------------------------
struct PdfDestRow {
	string name;
	string type;
	int page = 0;
	double left = 0, bottom = 0, right = 0, top = 0, zoom = 0;
	bool change_left = false, change_top = false, change_zoom = false;
};

struct PdfDestinationsState : public GlobalTableFunctionState {
	idx_t file_idx = 0;
	idx_t row_idx = 0;
	string current_file;
	std::vector<PdfDestRow> rows;
	idx_t MaxThreads() const override {
		return 1;
	}
};

static unique_ptr<FunctionData> PdfDestinationsBind(ClientContext &context, TableFunctionBindInput &input,
                                                    vector<LogicalType> &return_types, vector<Identifier> &names) {
	return_types = {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::INTEGER,
	                LogicalType::DOUBLE,  LogicalType::DOUBLE,  LogicalType::DOUBLE,  LogicalType::DOUBLE,
	                LogicalType::DOUBLE,  LogicalType::BOOLEAN, LogicalType::BOOLEAN, LogicalType::BOOLEAN};
	names = {"file",  "name", "type", "page",        "left",       "bottom",
	         "right", "top",  "zoom", "change_left", "change_top", "change_zoom"};
	return PdfInspectBindCommon(context, input);
}

static unique_ptr<GlobalTableFunctionState> PdfDestinationsInit(ClientContext &, TableFunctionInitInput &) {
	return make_uniq<PdfDestinationsState>();
}

static void PdfDestinationsScan(ClientContext &context, TableFunctionInput &data_p, DataChunk &output) {
	std::lock_guard<std::recursive_mutex> poppler_guard(PopplerMutex());
	auto &bind = data_p.bind_data->Cast<PdfInspectBindData>();
	auto &st = data_p.global_state->Cast<PdfDestinationsState>();
	idx_t count = 0;
	while (count < STANDARD_VECTOR_SIZE) {
		if (st.row_idx >= st.rows.size()) {
			if (st.file_idx >= bind.files.size()) {
				break;
			}
			st.rows.clear();
			st.row_idx = 0;
			st.current_file = bind.files[st.file_idx++];
			string bytes;
			ReadAllBytes(context, st.current_file, bytes);
			auto doc = LoadDoc(bytes, bind.opt.password, st.current_file);
			// create_destination_map returns by value; destinations are movable.
			auto dest_map = doc->create_destination_map();
			for (auto &kv : dest_map) {
				PdfDestRow row;
				row.name = kv.first;
				auto &d = kv.second;
				row.type = DestinationTypeName(d.type());
				row.page = d.page_number();
				row.left = d.left();
				row.bottom = d.bottom();
				row.right = d.right();
				row.top = d.top();
				row.zoom = d.zoom();
				row.change_left = d.is_change_left();
				row.change_top = d.is_change_top();
				row.change_zoom = d.is_change_zoom();
				st.rows.push_back(std::move(row));
			}
			continue;
		}
		auto &row = st.rows[st.row_idx];
		OutString(output.data[0], count, st.current_file);
		OutString(output.data[1], count, row.name);
		OutString(output.data[2], count, row.type);
		OutInt32(output.data[3], count, row.page);
		OutDouble(output.data[4], count, row.left);
		OutDouble(output.data[5], count, row.bottom);
		OutDouble(output.data[6], count, row.right);
		OutDouble(output.data[7], count, row.top);
		OutDouble(output.data[8], count, row.zoom);
		OutBool(output.data[9], count, row.change_left);
		OutBool(output.data[10], count, row.change_top);
		OutBool(output.data[11], count, row.change_zoom);
		st.row_idx++;
		count++;
	}
	output.SetChildCardinality(count);
}

//---- pdf_page_images — render each page to PNG for SOTA / llm pipelines ----
struct PdfPageImagesBindData : public TableFunctionData {
	string format = "png";
	vector<string> files;
	PdfOptions opt;
	int32_t dpi = 150;
};

struct PdfPageImagesRow {
	int page = 0;
	int width = 0;
	int height = 0;
	string png;
};

struct PdfPageImagesState : public GlobalTableFunctionState {
	vector<column_t> column_ids;
	bool needs_image = false;
	idx_t file_idx = 0;
	string current_file;
	string file_bytes;
	unique_ptr<poppler::document> doc;
	int page_count = 0;
	int next_page = 0;
	int last_page = 0;
	idx_t MaxThreads() const override {
		return 1;
	}
};

static unique_ptr<FunctionData> PdfPageImagesBind(ClientContext &context, TableFunctionBindInput &input,
                                                  vector<LogicalType> &return_types, vector<Identifier> &names) {
	auto result = make_uniq<PdfPageImagesBindData>();
	result->files = ResolveFiles(context, StringValue::Get(input.inputs[0]));
	ParseNamed(input.named_parameters, result->opt);
	PdfCheckOcrPaths(context, result->opt);
	for (auto &kv : input.named_parameters) {
		if (StringUtil::Lower(kv.first.GetIdentifierName()) == "dpi") {
			result->dpi = IntegerValue::Get(kv.second);
		}
	}
	for (auto &kv : input.named_parameters) {
		if (StringUtil::Lower(kv.first.GetIdentifierName()) == "format")
			result->format = StringUtil::Lower(StringValue::Get(kv.second));
	}
	if (result->format != "png" && result->format != "svg")
		throw BinderException("pdf_render: format must be png or svg");
	if (result->dpi < 1 || result->dpi > 2400) {
		throw InvalidInputException("pdf_page_images: dpi must be between 1 and 2400 (got %d)", result->dpi);
	}
	return_types = {LogicalType::VARCHAR, LogicalType::INTEGER, LogicalType::INTEGER, LogicalType::INTEGER,
	                LogicalType::INTEGER, LogicalType::INTEGER, LogicalType::BLOB};
	names = {"file", "page", "page_count", "dpi", "width", "height", Identifier(result->format)};
	if (result->format == "svg")
		return_types[6] = LogicalType::VARCHAR;
	return std::move(result);
}

static unique_ptr<GlobalTableFunctionState> PdfPageImagesInit(ClientContext &, TableFunctionInitInput &input) {
	auto state = make_uniq<PdfPageImagesState>();
	state->column_ids = input.column_ids;
	for (auto col : state->column_ids)
		if (col == 4 || col == 5 || col == 6)
			state->needs_image = true;
	return std::move(state);
}

static void PdfPageImagesScan(ClientContext &context, TableFunctionInput &data_p, DataChunk &output) {
	auto &bind = data_p.bind_data->Cast<PdfPageImagesBindData>();
	auto &st = data_p.global_state->Cast<PdfPageImagesState>();
	// PNG rendering is expensive: return a page promptly rather than filling a vector.
	while (!st.doc || st.next_page > st.last_page) {
		st.doc.reset();
		if (st.file_idx >= bind.files.size()) {
			output.SetChildCardinality(0);
			return;
		}
		st.current_file = bind.files[st.file_idx++];
		ReadAllBytes(context, st.current_file, st.file_bytes);
		st.doc = LoadDoc(st.file_bytes, bind.opt.password, st.current_file);
		st.page_count = st.doc->pages();
		st.next_page = bind.opt.first_page > 0 ? bind.opt.first_page : 1;
		st.last_page = bind.opt.last_page < 0 ? st.page_count : MinValue<int>(bind.opt.last_page, st.page_count);
	}
	context.BlockingInterruptCheck();
	const int page = st.next_page++;
	string png;
	if (st.needs_image)
		png = RenderPageToPngBytes(*st.doc, page, bind.dpi, "pdf_page_images");
	int width = 0, height = 0;
	if (png.size() >= 24) {
		auto u32be = [](const char *b) -> int {
			return (static_cast<unsigned char>(b[0]) << 24) | (static_cast<unsigned char>(b[1]) << 16) |
			       (static_cast<unsigned char>(b[2]) << 8) | static_cast<unsigned char>(b[3]);
		};
		width = u32be(png.data() + 16);
		height = u32be(png.data() + 20);
	}
	string encoded;
	if (st.needs_image && bind.format == "svg")
		encoded = PngToSvg(*st.doc, page, png);
	for (idx_t col = 0; col < st.column_ids.size(); ++col) {
		auto &out = output.data[col];
		switch (st.column_ids[col]) {
		case 0:
			OutString(out, 0, st.current_file);
			break;
		case 1:
			OutInt32(out, 0, page);
			break;
		case 2:
			OutInt32(out, 0, st.page_count);
			break;
		case 3:
			OutInt32(out, 0, bind.dpi);
			break;
		case 4:
			OutInt32(out, 0, width);
			break;
		case 5:
			OutInt32(out, 0, height);
			break;
		case 6:
			if (bind.format == "svg")
				OutString(out, 0, encoded);
			else
				OutBlob(out, 0, png);
			break;
		default:
			out.SetValue(0, Value::BIGINT(page - 1));
			break;
		}
	}
	output.SetChildCardinality(1);
}

//---- pdf_write_page_images — render each page to on-disk PNG previews --------
//
// Product surface for apps that need preview trees on disk without shelling
// out to pdftoppm. Same raster path as pdf_page_images / pdf_to_png
// (RenderPageToPngBytes + bundled base-14 fonts), but WRITES files:
//
//   <out_dir>/<stem>/p1.png, p2.png, …   (1-based page, no zero-pad)
//
// Top-level out_dir and per-stem subdirs are created if missing. Overwrite
// semantics match other writers (existing PNGs are replaced). Side effects at
// scan time so EXPLAIN writes nothing. MaxThreads=1 (PopplerMutex already
// serializes raster work).
//
// Signature:
//   pdf_write_page_images(path_or_glob, out_dir
//                         [, password, dpi, first_page, last_page])
//   -> TABLE(file, page, out_path, width, height, bytes)
struct PdfWritePageImagesBindData : public TableFunctionData {
	string format = "png";
	vector<string> files;
	string out_dir;
	PdfOptions opt;
	int32_t dpi = 150;
};

struct PdfWritePageImagesRow {
	string file;
	int page = 0;
	string out_path;
	int width = 0;
	int height = 0;
	int64_t bytes = 0;
};

struct PdfWritePageImagesState : public GlobalTableFunctionState {
	bool executed = false;
	idx_t emit_idx = 0;
	std::vector<PdfWritePageImagesRow> rows;
	idx_t MaxThreads() const override {
		return 1;
	}
};

// Join out_dir + relative path with a portable separator (no trailing slash
// on out_dir assumed; tolerate one if the caller passes it).
static string PdfWriteJoinPath(const string &dir, const string &leaf) {
#ifdef _WIN32
	const char sep = '\\';
#else
	const char sep = '/';
#endif
	if (dir.empty()) {
		return leaf;
	}
	char last = dir.back();
	if (last == '/' || last == '\\') {
		return dir + leaf;
	}
	return dir + sep + leaf;
}

// Output layout is out_dir/<stem>/p{N}.png. Two inputs that share a stem would
// silently overwrite each other. Compare stems case-insensitively so Windows
// (and case-insensitive macOS) cannot collide on Hello.pdf vs hello.pdf.
static void PdfWritePageImagesCheckStemCollisions(const vector<string> &files) {
	std::map<string, string> claimed;
	for (auto &path : files) {
		string stem = PdfOpsStem(path);
		PdfOpsCheckOutputStem("pdf_write_page_images", stem, path);
		string key = StringUtil::Lower(stem);
		auto it = claimed.find(key);
		if (it != claimed.end()) {
			throw InvalidInputException(
			    "pdf_write_page_images: output collision: inputs '%s' and '%s' both map to stem '%s'", it->second, path,
			    key);
		}
		claimed[key] = path;
	}
}

static void PdfWriteBytesToFile(const string &path, const string &bytes, const char *fn_name) {
	AtomicPdfOutput staged(path);
	std::ofstream of(staged.TempPath(), std::ios::binary | std::ios::trunc);
	if (!of) {
		throw IOException("%s: could not open '%s' for writing", fn_name, path);
	}
	of.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
	if (!of) {
		throw IOException("%s: short write to '%s'", fn_name, path);
	}
	of.close();
	if (!of)
		throw IOException("%s: failed closing '%s'", fn_name, path);
	staged.Commit();
}

static unique_ptr<FunctionData> PdfWritePageImagesBind(ClientContext &context, TableFunctionBindInput &input,
                                                       vector<LogicalType> &return_types, vector<Identifier> &names) {
	auto result = make_uniq<PdfWritePageImagesBindData>();
	const auto &src = input.inputs[0];
	if (src.type().id() == LogicalTypeId::LIST) {
		// LIST(VARCHAR) — multi-file constant list (same shape as pdf_merge inputs).
		for (auto &child : ListValue::GetChildren(src)) {
			if (child.IsNull()) {
				throw InvalidInputException("pdf_write_page_images: input list contains a NULL path");
			}
			auto resolved = ResolveFiles(context, StringValue::Get(child));
			result->files.insert(result->files.end(), resolved.begin(), resolved.end());
		}
		if (result->files.empty()) {
			throw InvalidInputException("pdf_write_page_images: input list is empty");
		}
	} else {
		result->files = ResolveFiles(context, StringValue::Get(src));
	}
	result->out_dir = StringValue::Get(input.inputs[1]);
	if (result->out_dir.empty()) {
		throw InvalidInputException("pdf_write_page_images: out_dir must not be empty");
	}
	ParseNamed(input.named_parameters, result->opt);
	PdfCheckOcrPaths(context, result->opt);
	for (auto &kv : input.named_parameters) {
		if (StringUtil::Lower(kv.first.GetIdentifierName()) == "dpi") {
			result->dpi = IntegerValue::Get(kv.second);
		}
	}
	for (auto &kv : input.named_parameters) {
		if (StringUtil::Lower(kv.first.GetIdentifierName()) == "format")
			result->format = StringUtil::Lower(StringValue::Get(kv.second));
	}
	if (result->format != "png" && result->format != "svg")
		throw BinderException("pdf_render: format must be png or svg");
	if (result->dpi < 1 || result->dpi > 2400) {
		throw InvalidInputException("pdf_write_page_images: dpi must be between 1 and 2400 (got %d)", result->dpi);
	}
	PdfWritePageImagesCheckStemCollisions(result->files);
	return_types = {LogicalType::VARCHAR, LogicalType::INTEGER, LogicalType::VARCHAR,
	                LogicalType::INTEGER, LogicalType::INTEGER, LogicalType::BIGINT};
	names = {"file", "page", "out_path", "width", "height", "bytes"};
	return std::move(result);
}

static unique_ptr<GlobalTableFunctionState> PdfWritePageImagesInit(ClientContext &, TableFunctionInitInput &) {
	return make_uniq<PdfWritePageImagesState>();
}

static void PdfWritePageImagesExecute(ClientContext &context, const PdfWritePageImagesBindData &bind,
                                      std::vector<PdfWritePageImagesRow> &rows) {
	PdfCheckAccess(context, bind.out_dir, FileType::FILE_TYPE_DIR);
	for (const auto &file : bind.files)
		PdfCheckAccess(context, file);
	auto fs = FileSystem::CreateLocal();
	// Ensure the top-level preview root exists (create, don't require the caller
	// to mkdir first — this is an export tree, not a surgical in-place write).
	if (!fs->DirectoryExists(bind.out_dir)) {
		try {
			fs->CreateDirectoriesRecursive(bind.out_dir);
		} catch (const std::exception &e) {
			throw IOException("pdf_write_page_images: could not create out_dir '%s': %s", bind.out_dir,
			                  string(e.what()));
		}
	}

	for (auto &path : bind.files) {
		string bytes;
		ReadAllBytes(context, path, bytes);
		auto doc = LoadDoc(bytes, bind.opt.password, path);
		int page_count = doc->pages();
		int first = bind.opt.first_page > 0 ? bind.opt.first_page : 1;
		int last = bind.opt.last_page < 0 ? page_count : MinValue<int>(bind.opt.last_page, page_count);
		if (first > page_count) {
			continue;
		}

		string stem = PdfOpsStem(path);
		string stem_dir = PdfWriteJoinPath(bind.out_dir, stem);
		if (!fs->DirectoryExists(stem_dir)) {
			try {
				fs->CreateDirectory(stem_dir);
			} catch (const std::exception &e) {
				throw IOException("pdf_write_page_images: could not create directory '%s': %s", stem_dir,
				                  string(e.what()));
			}
		}

		for (int p = first; p <= last; p++) {
			string png = RenderPageToPngBytes(*doc, p, bind.dpi, "pdf_write_page_images");
			string encoded = bind.format == "svg" ? PngToSvg(*doc, p, png) : png;
			string out_path = PdfWriteJoinPath(stem_dir, "p" + std::to_string(p) + "." + bind.format);
			PdfWriteBytesToFile(out_path, encoded, "pdf_render");

			PdfWritePageImagesRow row;
			row.file = path;
			row.page = p;
			row.out_path = out_path;
			row.bytes = static_cast<int64_t>(encoded.size());
			if (png.size() >= 24) {
				auto u32be = [](const char *b) -> int {
					return (static_cast<unsigned char>(b[0]) << 24) | (static_cast<unsigned char>(b[1]) << 16) |
					       (static_cast<unsigned char>(b[2]) << 8) | (static_cast<unsigned char>(b[3]));
				};
				row.width = u32be(png.data() + 16);
				row.height = u32be(png.data() + 20);
			}
			rows.push_back(std::move(row));
		}
	}
}

static void PdfWritePageImagesScan(ClientContext &context, TableFunctionInput &data_p, DataChunk &output) {
	auto &bind = data_p.bind_data->Cast<PdfWritePageImagesBindData>();
	auto &st = data_p.global_state->Cast<PdfWritePageImagesState>();
	if (!st.executed) {
		// Side effects at scan time (not bind), so EXPLAIN writes nothing.
		PdfWritePageImagesExecute(context, bind, st.rows);
		st.executed = true;
	}
	idx_t count = 0;
	while (count < STANDARD_VECTOR_SIZE && st.emit_idx < st.rows.size()) {
		auto &row = st.rows[st.emit_idx];
		OutString(output.data[0], count, row.file);
		OutInt32(output.data[1], count, row.page);
		OutString(output.data[2], count, row.out_path);
		OutInt32(output.data[3], count, row.width);
		OutInt32(output.data[4], count, row.height);
		OutInt64(output.data[5], count, row.bytes);
		st.emit_idx++;
		count++;
	}
	output.SetChildCardinality(count);
}

//---- pdf_qpdf_info --------------------------------------------------------
struct PdfQpdfInfoBindData : public TableFunctionData {
	vector<string> files;
	string password;
};

struct PdfQpdfInfoState : public GlobalTableFunctionState {
	idx_t idx = 0;
	idx_t MaxThreads() const override {
		return 1;
	}
};

static unique_ptr<FunctionData> PdfQpdfInfoBind(ClientContext &context, TableFunctionBindInput &input,
                                                vector<LogicalType> &return_types, vector<Identifier> &names) {
	auto result = make_uniq<PdfQpdfInfoBindData>();
	result->files = ResolveFiles(context, StringValue::Get(input.inputs[0]));
	for (auto &kv : input.named_parameters) {
		if (StringUtil::Lower(kv.first.GetIdentifierName()) == "password") {
			result->password = StringValue::Get(kv.second);
		}
	}
	return_types = {LogicalType::VARCHAR, LogicalType::BOOLEAN, LogicalType::BOOLEAN, LogicalType::INTEGER,
	                LogicalType::BIGINT,  LogicalType::BIGINT,  LogicalType::BIGINT,  LogicalType::BIGINT,
	                LogicalType::BIGINT,  LogicalType::BOOLEAN, LogicalType::INTEGER, LogicalType::INTEGER,
	                LogicalType::INTEGER, LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR,
	                LogicalType::BOOLEAN, LogicalType::BOOLEAN, LogicalType::BOOLEAN, LogicalType::BOOLEAN,
	                LogicalType::BOOLEAN, LogicalType::BOOLEAN, LogicalType::BOOLEAN, LogicalType::BOOLEAN,
	                LogicalType::BOOLEAN, LogicalType::BOOLEAN, LogicalType::BOOLEAN, LogicalType::BIGINT};
	names = {"file",
	         "is_linearized",
	         "linearized_ok",
	         "page_count",
	         "object_count",
	         "xref_total",
	         "xref_free",
	         "xref_uncompressed",
	         "xref_compressed",
	         "is_encrypted",
	         "enc_R",
	         "enc_P",
	         "enc_V",
	         "stream_method",
	         "string_method",
	         "file_method",
	         "owner_password_matched",
	         "user_password_matched",
	         "allow_accessibility",
	         "allow_extract",
	         "allow_print_low",
	         "allow_print_high",
	         "allow_modify_assembly",
	         "allow_modify_form",
	         "allow_modify_annotation",
	         "allow_modify_other",
	         "allow_modify_all",
	         "warning_count"};
	return std::move(result);
}

static unique_ptr<GlobalTableFunctionState> PdfQpdfInfoInit(ClientContext &, TableFunctionInitInput &) {
	return make_uniq<PdfQpdfInfoState>();
}

static void PdfQpdfInfoScan(ClientContext &context, TableFunctionInput &data_p, DataChunk &output) {
	auto &bind = data_p.bind_data->Cast<PdfQpdfInfoBindData>();
	auto &st = data_p.global_state->Cast<PdfQpdfInfoState>();
	idx_t count = 0;
	while (count < STANDARD_VECTOR_SIZE && st.idx < bind.files.size()) {
		auto &path = bind.files[st.idx];
		string bytes;
		ReadPdfInput(context, "pdf_qpdf_info", path, bytes);
		pdf_qpdf::DocumentStats s;
		try {
			s = pdf_qpdf::InspectDocument(bytes, bind.password);
		} catch (const std::exception &e) {
			throw IOException("pdf_qpdf_info: %s", string(e.what()));
		}
		int c = 0;
		OutString(output.data[c++], count, path);
		OutBool(output.data[c++], count, s.is_linearized);
		OutBool(output.data[c++], count, s.linearized_ok);
		OutInt32(output.data[c++], count, s.page_count);
		OutInt64(output.data[c++], count, s.object_count);
		OutInt64(output.data[c++], count, s.xref_total);
		OutInt64(output.data[c++], count, s.xref_free);
		OutInt64(output.data[c++], count, s.xref_uncompressed);
		OutInt64(output.data[c++], count, s.xref_compressed);
		OutBool(output.data[c++], count, s.is_encrypted);
		OutInt32(output.data[c++], count, s.enc_R);
		OutInt32(output.data[c++], count, s.enc_P);
		OutInt32(output.data[c++], count, s.enc_V);
		OutString(output.data[c++], count, s.stream_method);
		OutString(output.data[c++], count, s.string_method);
		OutString(output.data[c++], count, s.file_method);
		OutBool(output.data[c++], count, s.owner_password_matched);
		OutBool(output.data[c++], count, s.user_password_matched);
		OutBool(output.data[c++], count, s.allow_accessibility);
		OutBool(output.data[c++], count, s.allow_extract);
		OutBool(output.data[c++], count, s.allow_print_low);
		OutBool(output.data[c++], count, s.allow_print_high);
		OutBool(output.data[c++], count, s.allow_modify_assembly);
		OutBool(output.data[c++], count, s.allow_modify_form);
		OutBool(output.data[c++], count, s.allow_modify_annotation);
		OutBool(output.data[c++], count, s.allow_modify_other);
		OutBool(output.data[c++], count, s.allow_modify_all);
		OutInt64(output.data[c++], count, s.warning_count);
		st.idx++;
		count++;
	}
	output.SetChildCardinality(count);
}

//---- pdf_json (scalar) ----------------------------------------------------

//---- pdf_repair (scalar) --------------------------------------------------

// DuckDB 2.0 turns an exception from a scalar that is not marked fallible into an INTERNAL
// error. Every pdf scalar reads a path or blob that can be bad, so all of them are fallible.
// DuckDB owns file discovery, open-ahead, source scheduling, projection mapping
// and scan teardown. The document libraries below only decode one ready file.
struct PdfNativeFunctionInfo : public TableFunctionInfo {
	TableFunction decode;
	std::function<unique_ptr<FunctionData>(const FunctionData &, const string &)> clone_bind;
	std::function<vector<string>(const FunctionData &)> files;
	std::function<unique_ptr<LocalTableFunctionState>()> new_local;
	explicit PdfNativeFunctionInfo(TableFunction decode) : decode(std::move(decode)) {
	}
};

struct PdfNativeBindData : public TableFunctionData {
	const PdfNativeFunctionInfo &info;
	unique_ptr<FunctionData> decode_bind;
	vector<LogicalType> types;
	vector<Identifier> names;
	PdfNativeBindData(const PdfNativeFunctionInfo &info, unique_ptr<FunctionData> bind, vector<LogicalType> types,
	                  vector<Identifier> names)
	    : info(info), decode_bind(std::move(bind)), types(std::move(types)), names(std::move(names)) {
	}
	unique_ptr<FunctionData> Copy() const override {
		return make_uniq<PdfNativeBindData>(info, info.clone_bind(*decode_bind, string()), types, names);
	}
};

struct PdfNativeLocalState : public LocalTableFunctionState {
	shared_ptr<BaseFileReader> reader;
	unique_ptr<LocalTableFunctionState> decode_local;
	DataChunk chunk;
};

class PdfNativeFileReader : public BaseFileReader {
public:
	PdfNativeFileReader(ClientContext &context, const OpenFileInfo &file, const PdfNativeBindData &bind)
	    : BaseFileReader(file), bind(bind), decode_bind(bind.info.clone_bind(*bind.decode_bind, file.path)),
	      scan_limit(bind.info.new_local ? MaxValue<idx_t>(1, TaskScheduler::GetScheduler(context).NumberOfThreads())
	                                     : 1) {
		columns = MultiFileColumnDefinition::ColumnsFromNamesAndTypes(bind.names, bind.types);
		input.context = &context;
		input.path = file.path;
		try {
			auto &fs = FileSystem::GetFileSystem(context);
			handle = fs.OpenFile(file.path, FileFlags::FILE_FLAGS_READ);
			file_size = fs.GetFileSize(*handle);
		} catch (...) {
			// Extraction keeps its existing strict/ignore_errors policy.
			input.error = std::current_exception();
			// Do not begin another blocking filesystem request after the caller's
			// native deadline or interruption has already ended the query.
			context.BlockingInterruptCheck();
			// qpdf readers distinguish a missing file from another open failure.
			// Resolve that on the open-ahead task too, never with a second HEAD
			// request on the CPU decoding thread after the file is ready.
			try {
				input.file_exists = FileSystem::GetFileSystem(context).FileExists(file.path);
			} catch (...) {
				// Preserve the original open error when even existence cannot be checked.
			}
		}
	}
	AsyncResult ScheduleIO(ClientContext &context, GlobalTableFunctionState &, LocalTableFunctionState &) override {
		vector<unique_ptr<AsyncTask>> tasks;
		auto self = shared_from_this();
		const auto charge = io_scheduled.exchange(true) ? 0 : MaxValue<int64_t>(0, file_size);
		tasks.push_back(make_uniq<CallbackAsyncTask>(
		    [self, &context]() { self->Cast<PdfNativeFileReader>().LoadInput(context); }, charge));
		return AsyncResult::FromTasks(std::move(tasks), TaskSchedulerType::ASYNC);
	}
	bool TryInitializeScan(ClientContext &, GlobalTableFunctionState &, LocalTableFunctionState &local_p) override {
		if (done) {
			return false;
		}
		// A scan state drains pages in chunks. Admit at most one state per CPU
		// worker, rather than manufacturing read-ahead jobs until decoding ends.
		if (claimed.fetch_add(1) >= scan_limit) {
			return false;
		}
		auto &local = local_p.Cast<PdfNativeLocalState>();
		if (local.reader.get() != this) {
			local.decode_local.reset();
			local.chunk.Destroy();
			local.reader = shared_from_this();
			if (bind.info.new_local) {
				local.decode_local = bind.info.new_local();
			}
		}
		return true;
	}
	AsyncResult Scan(ClientContext &context, GlobalTableFunctionState &, LocalTableFunctionState &local_p,
	                 DataChunk &output) override {
		context.BlockingInterruptCheck();
		auto &local = local_p.Cast<PdfNativeLocalState>();
		// The synchronous path (async_threads=0 or read_ahead_depth=0) uses the
		// same read operation. Read-ahead has already completed it before Scan.
		LoadInput(context);
		ScopedPdfNativeInput ready_input(input);
		vector<idx_t> selected;
		for (idx_t i = 0; i < column_ids.size(); i++) {
			selected.push_back(column_ids[MultiFileLocalIndex(i)].GetId());
		}
		{
			std::lock_guard<std::mutex> guard(init_mutex);
			if (!decode_global) {
				vector<column_t> decode_columns;
				if (bind.info.decode.projection_pushdown) {
					decode_columns.assign(selected.begin(), selected.end());
				} else {
					for (idx_t i = 0; i < bind.types.size(); i++) {
						decode_columns.push_back(i);
					}
				}
				vector<idx_t> no_projection;
				TableFunctionInitInput init(decode_bind.get(), std::move(decode_columns), no_projection, nullptr);
				decode_global = bind.info.decode.init_global ? bind.info.decode.init_global(context, init)
				                                             : make_uniq<GlobalTableFunctionState>();
			}
		}
		if (local.chunk.ColumnCount() == 0) {
			vector<LogicalType> types;
			if (bind.info.decode.projection_pushdown) {
				for (auto id : selected) {
					types.push_back(bind.types[id]);
				}
			} else {
				types = bind.types;
			}
			local.chunk.Initialize(context, types);
		}
		local.chunk.Reset();
		TableFunctionInput decode(decode_bind.get(), local.decode_local.get(), decode_global.get());
		bind.info.decode.function(context, decode, local.chunk);
		if (bind.info.decode.projection_pushdown) {
			output.Reference(local.chunk);
		} else {
			output.ReferenceColumns(local.chunk, selected);
		}
		if (output.size() == 0) {
			done = true;
		}
		return AsyncResult::FromChunk(output);
	}
	string GetReaderType() const override {
		return "PDF";
	}

private:
	void LoadInput(ClientContext &context) {
		context.BlockingInterruptCheck();
		std::lock_guard<std::mutex> guard(input_mutex);
		if (input_loaded) {
			return;
		}
		if (!input.error) {
			try {
				if (bind.info.decode.name == "read_pdf" && file_size > NumericLimits<int32_t>::Maximum()) {
					throw IOException("read_pdf: '%s' is too large (%lld bytes; max ~2 GiB)", input.path,
					                  (long long)file_size);
				}
				ReadPdfHandleBytes(context, *handle, input.path, file_size, input.bytes);
			} catch (...) {
				input.error = std::current_exception();
			}
		}
		context.BlockingInterruptCheck();
		handle.reset();
		input_loaded = true;
	}
	const PdfNativeBindData &bind;
	unique_ptr<FunctionData> decode_bind;
	PdfNativeInput input;
	unique_ptr<FileHandle> handle;
	int64_t file_size = 0;
	std::mutex input_mutex;
	bool input_loaded = false;
	std::atomic<bool> io_scheduled {false};
	std::mutex init_mutex;
	unique_ptr<GlobalTableFunctionState> decode_global;
	const idx_t scan_limit;
	std::atomic<idx_t> claimed {0};
	std::atomic<bool> done {false};
};

class PdfNativeMultiFileInfo : public MultiFileReaderInterface {
public:
	PdfNativeMultiFileInfo(const PdfNativeFunctionInfo &info, unique_ptr<FunctionData> bind, vector<LogicalType> types,
	                       vector<Identifier> names)
	    : info(info), decode_bind(std::move(bind)), types(std::move(types)), names(std::move(names)) {
	}
	static unique_ptr<MultiFileReaderInterface> CreateInterface(ClientContext &) {
		throw InternalException("PDF multi-file binding requires its extraction descriptor");
	}
	unique_ptr<MultiFileReaderInterface> Copy() override {
		return make_uniq<PdfNativeMultiFileInfo>(info, nullptr, types, names);
	}
	unique_ptr<BaseFileReaderOptions> InitializeOptions(ClientContext &, optional_ptr<TableFunctionInfo>) override {
		return make_uniq<BaseFileReaderOptions>();
	}
	bool ParseCopyOption(ClientContext &, const Identifier &, const vector<Value> &, BaseFileReaderOptions &,
	                     vector<Identifier> &, vector<LogicalType> &) override {
		return false;
	}
	bool ParseOption(ClientContext &, const Identifier &, const Value &, MultiFileOptions &,
	                 BaseFileReaderOptions &) override {
		return true;
	}
	unique_ptr<TableFunctionData> InitializeBindData(MultiFileBindData &, unique_ptr<BaseFileReaderOptions>) override {
		return make_uniq<PdfNativeBindData>(info, std::move(decode_bind), types, names);
	}
	void BindReader(ClientContext &, vector<LogicalType> &return_types, vector<Identifier> &return_names,
	                MultiFileBindData &) override {
		return_types = types;
		return_names = names;
	}
	optional_idx MaxThreads(ClientContext &context, const MultiFileBindData &, const MultiFileGlobalState &,
	                        FileExpandResult) override {
		return TaskScheduler::GetScheduler(context).NumberOfThreads();
	}
	unique_ptr<GlobalTableFunctionState> InitializeGlobalState(ClientContext &, MultiFileBindData &,
	                                                           MultiFileGlobalState &) override {
		return make_uniq<GlobalTableFunctionState>();
	}
	unique_ptr<LocalTableFunctionState> InitializeLocalState(ClientContext &, GlobalTableFunctionState &) override {
		return make_uniq<PdfNativeLocalState>();
	}
	bool SupportsReadAhead(const MultiFileBindData &) const override {
		return true;
	}
	shared_ptr<BaseFileReader> CreateReader(ClientContext &context, GlobalTableFunctionState &, BaseUnionData &file,
	                                        const MultiFileBindData &bind) override {
		return make_shared_ptr<PdfNativeFileReader>(context, file.file, bind.bind_data->Cast<PdfNativeBindData>());
	}
	shared_ptr<BaseFileReader> CreateReader(ClientContext &context, GlobalTableFunctionState &,
	                                        const OpenFileInfo &file, idx_t, const MultiFileBindData &bind) override {
		return make_shared_ptr<PdfNativeFileReader>(context, file, bind.bind_data->Cast<PdfNativeBindData>());
	}

private:
	const PdfNativeFunctionInfo &info;
	unique_ptr<FunctionData> decode_bind;
	vector<LogicalType> types;
	vector<Identifier> names;
};

template <class BIND_DATA>
static TableFunction NativePdfReader(TableFunction decode,
                                     std::function<unique_ptr<LocalTableFunctionState>()> new_local = nullptr) {
	auto info = make_shared_ptr<PdfNativeFunctionInfo>(std::move(decode));
	info->new_local = std::move(new_local);
	info->clone_bind = [](const FunctionData &source, const string &path) -> unique_ptr<FunctionData> {
		auto copy = make_uniq<BIND_DATA>(source.Cast<BIND_DATA>());
		if (!path.empty()) {
			copy->files = {path};
		}
		return std::move(copy);
	};
	info->files = [](const FunctionData &source) {
		return source.Cast<BIND_DATA>().files;
	};
	MultiFileFunction<PdfNativeMultiFileInfo> native(info->decode.name,
	                                                 MultiFileReader::MultiFileParameters::ALLOW_EMPTY_ONLY);
	native.GetSignature() = info->decode.GetSignature();
	native.function_info = info;
	native.bind = [](ClientContext &context, TableFunctionBindInput &input, vector<LogicalType> &types,
	                 vector<Identifier> &names) -> unique_ptr<FunctionData> {
		auto &info = input.info->Cast<PdfNativeFunctionInfo>();
		auto decode_bind = info.decode.bind(context, input, types, names);
		vector<OpenFileInfo> paths;
		for (auto &path : info.files(*decode_bind)) {
			paths.emplace_back(path);
		}
		auto multi_file_interface = make_uniq<PdfNativeMultiFileInfo>(info, std::move(decode_bind), types, names);
		MultiFileOptions options;
		options.auto_detect_hive_partitioning = false;
		return MultiFileFunction<PdfNativeMultiFileInfo>::MultiFileBindInternal(
		    context, MultiFileReader::Create(input.table_function),
		    make_shared_ptr<SimpleMultiFileList>(std::move(paths)), types, names, std::move(options),
		    make_uniq<BaseFileReaderOptions>(), std::move(multi_file_interface));
	};
	return native;
}

#include "pdf_family_tables.hpp"

struct PdfLoader {
	ExtensionLoader &loader;

	void RegisterFunction(ScalarFunction function) {
		if (function.GetSignature().GetParameterCount() > 0 &&
		    function.GetSignature().GetParameter(0).GetType() == LogicalType::VARCHAR &&
		    function.name.GetIdentifierName().compare(0, 7, "pdf_to_") == 0) {
			function.SetStability(FunctionStability::CONSISTENT_WITHIN_QUERY);
		}
		function.SetFallible();
		CreateScalarFunctionInfo info(std::move(function));
		info.functions.ApplyToFunctions([&](ScalarFunction &overload) { AddPdfFunctionDocs(overload, info); });
		loader.RegisterFunction(std::move(info));
	}
	void RegisterFunction(ScalarFunctionSet functions) {
		const bool path_converter = functions.name.GetIdentifierName().compare(0, 7, "pdf_to_") == 0;
		functions.ApplyToFunctions([path_converter](ScalarFunction &function) {
			if (path_converter && function.GetSignature().GetParameterCount() > 0 &&
			    function.GetSignature().GetParameter(0).GetType() == LogicalType::VARCHAR) {
				function.SetStability(FunctionStability::CONSISTENT_WITHIN_QUERY);
			}
		});
		functions.SetFallible();
		CreateScalarFunctionInfo info(std::move(functions));
		info.functions.ApplyToFunctions([&](ScalarFunction &overload) { AddPdfFunctionDocs(overload, info); });
		loader.RegisterFunction(std::move(info));
	}
	void RegisterFunction(TableFunction function) {
		CreateTableFunctionInfo info(std::move(function));
		info.functions.ApplyToFunctions([&](TableFunction &overload) { AddPdfFunctionDocs(overload, info); });
		loader.RegisterFunction(std::move(info));
	}
	void RegisterFunction(TableFunctionSet functions) {
		CreateTableFunctionInfo info(std::move(functions));
		info.functions.ApplyToFunctions([&](TableFunction &overload) { AddPdfFunctionDocs(overload, info); });
		loader.RegisterFunction(std::move(info));
	}
	template <class FUNCTION>
	void RegisterFunction(FUNCTION function) {
		loader.RegisterFunction(std::move(function));
	}
};

#include "pdf_family_scalars.hpp"

static void LoadInternal(ExtensionLoader &extension_loader) {
	extension_loader.SetDescription("PDF text, layout, OCR, inspection, rendering and document operations.");
	PdfLoader loader {extension_loader};
	PdfTableFamily readers("read_pdf", "grain", "page");
	PdfTableFamily census("pdf_info", "detail", "basic");
	PdfTableFamily objects("pdf_objects", "kind", "");
	PdfTableFamily render("pdf_render", "", "memory");
	PdfTableFamily split("pdf_split", "mode", "page");
	// Scalar PDF writers have observable filesystem side effects. Mark them
	// volatile so constant expressions are executed instead of being folded.
	auto register_volatile_scalar = [&loader](ScalarFunction function) {
		function.SetVolatile();
		loader.RegisterFunction(std::move(function));
	};
	auto mark_volatile_scalars = [](ScalarFunctionSet &functions) {
		functions.ApplyToFunctions([](ScalarFunction &function) { function.SetVolatile(); });
	};

	TableFunction read_pdf("read_pdf", {LogicalType::VARCHAR}, ReadPdfScan, ReadPdfBind, ReadPdfInitGlobal,
	                       ReadPdfInitLocal);
	read_pdf.projection_pushdown = true;
	AddCommonNamedParams(read_pdf);
	// layout is registered per function rather than in AddCommonNamedParams, so a
	// reader that works off word geometry does not advertise a knob it ignores
	// (the same reason ignore_errors is registered here and not there).
	AddNamedParameter(read_pdf, "layout", LogicalType::VARCHAR);
	// Registered individually (not in AddCommonNamedParams) so it is only
	// advertised on functions that actually implement the skip behavior.
	AddNamedParameter(read_pdf, "ignore_errors", LogicalType::BOOLEAN);
	readers.Add("page", NativePdfReader<ReadPdfBindData>(read_pdf, []() -> unique_ptr<LocalTableFunctionState> {
		            return make_uniq<ReadPdfLocalState>();
	            }));

	// inspection suite — read-only, serial per file, password is the only knob
	TableFunction pdf_info("pdf_info", {LogicalType::VARCHAR}, PdfInfoScan, PdfInfoBind, PdfInfoInit);
	pdf_info.projection_pushdown = true;
	AddNamedParameter(pdf_info, "password", LogicalType::VARCHAR);
	AddNamedParameter(pdf_info, "ignore_errors", LogicalType::BOOLEAN);
	census.Add("basic", NativePdfReader<PdfInspectBindData>(pdf_info));

	TableFunction pdf_outline("pdf_outline", {LogicalType::VARCHAR}, PdfOutlineScan, PdfOutlineBind, PdfOutlineInit);
	AddNamedParameter(pdf_outline, "password", LogicalType::VARCHAR);
	AddNamedParameter(pdf_outline, "ignore_errors", LogicalType::BOOLEAN);
	objects.Add("outline", NativePdfReader<PdfInspectBindData>(pdf_outline));

	TableFunction pdf_structure("pdf_structure", {LogicalType::VARCHAR}, PdfStructureScan, PdfStructureBind,
	                            PdfStructureInit);
	AddNamedParameter(pdf_structure, "password", LogicalType::VARCHAR);
	AddNamedParameter(pdf_structure, "first_page", LogicalType::INTEGER);
	AddNamedParameter(pdf_structure, "last_page", LogicalType::INTEGER);
	AddNamedParameter(pdf_structure, "ignore_errors", LogicalType::BOOLEAN);
	objects.Add("structure", NativePdfReader<PdfInspectBindData>(pdf_structure));

	TableFunction pdf_attachments("pdf_attachments", {LogicalType::VARCHAR}, PdfAttachmentsScan, PdfAttachmentsBind,
	                              PdfAttachmentsInit);
	AddNamedParameter(pdf_attachments, "password", LogicalType::VARCHAR);
	objects.Add("attachments", NativePdfReader<PdfInspectBindData>(pdf_attachments));

	// Forensic incremental-update revisions (byte-level startxref / /Prev walk)
	TableFunction pdf_revisions("pdf_revisions", {LogicalType::VARCHAR}, PdfRevisionsScan, PdfRevisionsBind,
	                            PdfRevisionsInit);
	AddNamedParameter(pdf_revisions, "password", LogicalType::VARCHAR);
	objects.Add("revisions", NativePdfReader<PdfInspectBindData>(pdf_revisions));

	TableFunction read_pdf_words("read_pdf_words", {LogicalType::VARCHAR}, ReadPdfWordsScan, ReadPdfWordsBind,
	                             ReadPdfWordsInit);
	AddCommonNamedParams(read_pdf_words);
	loader.RegisterFunction(NativePdfReader<ReadPdfWordsBindData>(read_pdf_words));

	TableFunction read_pdf_lines("read_pdf_lines", {LogicalType::VARCHAR}, ReadPdfLinesScan, ReadPdfLinesBind,
	                             ReadPdfLinesInit);
	AddCommonNamedParams(read_pdf_lines);
	AddNamedParameter(read_pdf_lines, "layout", LogicalType::VARCHAR);
	readers.Add("line", NativePdfReader<ReadPdfLinesBindData>(read_pdf_lines));

	// read_pdf_elements uses the same OCR/native word source and options as
	// read_pdf_words; layout-specific knobs are intentionally not advertised.
	TableFunction read_pdf_elements("read_pdf_elements", {LogicalType::VARCHAR}, ReadPdfElementsScan,
	                                ReadPdfElementsBind, ReadPdfElementsInit);
	AddOcrNamedParams(read_pdf_elements);
	readers.Add("element", NativePdfReader<ReadPdfElementsBindData>(read_pdf_elements));
	// Deprecated spelling retained for downstream readers during migration.
	// Both registrations use the same native binder, scan and scheduling callbacks.
	loader.RegisterFunction(NativePdfReader<ReadPdfElementsBindData>(read_pdf_elements));

	// pdf_chunks packs the element grain into retrieval-ready chunks; it
	// honors the same file handling + page-range/password params as
	// read_pdf_elements plus its own chunk_size / overlap knobs.
	TableFunction pdf_chunks("pdf_chunks", {LogicalType::VARCHAR}, PdfChunksScan, PdfChunksBind, PdfChunksInit);
	AddOcrNamedParams(pdf_chunks);
	AddNamedParameter(pdf_chunks, "chunk_size", LogicalType::INTEGER);
	AddNamedParameter(pdf_chunks, "overlap", LogicalType::INTEGER);
	readers.Add("chunk", NativePdfReader<PdfChunksBindData>(pdf_chunks));

	TableFunction read_pdf_tables("read_pdf_tables", {LogicalType::VARCHAR}, ReadPdfTablesScan, ReadPdfTablesBind,
	                              ReadPdfTablesInit);
	AddCommonNamedParams(read_pdf_tables);
	AddNamedParameter(read_pdf_tables, "force", LogicalType::BOOLEAN);
	readers.Add("table", NativePdfReader<ReadPdfTablesBindData>(read_pdf_tables));

	// Low-level engine surfaces (version / single-page PNG / image OCR).
	loader.RegisterFunction(ScalarFunction("poppler_version", {}, LogicalType::VARCHAR, PopplerVersionFun));
	// tesseract_ocr positional overloads (scalar has no named-param map):
	// blob [, lang [, psm [, oem [, tessdata_dir [, preprocess [, vars [, config]]]]]]]
	const auto map_vv = LogicalType::MAP(LogicalType::VARCHAR, LogicalType::VARCHAR);
	// Named-param image OCR (scalars cannot take named maps). format=text|hocr|tsv.
	TableFunction ocr_image("ocr_image", {LogicalType::BLOB}, OcrImageScan, OcrImageBind, OcrImageInit);
	AddNamedParameter(ocr_image, "language", LogicalType::VARCHAR);
	AddNamedParameter(ocr_image, "lang", LogicalType::VARCHAR);
	AddNamedParameter(ocr_image, "ocr_language", LogicalType::VARCHAR);
	AddNamedParameter(ocr_image, "psm", LogicalType::INTEGER);
	AddNamedParameter(ocr_image, "ocr_psm", LogicalType::INTEGER);
	AddNamedParameter(ocr_image, "oem", LogicalType::INTEGER);
	AddNamedParameter(ocr_image, "ocr_oem", LogicalType::INTEGER);
	AddNamedParameter(ocr_image, "tessdata_dir", LogicalType::VARCHAR);
	AddNamedParameter(ocr_image, "preprocess", LogicalType::BOOLEAN);
	AddNamedParameter(ocr_image, "ocr_preprocess", LogicalType::BOOLEAN);
	AddNamedParameter(ocr_image, "dpi", LogicalType::INTEGER);
	AddNamedParameter(ocr_image, "ocr_dpi", LogicalType::INTEGER);
	AddNamedParameter(ocr_image, "ocr_smooth", LogicalType::DOUBLE);
	AddNamedParameter(ocr_image, "vars", map_vv);
	AddNamedParameter(ocr_image, "ocr_vars", map_vv);
	AddNamedParameter(ocr_image, "config", LogicalType::VARCHAR);
	AddNamedParameter(ocr_image, "ocr_config", LogicalType::VARCHAR);
	AddNamedParameter(ocr_image, "format", LogicalType::VARCHAR);
	AddNamedParameter(ocr_image, "backend", LogicalType::VARCHAR);
	AddNamedParameter(ocr_image, "ocr_backend", LogicalType::VARCHAR);
	loader.RegisterFunction(ocr_image);

	ScalarFunctionSet to_pdf_set("to_pdf");
	to_pdf_set.AddFunction(ScalarFunction({LogicalType::VARCHAR}, LogicalType::VARCHAR, ToPdfFun));
	to_pdf_set.AddFunction(
	    ScalarFunction({LogicalType::VARCHAR, LogicalType::VARCHAR}, LogicalType::VARCHAR, ToPdfOutFun));
	mark_volatile_scalars(to_pdf_set);
	loader.RegisterFunction(to_pdf_set);

	ScalarFunctionSet write_pdf_set("write_pdf");
	write_pdf_set.AddFunction(ScalarFunction({LogicalType::VARCHAR}, LogicalType::VARCHAR, WritePdfFun));
	write_pdf_set.AddFunction(
	    ScalarFunction({LogicalType::VARCHAR, LogicalType::VARCHAR}, LogicalType::VARCHAR, WritePdfOutFun));
	mark_volatile_scalars(write_pdf_set);
	loader.RegisterFunction(write_pdf_set);

	// document-level qpdf operations
	register_volatile_scalar(ScalarFunction("pdf_merge",
	                                        {LogicalType::LIST(LogicalType::VARCHAR), LogicalType::VARCHAR},
	                                        LogicalType::VARCHAR, PdfMergeFun));

	TableFunction pdf_split("pdf_split", {LogicalType::VARCHAR, LogicalType::VARCHAR}, PdfSplitScan, PdfSplitBind,
	                        PdfSplitInit);
	split.Add("page", pdf_split);

	TableFunction pdf_split_blank("pdf_split_blank", {LogicalType::VARCHAR, LogicalType::VARCHAR}, PdfSplitBlankScan,
	                              PdfSplitBlankBind, PdfSplitBlankInit);
	AddNamedParameter(pdf_split_blank, "blank_threshold", LogicalType::DOUBLE);
	split.Add("blank", pdf_split_blank);

	TableFunction pdf_form_fields("pdf_form_fields", {LogicalType::VARCHAR}, PdfFormFieldsScan, PdfFormFieldsBind,
	                              PdfQpdfRowsInit);
	objects.Add("form_fields", NativePdfReader<PdfQpdfRowsBindData>(pdf_form_fields));

	TableFunction pdf_annotations("pdf_annotations", {LogicalType::VARCHAR}, PdfAnnotationsScan, PdfAnnotationsBind,
	                              PdfQpdfRowsInit);
	objects.Add("annotations", NativePdfReader<PdfQpdfRowsBindData>(pdf_annotations));

	// pdf_signatures: detect + verify existing digital signatures (no signing).
	TableFunction pdf_signatures("pdf_signatures", {LogicalType::VARCHAR}, PdfSignaturesScan, PdfSignaturesBind,
	                             PdfQpdfRowsInit);
	AddNamedParameter(pdf_signatures, "password", LogicalType::VARCHAR);
	objects.Add("signatures", NativePdfReader<PdfSignaturesBindData>(pdf_signatures));

	// pdf_images: extract embedded raster image XObjects (stored JPEG/bitmap).
	TableFunction pdf_images("pdf_images", {LogicalType::VARCHAR}, PdfImagesScan, PdfImagesBind, PdfQpdfRowsInit);
	AddNamedParameter(pdf_images, "password", LogicalType::VARCHAR);
	objects.Add("images", NativePdfReader<PdfImagesBindData>(pdf_images));

	// pdf_sign: create an adbe.pkcs7.detached CMS signature (inverse of
	// pdf_signatures). Single-row table function so it can carry named options.
	TableFunction pdf_sign("pdf_sign",
	                       {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR},
	                       PdfSignScan, PdfSignBind, PdfQpdfRowsInit);
	AddNamedParameter(pdf_sign, "key_password", LogicalType::VARCHAR);
	AddNamedParameter(pdf_sign, "reason", LogicalType::VARCHAR);
	AddNamedParameter(pdf_sign, "location", LogicalType::VARCHAR);
	AddNamedParameter(pdf_sign, "signer_name", LogicalType::VARCHAR);
	AddNamedParameter(pdf_sign, "field_name", LogicalType::VARCHAR);
	AddNamedParameter(pdf_sign, "password", LogicalType::VARCHAR);
	loader.RegisterFunction(pdf_sign);

	// pdf_redact: classic table function (bind-time constant args + named dpi/password).
	// pdf_redact_lateral: pure in-out for column-ref / dependent-join rows
	// (read_lines / read_lines_lateral two-name pattern). Side effects at
	// scan / in-out execute time.
	auto redact_struct = LogicalType::STRUCT({{"page", LogicalType::INTEGER},
	                                          {"x", LogicalType::DOUBLE},
	                                          {"y", LogicalType::DOUBLE},
	                                          {"w", LogicalType::DOUBLE},
	                                          {"h", LogicalType::DOUBLE}});
	TableFunction pdf_redact("pdf_redact",
	                         {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::LIST(redact_struct)},
	                         PdfRedactScan, PdfRedactBind, PdfRedactInit);
	AddNamedParameter(pdf_redact, "dpi", LogicalType::INTEGER);
	AddNamedParameter(pdf_redact, "password", LogicalType::VARCHAR);
	loader.RegisterFunction(pdf_redact);

	TableFunction pdf_redact_lateral("pdf_redact_lateral",
	                                 {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::LIST(redact_struct)},
	                                 nullptr, PdfRedactLateralBind, nullptr, PdfRedactLateralLocalInit);
	pdf_redact_lateral.in_out_function = PdfRedactLateralInOut;
	loader.RegisterFunction(pdf_redact_lateral);

	// pdf_ocr: persist Tesseract's invisible text layer, then splice it into the
	// original document so pages without OCR remain structurally untouched.
	TableFunction pdf_ocr("pdf_ocr", {LogicalType::VARCHAR, LogicalType::VARCHAR}, PdfOcrScan, PdfOcrBind, PdfOcrInit);
	AddCommonNamedParams(pdf_ocr);
	AddNamedParameter(pdf_ocr, "force", LogicalType::BOOLEAN);
	loader.RegisterFunction(pdf_ocr);

	// Comprehensive poppler / qpdf surface
	TableFunction pdf_pages_info("pdf_pages_info", {LogicalType::VARCHAR}, PdfPagesInfoScan, PdfPagesInfoBind,
	                             PdfPagesInfoInit);
	AddNamedParameter(pdf_pages_info, "password", LogicalType::VARCHAR);
	objects.Add("pages", NativePdfReader<PdfInspectBindData>(pdf_pages_info));

	TableFunction pdf_fonts("pdf_fonts", {LogicalType::VARCHAR}, PdfFontsScan, PdfFontsBind, PdfFontsInit);
	AddNamedParameter(pdf_fonts, "password", LogicalType::VARCHAR);
	objects.Add("fonts", NativePdfReader<PdfInspectBindData>(pdf_fonts));

	TableFunction pdf_destinations("pdf_destinations", {LogicalType::VARCHAR}, PdfDestinationsScan, PdfDestinationsBind,
	                               PdfDestinationsInit);
	AddNamedParameter(pdf_destinations, "password", LogicalType::VARCHAR);
	objects.Add("destinations", NativePdfReader<PdfInspectBindData>(pdf_destinations));

	TableFunction pdf_page_images("pdf_page_images", {LogicalType::VARCHAR}, PdfPageImagesScan, PdfPageImagesBind,
	                              PdfPageImagesInit);
	pdf_page_images.projection_pushdown = true;
	AddNamedParameter(pdf_page_images, "password", LogicalType::VARCHAR);
	AddNamedParameter(pdf_page_images, "dpi", LogicalType::INTEGER);
	AddNamedParameter(pdf_page_images, "first_page", LogicalType::INTEGER);
	AddNamedParameter(pdf_page_images, "last_page", LogicalType::INTEGER);
	AddNamedParameter(pdf_page_images, "format", LogicalType::VARCHAR);
	render.Add("memory", NativePdfReader<PdfPageImagesBindData>(pdf_page_images));

	// VARCHAR (path/glob) and LIST(VARCHAR) overloads — same bind/scan body.
	// (Do not brace-init mixed LogicalTypeId + LogicalType — deduction fails on C++11 CI.)

	{
		vector<LogicalType> path_types;
		path_types.emplace_back(LogicalTypeId::VARCHAR);
		path_types.push_back(LogicalType::LIST(LogicalType(LogicalTypeId::VARCHAR)));
		for (auto &path_type : path_types) {
			TableFunction pdf_write_page_images("pdf_write_page_images",
			                                    {path_type, LogicalType(LogicalTypeId::VARCHAR)},
			                                    PdfWritePageImagesScan, PdfWritePageImagesBind, PdfWritePageImagesInit);
			AddNamedParameter(pdf_write_page_images, "password", LogicalType::VARCHAR);
			AddNamedParameter(pdf_write_page_images, "dpi", LogicalType::INTEGER);
			AddNamedParameter(pdf_write_page_images, "first_page", LogicalType::INTEGER);
			AddNamedParameter(pdf_write_page_images, "last_page", LogicalType::INTEGER);
			AddNamedParameter(pdf_write_page_images, "format", LogicalType::VARCHAR);
			render.Add("write", std::move(pdf_write_page_images));
		}
	}

	TableFunction pdf_qpdf_info("pdf_qpdf_info", {LogicalType::VARCHAR}, PdfQpdfInfoScan, PdfQpdfInfoBind,
	                            PdfQpdfInfoInit);
	AddNamedParameter(pdf_qpdf_info, "password", LogicalType::VARCHAR);
	census.Add("qpdf", NativePdfReader<PdfQpdfInfoBindData>(pdf_qpdf_info));

	loader.RegisterFunction(readers.Function({LogicalType::VARCHAR}));
	loader.RegisterFunction(census.Function({LogicalType::VARCHAR}));
	loader.RegisterFunction(objects.Function({LogicalType::VARCHAR}));
	loader.RegisterFunction(split.Function({LogicalType::VARCHAR, LogicalType::VARCHAR}));
	TableFunctionSet render_set("pdf_render");
	render_set.AddFunction(render.Function({LogicalType::VARCHAR}));
	render_set.AddFunction(render.Function({LogicalType::LIST(LogicalType::VARCHAR)}));
	loader.RegisterFunction(std::move(render_set));
	RegisterPdfFamilyScalars(loader);

	// COPY TO pdf
	CopyFunction pdf_copy("pdf");
	pdf_copy.extension = "pdf";
	pdf_copy.copy_to_bind = PdfCopyBind;
	pdf_copy.copy_to_initialize_global = PdfCopyInitializeGlobal;
	pdf_copy.copy_to_initialize_local = PdfCopyInitializeLocal;
	pdf_copy.copy_to_sink = PdfCopySink;
	pdf_copy.copy_to_combine = PdfCopyCombine;
	pdf_copy.copy_to_finalize = PdfCopyFinalize;
	pdf_copy.execution_mode = PdfCopyExecutionMode;
	loader.RegisterFunction(pdf_copy);
}

void PdfExtension::Load(ExtensionLoader &loader) {
	LoadInternal(loader);
}
std::string PdfExtension::Name() {
	return "pdf";
}
std::string PdfExtension::Version() const {
#ifdef EXT_VERSION_PDF
	return EXT_VERSION_PDF;
#else
	return "";
#endif
}

} // namespace duckdb

extern "C" {

DUCKDB_CPP_EXTENSION_ENTRY(pdf, loader) {
	duckdb::LoadInternal(loader);
}
}
