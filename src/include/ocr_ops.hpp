//===--------------------------------------------------------------------===//
// ocr_ops.hpp — plain-C++ interface to Tesseract + Leptonica OCR, plus a
// pluggable "external" backend seam for SOTA engines (vision-LLM / Paddle /
// Surya) that must NOT require recompiling this extension.
//
// TRANSLATION-UNIT ISOLATION (mirrors qpdf_ops.hpp): tesseract and leptonica
// headers are heavy and historically cause platform-specific include / ODR
// friction on the community-extensions CI. ocr_ops.cpp is the ONLY translation
// unit that includes <tesseract/*> or <leptonica/*>. This header is the
// boundary: plain std types in, plain std types out — no tesseract types, no
// leptonica types, no duckdb types, no poppler types.
//
// The caller (pdf_page_ocr.cpp) owns poppler rendering under PopplerDocGuard
// and feeds the resulting ARGB32/RGB24 bitmap here. OCR never shells out to
// the tesseract CLI; everything is in-process via TessBaseAPI for the default
// backend.
//
// TessBaseAPI lifecycle: Init() is expensive (loads traineddata). Recognize*
// reuses a thread_local TessBaseAPI keyed by (language, oem, datapath)
// and Clear()s between pages — matching DuckDB's per-worker-thread
// LocalState model without exposing tesseract types across this isolation
// boundary. After Init, per-call config settings and vars are applied and
// restored after OCR, with calls serialized against other OCR workers when any
// variables are present. Init is never called unless <datapath>/<lang>.traineddata
// is verified on disk first (stops "Failed loading language" stderr at source).
//
// Backends
// --------
//   "tesseract" (default, linked): in-process TessBaseAPI + leptonica
//                                  preprocess. Built into this TU.
//   "vision" (macOS): Apple Vision VNRecognizeTextRequest, implemented in
//                     vision_ocr.mm. Text, word boxes and image BLOBs; no
//                     searchable-PDF renderer and no hocr/tsv output.
//   "external": NO shell-out. Resolves in this order:
//     1. If Options::external_plugin is non-empty, dlopen/LoadLibrary that
//        shared library and call the C ABI below (pdf_ocr_plugin_recognize).
//        This is how a Paddle/Surya/custom vision model plugs in without
//        recompiling read_pdf.
//     2. Otherwise Options::read_png, which asks a model behind ocr_endpoint.
//     3. Otherwise return an empty result (best_effort) or throw.
//
// External plugin C ABI (stable, C linkage):
//   extern "C" int pdf_ocr_plugin_recognize(
//       const unsigned char *data, int width, int height, int bytes_per_row,
//       int format,               // 0 = ARGB32, 1 = RGB24
//       const char *language,
//       char **out_text,          // malloc'd UTF-8; free with pdf_ocr_plugin_free
//       int *out_confidence);     // 0..100, or -1 if unknown
//     // return 0 on success, non-zero on failure
//   extern "C" void pdf_ocr_plugin_free(void *p);
//
// Error contract: hard failures (missing language model / missing plugin when
// best_effort is false) throw std::runtime_error with an actionable message;
// the caller wraps e.what() into duckdb::IOException. Soft/best-effort paths
// return empty results without throwing.
//===--------------------------------------------------------------------===//
#pragma once

#include <algorithm>
#include <functional>
#include <string>
#include <utility>
#include <vector>

struct Pix; // Leptonica

namespace pdf_ocr {

// Pixel layout of the buffer handed to Recognize*.
enum class ImageFormat : int {
	ARGB32 = 0, // poppler default: little-endian B,G,R,A in memory
	RGB24 = 1
};

// Which engine should Recognize* dispatch to.
// Vision is Apple's on-device recognizer (macOS only; see vision_ocr.hpp).
// Auto reads with the better one that is there, and with others what that one leaves unread.
enum class Backend : int { Tesseract = 0, External = 1, Vision = 2, Auto = 3 };

// Parse a user-facing backend name. Unknown values throw std::runtime_error
// naming the calling function (callers surface it through several entry points).
Backend BackendFromString(const std::string &name, const char *function);
const char *BackendName(Backend b);

struct Box {
	double x0 = 0, y0 = 0, x1 = 0, y1 = 0;

	// Makes it large enough for another box too.
	void Add(const Box &other) {
		*this = {std::min(x0, other.x0), std::min(y0, other.y0), std::max(x1, other.x1), std::max(y1, other.y1)};
	}
	bool HoldsMiddleOf(const Box &other) const {
		const double x = 0.5 * (other.x0 + other.x1), y = 0.5 * (other.y0 + other.y1);
		return x > x0 && x < x1 && y > y0 && y < y1;
	}
};

struct Options {
	std::string language = "eng";
	int dpi = 300;            // used for leptonica resolution + word PDF-point conversion
	double smooth = 0.0;      // Gaussian-like descreen radius in tenths of a 300-dpi pixel
	int psm = 3;              // PSM_AUTO
	int oem = 3;              // OEM_DEFAULT
	std::string tessdata_dir; // explicit model dir, or empty for auto-detect
	bool preprocess = true;   // leptonica grayscale/deskew/binarize/despeckle
	bool best_effort = false; // missing model / plugin -> empty result, don't throw
	bool again = true;        // Auto: read a page again that is not read well
	bool one_pass = false;    // Vision: no mending, for a part that is read several times anyway
	bool any_language = true; // `language` is only the default, so another one may be tried
	Backend backend = Backend::Tesseract;
	// Absolute/relative path to a shared library implementing the C ABI above.
	// Only consulted when backend == External.
	std::string external_plugin;
	// Reads a page, given as a PNG, through a model behind an HTTP endpoint (ocr_endpoint.cpp).
	// Consulted when backend == External and there is no plugin.
	std::function<std::string(const std::string &png)> read_png;
	// Renders a part of the page again, as a grey picture with up to so many dots per inch. The part is in points from
	// the top left corner. Gives the dpi it took; null when the scan has no more to show. Set by who has the page.
	std::function<Pix *(const Box &part, int &dpi)> finer;
	// The page as it was before `finer` gave a larger picture of it. What finds the script was made for 300 dpi and
	// sees none in some larger pictures.
	Pix *given = nullptr;
	// Tess SetVariable key/value pairs applied after Init (and after config).
	// Same surface as the Tesseract CLI `-c name=value` / config-file params
	// (e.g. tessedit_char_whitelist, classify_bln_numeric_mode).
	std::vector<std::pair<std::string, std::string>> vars;
	// Optional Tesseract config (tessdata config name or
	// absolute/relative file). Applied after Init, before vars.
	std::string config;
	// Output grain for RecognizeImageBlob / text path: "text" (default UTF-8),
	// "hocr" (GetHOCRText), or "tsv" (GetTSVText). Word-box path ignores this.
	std::string format = "text";
};

// Parse format name; unknown values throw std::runtime_error.
// Accepts text|utf8|plain, hocr|html, tsv|tsvtext (case-insensitive).
std::string NormalizeOutputFormat(const std::string &name);

// A run of whitespace is not text. Tesseract reports a glyph-less region as a
// word box holding a single space, and poppler reports whitespace-only text
// boxes; every "did this page yield text?" decision in the extension — native
// and OCR, page grain and word grain — asks this one predicate, so the page
// functions cannot disagree about whether a page has content.
inline bool HasGlyphs(const std::string &s) {
	return s.find_first_not_of(" \t\r\n\f\v") != std::string::npos;
}

struct TextResult {
	std::string text;
	int confidence = 0; // MeanTextConf 0..100
	// Which backend actually produced the text (or was attempted).
	Backend backend_used = Backend::Tesseract;
	// The share of the letters on the page that are in no word, 0 to 1.
	double unread = 0;
	// The share of the text that the engine was not sure of, or that only one of several readings has, 0 to 1.
	double unsure = 0;
	std::string language; // it was read in, when that is another one than was asked for
	// The Tesseract model that the page needs and that is not there, such as jpn.
	std::string missing_language;
	// Echo of the format that filled `text` (text|hocr|tsv).
	std::string format = "text";
};

// Word boxes in PDF user-space points (origin bottom-left), converted from
// tesseract pixel coordinates using dpi and image height.
struct Word {
	std::string text;
	double x0 = 0, y0 = 0, x1 = 0, y1 = 0;
	float confidence = 0;
	// Where the word stands once the scan is straight and the right way up, in the
	// same units and directions. Lines and tables are found from these boxes; the
	// ones above mark the word on the page as it was scanned. The two are equal on
	// an upright page.
	Box upright;
	// As in pdf_page::Word: how the words of a Hebrew or Arabic line are sorted.
	bool right_to_left = false;
	int turned_run = -1;
	int line = -1; // the line the engine read it in, or -1 where it does not say
};

struct WordsResult {
	std::vector<Word> words;
	int confidence = 0; // MeanTextConf 0..100 of the whole page
	Backend backend_used = Backend::Tesseract;
	// As in TextResult.
	double unread = 0, unsure = 0;
	std::string language, missing_language;
	// Clockwise degrees (0, 90, 180, 270) that set a sideways or upside-down scan
	// upright, as the engine read it. Word boxes are mapped back to the image as
	// given, so they stay in the page's frame; their `upright` boxes do not.
	int rotation = 0;
	int dpi = 0; // that the page was read at, when that is more than was asked for
	// The lines drawn on the page, such as those of a table or a form, in the frame of the
	// `upright` boxes, with no width or no height. External plugins do not give any.
	std::vector<Box> rules;
};

struct PdfResult {
	static constexpr Backend backend_used = Backend::Tesseract; // the one that writes PDF
	int words = 0;
	int confidence = 0;
	// Clockwise degrees the scan was turned before it was read. The text layer is
	// written the way up it was read, so whoever places it has to turn it back.
	int rotation = 0;
};

// Single-pass OCR of a rendered page bitmap. `bytes_per_row` is the stride.
// Confidence-based 2x-DPI retry lives in the caller (only the caller can
// re-render via poppler). Dispatches on opt.backend.
TextResult RecognizeText(const unsigned char *data, int width, int height, int bytes_per_row, ImageFormat format,
                         const Options &opt);

WordsResult RecognizeWords(const unsigned char *data, int width, int height, int bytes_per_row, ImageFormat format,
                           const Options &opt);

// Render the current page image as a text-only searchable PDF using Tesseract's
// own PDF renderer. `output_base` excludes the `.pdf` suffix.
PdfResult RenderSearchablePdf(const unsigned char *data, int width, int height, int bytes_per_row, ImageFormat format,
                              const std::string &output_base, const Options &opt);

// OCR an encoded image BLOB (PNG/JPEG/etc. that leptonica pixReadMem accepts).
// Uses the same thread_local TessBaseAPI path as RecognizeText. Throws
// std::runtime_error on undecodable input or hard OCR failure when
// best_effort is false. External backend is not supported on this entry
// (decode → SetImage is tesseract/leptonica only).
// The share of the letters of a picture that are in none of these boxes, in points from the top left corner. 0 when
// there are too few of them to tell.
double UnreadLetters(const unsigned char *data, int width, int height, int bytes_per_row, ImageFormat format, int dpi,
                     const std::vector<Box> &words);

TextResult RecognizeImageBlob(const unsigned char *data, size_t size, const Options &opt);

// Clockwise degrees that straighten the page in an encoded image, or 0 when it is straight,
// does not decode, or no lines of text show which way it leans.
double ImageTilt(const unsigned char *data, size_t size);

// The page in a photo, cut out and seen from straight above, as a PNG; empty without one. Finds
// bright paper on something darker. Throws std::runtime_error when the picture does not decode.
std::string StraightenPhoto(const unsigned char *data, size_t size);

// Whether a picture of a page can be read, before the time is spent on it.
struct ImageQuality {
	int width = 0, height = 0;
	// 0 to 1: the part of the steps between neighbouring pixels that goes away when the picture is
	// blurred (Crete and others, 2007). Blurred on purpose, 21 test pages lost most of their words
	// below 0.45, whether they were invoices, forms, faxes or photos. -1 when it is too small.
	double sharpness = -1;
	double tilt = 0; // as ImageTilt
};
// Throws std::runtime_error when the picture does not decode.
ImageQuality MeasureImage(const unsigned char *data, size_t size);

// Bundled tessdata (eng from tessdata_fast): extract to a process temp dir.
// Implemented in generated tessdata_embed.cpp. Empty string if language is not
// bundled or extract failed. HasBundledTessdata is a pure catalog check.
std::string EnsureBundledTessdataDir(const std::string &language);
bool HasBundledTessdata(const std::string &language);

} // namespace pdf_ocr
