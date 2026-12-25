//===--------------------------------------------------------------------===//
// ocr_ops.cpp — Tesseract + Leptonica implementation (no duckdb, no poppler).
//
// See ocr_ops.hpp for the isolation rationale. Keep this file free of any
// duckdb/ or poppler- includes so it can compile at whatever C++ standard
// the host needs without ODR-colliding with libduckdb_static.
//===--------------------------------------------------------------------===//
#include "ocr_ops.hpp"
#include "ocr_renderer.hpp"
#include "vision_ocr.hpp"

#include <tesseract/baseapi.h>
#include <tesseract/resultiterator.h>

#include <leptonica/allheaders.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <mutex>
#include <shared_mutex>
#include <stdexcept>
#include <string>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <fcntl.h>
#include <io.h>
#include <windows.h>
#else
#include <dlfcn.h>
#include <fcntl.h>
#include <unistd.h>
#endif

namespace pdf_ocr {
namespace {

// C ABI function pointers for an external OCR plugin (see ocr_ops.hpp).
using PluginRecognizeFn = int (*)(const unsigned char *, int, int, int, int, const char *, char **, int *);
using PluginFreeFn = void (*)(void *);

struct PluginHandle {
	void *lib = nullptr;
	PluginRecognizeFn recognize = nullptr;
	PluginFreeFn free_fn = nullptr;
	std::string path;
};

std::mutex &PluginMutex() {
	static std::mutex m;
	return m;
}

// Cached last-loaded plugin so repeated pages do not re-dlopen. Path-keyed:
// changing external_plugin reloads.
PluginHandle &CachedPlugin() {
	static PluginHandle h;
	return h;
}

void ClosePlugin(PluginHandle &h) {
	if (!h.lib) {
		return;
	}
#ifdef _WIN32
	FreeLibrary(static_cast<HMODULE>(h.lib));
#else
	dlclose(h.lib);
#endif
	h.lib = nullptr;
	h.recognize = nullptr;
	h.free_fn = nullptr;
	h.path.clear();
}

PluginHandle LoadPlugin(const std::string &path) {
	// Caller holds PluginMutex through recognition and plugin-owned cleanup.
	auto &cached = CachedPlugin();
	if (cached.lib && cached.path == path && cached.recognize) {
		return cached; // shallow copy of function pointers is fine
	}
	ClosePlugin(cached);
	if (path.empty()) {
		return cached;
	}
#ifdef _WIN32
	HMODULE lib = LoadLibraryA(path.c_str());
	if (!lib) {
		throw std::runtime_error("external OCR: could not LoadLibrary '" + path + "'");
	}
	auto recognize = reinterpret_cast<PluginRecognizeFn>(GetProcAddress(lib, "pdf_ocr_plugin_recognize"));
	auto free_fn = reinterpret_cast<PluginFreeFn>(GetProcAddress(lib, "pdf_ocr_plugin_free"));
#else
	void *lib = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
	if (!lib) {
		const char *err = dlerror();
		throw std::runtime_error(std::string("external OCR: could not dlopen '") + path +
		                         "': " + (err ? err : "unknown error"));
	}
	// Clear any prior error, then resolve symbols.
	dlerror();
	auto recognize = reinterpret_cast<PluginRecognizeFn>(dlsym(lib, "pdf_ocr_plugin_recognize"));
	const char *sym_err = dlerror();
	if (sym_err || !recognize) {
		dlclose(lib);
		throw std::runtime_error(std::string("external OCR: missing symbol "
		                                     "pdf_ocr_plugin_recognize in '") +
		                         path + "': " + (sym_err ? sym_err : "null"));
	}
	auto free_fn = reinterpret_cast<PluginFreeFn>(dlsym(lib, "pdf_ocr_plugin_free"));
	// free_fn is optional — if missing we leak plugin-allocated strings (bad)
	// but still function; require it for a clean contract.
	sym_err = dlerror();
	if (sym_err || !free_fn) {
		dlclose(lib);
		throw std::runtime_error(std::string("external OCR: missing symbol "
		                                     "pdf_ocr_plugin_free in '") +
		                         path + "': " + (sym_err ? sym_err : "null"));
	}
#endif
	if (!recognize || !free_fn) {
#ifdef _WIN32
		FreeLibrary(lib);
#else
		dlclose(lib);
#endif
		throw std::runtime_error("external OCR: plugin '" + path +
		                         "' is missing pdf_ocr_plugin_recognize / pdf_ocr_plugin_free");
	}
	cached.lib = lib;
	cached.recognize = recognize;
	cached.free_fn = free_fn;
	cached.path = path;
	return cached;
}

TextResult RecognizeExternal(const unsigned char *data, int width, int height, int bytes_per_row, ImageFormat format,
                             const Options &opt) {
	TextResult out;
	out.backend_used = Backend::External;
	if (!data || width <= 0 || height <= 0) {
		return out;
	}
	if (opt.external_plugin.empty()) {
		// No plugin, no shell: the SQL pipeline is the supported path.
		// Message is actionable — points at pdf_render + llm.
		if (opt.best_effort) {
			return out;
		}
		std::string msg = "external OCR: no plugin loaded. Either (a) pass "
		                  "ocr_plugin := '/path/to/libyour_ocr.so' implementing the "
		                  "pdf_ocr_plugin_recognize C ABI (see ocr_ops.hpp), or (b) render "
		                  "pages with pdf_render and send the PNG BLOB to a "
		                  "vision-LLM via the DuckDB llm/ai extension (SOTA path without "
		                  "recompiling the extension).";
		if (!opt.external_endpoint.empty()) {
			msg += " Note: ocr_endpoint was set but in-process HTTP is not wired "
			       "(no shell-out); use the SQL image pipeline instead.";
		}
		throw std::runtime_error(msg);
	}
	std::lock_guard<std::mutex> guard(PluginMutex());
	PluginHandle plugin = LoadPlugin(opt.external_plugin);
	char *text_ptr = nullptr;
	int conf = -1;
	int rc = plugin.recognize(data, width, height, bytes_per_row, static_cast<int>(format), opt.language.c_str(),
	                          &text_ptr, &conf);
	if (rc != 0) {
		if (text_ptr && plugin.free_fn) {
			plugin.free_fn(text_ptr);
		}
		if (opt.best_effort) {
			return out;
		}
		throw std::runtime_error("external OCR: plugin '" + opt.external_plugin + "' returned error code " +
		                         std::to_string(rc));
	}
	if (text_ptr) {
		out.text = std::string(text_ptr);
		plugin.free_fn(text_ptr);
	}
	if (conf >= 0) {
		out.confidence = conf;
	}
	return out;
}

TextResult RecognizeTesseractText(const unsigned char *data, int width, int height, int bytes_per_row,
                                  ImageFormat format, const Options &opt);

bool ModelExistsIn(const std::string &dir, const std::string &language) {
	if (dir.empty()) {
		return false;
	}
	std::string prefix = dir;
	char sep = prefix.back();
	if (sep != '/' && sep != '\\') {
		prefix += '/';
	}
	// Tesseract language expressions select separate models, e.g. eng+fra.
	// A ~name component excludes a model and need not exist on disk.
	bool selected = false;
	for (size_t start = 0; start <= language.size();) {
		auto end = language.find('+', start);
		auto model = language.substr(start, end == std::string::npos ? end : end - start);
		if (model.empty())
			return false;
		if (model[0] != '~') {
			selected = true;
			std::ifstream file((prefix + model + ".traineddata").c_str());
			if (!file.good())
				return false;
		}
		if (end == std::string::npos)
			break;
		start = end + 1;
	}
	return selected;
}

// True if <dir>/<lang>.traineddata OR <dir>/tessdata/<lang>.traineddata exists.
// Returns the directory to pass to TessBaseAPI::Init (parent of .traineddata).
std::string DirWithModel(const std::string &dir, const std::string &language) {
	if (dir.empty()) {
		return std::string();
	}
	if (ModelExistsIn(dir, language)) {
		return dir;
	}
	// TESSDATA_PREFIX is often the *parent* of tessdata/ (tesseract CLI convention).
	std::string nested = dir;
	char sep = nested.back();
	if (sep != '/' && sep != '\\') {
		nested += '/';
	}
	nested += "tessdata";
	if (ModelExistsIn(nested, language)) {
		return nested;
	}
	return std::string();
}

// Resolve the tessdata directory that contains <language>.traineddata.
// Order: explicit tessdata_dir → TESSDATA_PREFIX → standard package-manager
// install locations → bundled models extracted from this binary (eng).
// Returns empty if nothing was found.
std::string ResolveTessdataDir(const std::string &language, const std::string &explicit_dir) {
	if (!explicit_dir.empty()) {
		auto hit = DirWithModel(explicit_dir, language);
		if (!hit.empty()) {
			return hit;
		}
		// Caller forced a path — pass through so Init can emit a clear error
		// (do NOT fall through to bundled/system; explicit path is sticky).
		return explicit_dir;
	}
	const char *env = std::getenv("TESSDATA_PREFIX");
	if (env && *env) {
		auto hit = DirWithModel(env, language);
		if (!hit.empty()) {
			return hit;
		}
	}
	static const char *kCandidates[] = {
	    "/opt/homebrew/share/tessdata",
	    "/opt/homebrew/share", // parent form of TESSDATA_PREFIX
	    "/usr/local/share/tessdata",
	    "/usr/local/share",
	    "/usr/share/tessdata",
	    "/usr/share/tesseract-ocr/5/tessdata",
	    "/usr/share/tesseract-ocr/4.00/tessdata",
	    "/usr/share/tesseract-ocr/tessdata",
	    "/usr/local/share/tesseract-ocr/tessdata",
	    "C:\\Program Files\\Tesseract-OCR\\tessdata",
	    "C:\\Program Files (x86)\\Tesseract-OCR\\tessdata",
	};
	for (auto candidate : kCandidates) {
		auto hit = DirWithModel(candidate, language);
		if (!hit.empty()) {
			return hit;
		}
	}
	// Zero host install: eng.traineddata is compiled into the extension.
	// The bundled directory can satisfy combinations of bundled models too.
	auto bundled = EnsureBundledTessdataDir("eng");
	return ModelExistsIn(bundled, language) ? bundled : std::string();
}

// Convert raw poppler-style pixels into a 32bpp leptonica Pix. Returns nullptr
// on any failure so the caller can fall back to feeding tesseract the raw
// buffer.
Pix *BufferToPix(const unsigned char *base, int w, int h, int bpr, ImageFormat format) {
	if (!base || w <= 0 || h <= 0 || bpr <= 0) {
		return nullptr;
	}
	Pix *pix = pixCreate(w, h, 32);
	if (!pix) {
		return nullptr;
	}
	l_uint32 *data = pixGetData(pix);
	const int wpl = pixGetWpl(pix);
	const bool is_rgb24 = (format == ImageFormat::RGB24);
	for (int y = 0; y < h; y++) {
		const unsigned char *row = base + static_cast<size_t>(y) * static_cast<size_t>(bpr);
		l_uint32 *line = data + static_cast<size_t>(y) * static_cast<size_t>(wpl);
		for (int x = 0; x < w; x++) {
			unsigned char r, g, b;
			if (is_rgb24) {
				const unsigned char *px = row + static_cast<size_t>(x) * 3;
				r = px[0];
				g = px[1];
				b = px[2];
			} else {
				// argb32 in little-endian memory order is B,G,R,A.
				const unsigned char *px = row + static_cast<size_t>(x) * 4;
				b = px[0];
				g = px[1];
				r = px[2];
			}
			composeRGBPixel(r, g, b, &line[x]);
		}
	}
	return pix;
}

// Everything that is not ink, or next to it, becomes one even shade of paper.
// The letters keep their grey edges: Tesseract's recognizer reads grey, and a
// black-and-white picture costs it thin strokes ("Travel" becomes "Travet").
// The shade is the paper's own. Pure white would put an edge around each word,
// and Tesseract then takes some paragraphs for pictures and skips them.
static constexpr int INK_MARGIN = 5; // pixels, 2 on each side
static constexpr int SPECK_SIZE = 2; // a smaller spot is dust, at SPECK_MIN_DPI and above
static constexpr int SPECK_MIN_DPI = 300;

void ClearPaper(Pix *grey, Pix *ink, int dpi) {
	Pix *letters = dpi >= SPECK_MIN_DPI
	                   ? pixSelectBySize(ink, SPECK_SIZE, SPECK_SIZE, 8, L_SELECT_IF_EITHER, L_SELECT_IF_GTE, nullptr)
	                   : pixClone(ink);
	Pix *paper = letters ? pixDilateBrick(nullptr, letters, INK_MARGIN, INK_MARGIN) : nullptr;
	if (paper) {
		pixInvert(paper, paper);
		l_float32 shade = 0.0f;
		if (pixGetRankValueMasked(grey, paper, 0, 0, 4, 0.5f, &shade, nullptr) == 0) {
			pixSetMasked(grey, paper, static_cast<l_uint32>(shade));
		}
	}
	pixDestroy(&paper);
	pixDestroy(&letters);
}

// Clockwise degrees that straighten a slightly tilted grey scan, or 0 when it is
// straight or no lines of text show which way it leans.
double FindTilt(Pix *grey) {
	// The dots of a halftone screen line up at angles of their own; blurred, they are gone.
	Pix *soft = pixBlockconv(grey, 1, 1);
	Pix *ink = soft ? pixThresholdToBinary(soft, 130) : nullptr;
	pixDestroy(&soft);
	l_float32 angle = 0.0f;
	l_float32 conf = 0.0f;
	const bool found = ink && pixFindSkewSweepAndSearch(ink, &angle, &conf, 4, 2, 7.0f, 1.0f, 0.01f) == 0 &&
	                   conf > 0.0f && fabsf(angle) > 0.3f;
	pixDestroy(&ink);
	return found ? angle : 0.0;
}

constexpr double RADIANS = 3.14159265358979323846 / 180.0;

// Conservative OCR preprocessing pipeline. Every leptonica call is null-guarded;
// on any failure we return the best Pix produced so far (or nullptr).
//   1. grayscale
//   2. deskew (if |angle| > 0.3°), on a canvas large enough to keep the corners;
//      `straightened` receives the clockwise degrees
//   3. optional halftone smoothing
//   4. clear the paper between the letters (see ClearPaper)
Pix *PreprocessPixForOcr(Pix *pixs, int dpi, double smooth, bool deskew = true, double *straightened = nullptr) {
	if (!pixs) {
		return nullptr;
	}
	const int w = pixGetWidth(pixs);
	const int h = pixGetHeight(pixs);
	if (w < 16 || h < 16) {
		return nullptr;
	}

	Pix *pixg = nullptr;
	const int depth = pixGetDepth(pixs);
	if (depth >= 24) {
		pixg = pixConvertRGBToGray(pixs, 0.0f, 0.0f, 0.0f);
	} else if (depth == 8) {
		pixg = pixCopy(nullptr, pixs);
	} else {
		pixg = pixConvertTo8(pixs, 0);
	}
	if (!pixg) {
		return nullptr;
	}

	const double tilt = deskew ? FindTilt(pixg) : 0.0;
	if (tilt != 0.0) {
		Pix *pixr = pixRotate(pixg, static_cast<l_float32>(tilt * RADIANS), L_ROTATE_AREA_MAP, L_BRING_IN_WHITE, w, h);
		if (pixr) {
			pixDestroy(&pixg);
			pixg = pixr;
			if (straightened) {
				*straightened = tilt;
			}
		}
	}

	// Smooth the halftone screen before adaptive thresholding. A block convolution
	// approximates a small Gaussian while remaining available on every supported
	// Leptonica build. Zero bypasses this block exactly for existing callers.
	if (smooth > 0.0) {
		const double radius_pixels = smooth / 10.0 * static_cast<double>(dpi > 0 ? dpi : 300) / 300.0;
		const int radius = static_cast<int>(std::lround(radius_pixels));
		if (radius > 0) {
			Pix *pixsmoothed = pixBlockconv(pixg, radius, radius);
			if (pixsmoothed) {
				pixDestroy(&pixg);
				pixg = pixsmoothed;
			}
		}
	}

	Pix *pixb = nullptr;
	if (pixOtsuAdaptiveThreshold(pixg, pixGetWidth(pixg), pixGetHeight(pixg), 0, 0, 0.1f, nullptr, &pixb) != 0 ||
	    !pixb) {
		pixSetResolution(pixg, dpi, dpi);
		return pixg;
	}
	ClearPaper(pixg, pixb, dpi);
	pixDestroy(&pixb);
	pixSetResolution(pixg, dpi, dpi);
	return pixg;
}

// Silence tesseract/leptonica tprintf spam during Init only. Root cause of
// "Failed loading language" on stderr is calling Init when traineddata is
// missing or datapath is wrong — we never Init without a verified model file
// (see EnsureTesseract). This guard only covers residual library chatter
// (version banners, non-fatal path probes) so the DuckDB CLI stays clean.
//
// fd 2 belongs to the whole process and scan threads initialise their engines
// at the same time. Guards that each saved and restored it could save the
// /dev/null another guard installed and restore that last, silencing stderr
// for the rest of the process. So they share one saved fd under a lock: the
// first guard in redirects, the last one out restores.
static std::mutex g_stderr_silence_lock;
static int g_stderr_silence_depth = 0;
static int g_stderr_saved = -1;

struct StderrSilence {
#ifdef _WIN32
	StderrSilence() {
		std::lock_guard<std::mutex> guard(g_stderr_silence_lock);
		if (g_stderr_silence_depth++ > 0) {
			return;
		}
		fflush(stderr);
		int devnull = _open("NUL", _O_WRONLY);
		if (devnull >= 0) {
			g_stderr_saved = _dup(_fileno(stderr));
			if (g_stderr_saved >= 0) {
				_dup2(devnull, _fileno(stderr));
			}
			_close(devnull);
		}
	}
	~StderrSilence() {
		std::lock_guard<std::mutex> guard(g_stderr_silence_lock);
		if (--g_stderr_silence_depth > 0) {
			return;
		}
		if (g_stderr_saved >= 0) {
			fflush(stderr);
			_dup2(g_stderr_saved, _fileno(stderr));
			_close(g_stderr_saved);
			g_stderr_saved = -1;
		}
	}
#else
	StderrSilence() {
		std::lock_guard<std::mutex> guard(g_stderr_silence_lock);
		if (g_stderr_silence_depth++ > 0) {
			return;
		}
		fflush(stderr);
		int devnull = open("/dev/null", O_WRONLY);
		if (devnull >= 0) {
			g_stderr_saved = dup(fileno(stderr));
			if (g_stderr_saved >= 0) {
				dup2(devnull, fileno(stderr));
			}
			close(devnull);
		}
	}
	~StderrSilence() {
		std::lock_guard<std::mutex> guard(g_stderr_silence_lock);
		if (--g_stderr_silence_depth > 0) {
			return;
		}
		if (g_stderr_saved >= 0) {
			fflush(stderr);
			dup2(g_stderr_saved, fileno(stderr));
			close(g_stderr_saved);
			g_stderr_saved = -1;
		}
	}
#endif
	StderrSilence(const StderrSilence &) = delete;
	StderrSilence &operator=(const StderrSilence &) = delete;
};

static std::string MissingModelMessage(const Options &opt) {
	std::string msg = "OCR: could not load the Tesseract model for language '" + opt.language + "'.";
	if (HasBundledTessdata(opt.language)) {
		msg += " English (eng) is bundled in this extension; this usually means tessdata_dir pointed "
		       "at a broken path, or the temp extract of the bundled model failed.";
	} else {
		msg += " Install a language model — macOS: `brew install tesseract-lang`; Debian/Ubuntu: "
		       "`apt-get install tesseract-ocr-" +
		       opt.language + "`; Windows: the UB Mannheim installer; or download " + opt.language +
		       ".traineddata from https://github.com/tesseract-ocr/tessdata_fast.";
	}
	msg += " Resolution order: tessdata_dir → TESSDATA_PREFIX → standard install paths → "
	       "bundled eng (when available).";
	return msg;
}

// Thread-local TessBaseAPI lifecycle (the #1 OCR performance fix).
//
// TessBaseAPI is NOT safe to share across threads, but Init() reloads traineddata
// from disk and rebuilds language models — doing that per page destroys throughput.
// DuckDB table-function workers map 1:1 onto OS threads for a scan, so a
// thread_local engine is the natural match for TableFunctionLocalState without
// pulling tesseract types across the ocr_ops isolation boundary into pdf_extension.
//
// Reuse rules:
//   - Init once per (thread, language, oem, datapath)
//   - SetPageSegMode only when psm changes
//   - Clear() between pages (free page bitmap/results) — never End() in the hot loop
//   - Never call Init unless <datapath>/<lang>.traineddata exists on disk
//   - Apply config and vars only for their guarded OCR call
struct ThreadTessEngine {
	tesseract::TessBaseAPI api;
	bool ready = false;
	std::string language;
	int oem = -1;
	std::string datapath;
	int psm = -1;

	~ThreadTessEngine() {
		if (ready) {
			api.End();
			ready = false;
		}
	}
};

ThreadTessEngine &TlsTess() {
	// thread_local: one persistent engine per worker thread
	thread_local ThreadTessEngine eng;
	return eng;
}

// Tesseract documents that classify/textord SetVariable parameters can be
// process-global. Calls with config or vars take the exclusive lock; ordinary calls take
// a shared lock, so none can observe a temporary global override. Instance-only
// parameters remain parallel with other ordinary calls.
std::shared_timed_mutex &TessVariableMutex() {
	static std::shared_timed_mutex mutex;
	return mutex;
}

struct TessCallGuard {
	explicit TessCallGuard(const Options &opt) : exclusive(!opt.vars.empty() || !opt.config.empty()) {
		if (exclusive) {
			TessVariableMutex().lock();
		} else {
			TessVariableMutex().lock_shared();
		}
	}
	~TessCallGuard() {
		if (exclusive) {
			TessVariableMutex().unlock();
		} else {
			TessVariableMutex().unlock_shared();
		}
	}
	TessCallGuard(const TessCallGuard &) = delete;
	TessCallGuard &operator=(const TessCallGuard &) = delete;
	bool exclusive;
};

struct ScopedTessVariables {
	explicit ScopedTessVariables(tesseract::TessBaseAPI &api_p) : api(api_p) {
	}
	void Set(const std::string &key, const std::string &value) {
		std::string previous;
		if (api.GetVariableAsString(key.c_str(), &previous)) {
			restore.emplace_back(key, std::move(previous));
			api.SetVariable(key.c_str(), value.c_str());
		}
	}
	void Apply(const Options &opt) {
		if (!opt.config.empty()) {
			// Match ReadConfigFile's search order and keep the whole value after the first delimiter.
			std::string dir = api.GetDatapath();
			std::ifstream file(dir + "/configs/" + opt.config);
			if (!file.is_open())
				file.open(dir + "/tessconfigs/" + opt.config);
			if (!file.is_open())
				file.open(opt.config);
			std::string line;
			while (std::getline(file, line)) {
				if (!line.empty() && line.back() == '\r')
					line.pop_back();
				if (line.empty() || line.front() == '#')
					continue;
				auto end = line.find_first_of(" \t");
				auto start = line.find_first_not_of(" \t", end);
				Set(line.substr(0, end), start == std::string::npos ? "" : line.substr(start));
			}
			// The explicit page segmentation mode takes precedence over the config.
			api.SetPageSegMode(static_cast<tesseract::PageSegMode>(opt.psm));
		}
		for (const auto &kv : opt.vars)
			Set(kv.first, kv.second);
	}
	~ScopedTessVariables() {
		for (auto it = restore.rbegin(); it != restore.rend(); ++it) {
			(void)api.SetVariable(it->first.c_str(), it->second.c_str());
		}
	}
	ScopedTessVariables(const ScopedTessVariables &) = delete;
	ScopedTessVariables &operator=(const ScopedTessVariables &) = delete;
	tesseract::TessBaseAPI &api;
	std::vector<std::pair<std::string, std::string>> restore;
};

bool EnsureTesseract(const Options &opt) {
	// Resolve + verify the model file BEFORE any TessBaseAPI::Init call.
	// Init with a missing/wrong path is what prints "Failed loading language"
	// and "Please make sure TESSDATA_PREFIX…" to stderr — fix at source.
	std::string datadir = ResolveTessdataDir(opt.language, opt.tessdata_dir);
	if (datadir.empty() || !ModelExistsIn(datadir, opt.language)) {
		if (opt.best_effort) {
			return false;
		}
		throw std::runtime_error(MissingModelMessage(opt));
	}

	auto &eng = TlsTess();
	const bool need_init = !eng.ready || eng.language != opt.language || eng.oem != opt.oem || eng.datapath != datadir;
	if (need_init) {
		if (eng.ready) {
			eng.api.End();
			eng.ready = false;
		}
		int init_rc;
		{
			// Verified path only — silence residual library chatter during Init.
			StderrSilence silence;
			init_rc =
			    eng.api.Init(datadir.c_str(), opt.language.c_str(), static_cast<tesseract::OcrEngineMode>(opt.oem));
		}
		if (init_rc != 0) {
			if (opt.best_effort) {
				return false;
			}
			throw std::runtime_error(MissingModelMessage(opt));
		}
		eng.ready = true;
		eng.language = opt.language;
		eng.oem = opt.oem;
		eng.datapath = datadir;
		eng.psm = -1; // force SetPageSegMode below
	}
	if (eng.psm != opt.psm) {
		eng.api.SetPageSegMode(static_cast<tesseract::PageSegMode>(opt.psm));
		eng.psm = opt.psm;
	}
	return true;
}

// Scanned and faxed loss runs often arrive sideways or upside down: a landscape
// report fed through a portrait scanner. Tesseract reads those as nonsense
// ("SSO]" for "Loss") with no error, only a low confidence. Leptonica's
// orientation detector counts ascenders and descenders, and a loss run is
// mostly capitals and digits, which have neither: on a sideways Travelers
// detail page it reported no preference at all. So Tesseract's own confidence
// is the judge. When a page reads badly, it is read again a half turn and both
// quarter turns from the image Tesseract was given, and the turn that reads
// clearly better replaces it. A page that reads well is never re-read, so
// upright scans and digital pages cost nothing extra.
static constexpr int ORIENTATION_RETRY_BELOW_CONFIDENCE = 60;
static constexpr int ORIENTATION_MIN_GAIN = 15;

// pixRotateOrth turns clockwise. Map a box measured on the image turned by
// `degrees` back to the original width x height image.
void UnturnBox(int degrees, int width, int height, int &left, int &top, int &right, int &bottom) {
	int x0 = left, y0 = top, x1 = right, y1 = bottom;
	switch (degrees) {
	case 90: // turned (x, y) = (height - y, x)
		left = y0;
		right = y1;
		top = height - x1;
		bottom = height - x0;
		break;
	case 180: // turned (x, y) = (width - x, height - y)
		left = width - x1;
		right = width - x0;
		top = height - y1;
		bottom = height - y0;
		break;
	case 270: // turned (x, y) = (y, width - x)
		left = width - y1;
		right = width - y0;
		top = x0;
		bottom = x1;
		break;
	default:
		break;
	}
}

// Tesseract reads the lines of some sideways scans where they stand, without a turn.
// Returns the clockwise degrees that would set most of the words it read upright.
int TurnOfWords(tesseract::ResultIterator &words) {
	int upright_after[4] = {0, 0, 0, 0}; // by quarter turns
	do {
		if (words.Empty(tesseract::RIL_WORD)) {
			continue;
		}
		tesseract::Orientation orientation;
		tesseract::WritingDirection direction;
		tesseract::TextlineOrder order;
		float deskew = 0.0f;
		words.Orientation(&orientation, &direction, &order, &deskew);
		// Lines that run down the page are reported as upright vertical writing.
		const int down = direction == tesseract::WRITING_DIRECTION_TOP_TO_BOTTOM ? 1 : 0;
		upright_after[(8 - static_cast<int>(orientation) - down) % 4]++;
	} while (words.Next(tesseract::RIL_WORD));
	words.Begin();
	return 90 * static_cast<int>(std::max_element(upright_after, upright_after + 4) - upright_after);
}

// How the image Tesseract read was made from the page: straightened by `tilt`
// degrees on a larger canvas, then turned by `turn`. The words in it stand upright
// after another turn by `lean`.
struct ReadFrame {
	int width = 0; // of the page image
	int height = 0;
	int straight_width = 0; // of the straightened image, before the turn
	int straight_height = 0;
	double tilt = 0.0;
	int turn = 0;
	int lean = 0;

	// A box Tesseract measured, on the page as it was scanned. That of a tilted word
	// is the upright box around it.
	Box OnPage(int left, int top, int right, int bottom) const {
		UnturnBox(turn, straight_width, straight_height, left, top, right, bottom);
		if (tilt == 0.0) {
			return Box {double(left), double(top), double(right), double(bottom)};
		}
		const double c = std::cos(tilt * RADIANS), s = std::sin(tilt * RADIANS);
		const double dx = 0.5 * (left + right - straight_width), dy = 0.5 * (top + bottom - straight_height);
		const double x = 0.5 * width + dx * c + dy * s, y = 0.5 * height + dy * c - dx * s;
		const double half_width = 0.5 * ((right - left) * c + (bottom - top) * std::fabs(s));
		const double half_height = 0.5 * ((bottom - top) * c + (right - left) * std::fabs(s));
		return Box {std::max(0.0, x - half_width), std::max(0.0, y - half_height),
		            std::min(double(width), x + half_width), std::min(double(height), y + half_height)};
	}

	// The same box on the upright page, without the margin the larger canvas added.
	Box Upright(int left, int top, int right, int bottom) const {
		const bool sideways = (turn + lean) % 180 != 0;
		// Turning forwards is undoing the rest of a full turn.
		UnturnBox((360 - lean) % 360, sideways ? straight_height : straight_width,
		          sideways ? straight_width : straight_height, left, top, right, bottom);
		const double dx = 0.5 * (straight_width - width), dy = 0.5 * (straight_height - height);
		const double x = sideways ? dy : dx, y = sideways ? dx : dy;
		return Box {left - x, top - y, right - x, bottom - y};
	}
};

// Vision reads a tilted page as it is. Turn the middle of each word's box about the
// middle of the page, and take off what the tilt added to its width and height.
void StraightenWords(std::vector<Word> &words, const unsigned char *data, int width, int height, int bytes_per_row,
                     ImageFormat format, int dpi) {
	Pix *page = BufferToPix(data, width, height, bytes_per_row, format);
	Pix *grey = page ? pixConvertRGBToGray(page, 0.0f, 0.0f, 0.0f) : nullptr;
	const double tilt = grey ? FindTilt(grey) : 0.0;
	pixDestroy(&grey);
	pixDestroy(&page);
	if (tilt == 0.0) {
		return;
	}
	const double c = std::cos(tilt * RADIANS), s = std::sin(tilt * RADIANS);
	const double middle_x = width * 36.0 / dpi, middle_y = height * 36.0 / dpi;
	for (auto &word : words) {
		const double w = word.x1 - word.x0, h = word.y1 - word.y0;
		const double narrow = c * c - s * s;
		const double straight_w = std::max(0.5 * w, (w * c - h * std::fabs(s)) / narrow);
		const double straight_h = std::max(0.3 * h, (h * c - w * std::fabs(s)) / narrow);
		// y goes up here, so a clockwise turn has the signs of a turn by -tilt.
		const double dx = 0.5 * (word.x0 + word.x1) - middle_x, dy = 0.5 * (word.y0 + word.y1) - middle_y;
		const double x = middle_x + dx * c + dy * s, y = middle_y + dy * c - dx * s;
		word.upright = Box {x - 0.5 * straight_w, y - 0.5 * straight_h, x + 0.5 * straight_w, y + 0.5 * straight_h};
	}
}

// Puts the upright boxes of words read on a sideways or upside-down page the way a turn
// by `turn` clockwise degrees leaves them. The page size is in points.
void TurnWords(std::vector<Word> &words, int turn, double width, double height) {
	for (auto &word : words) {
		const Box box = word.upright;
		const double top = height - box.y1, bottom = height - box.y0; // y goes down from here
		if (turn == 90) {
			word.upright = Box {height - bottom, box.x0, height - top, box.x1};
		} else if (turn == 180) {
			word.upright = Box {width - box.x1, height - bottom, width - box.x0, height - top};
		} else if (turn == 270) {
			word.upright = Box {top, width - box.x1, bottom, width - box.x0};
		} else {
			return;
		}
		const double turned_top = word.upright.y0;
		word.upright.y0 = height - word.upright.y1;
		word.upright.y1 = height - turned_top;
	}
}

// Returns the clockwise degrees of the better turn (0 when none was better)
// and leaves that image set on the API; `processed` then owns it. Whenever the
// page was re-read (confidence below the bar) the API holds a fresh image with
// no results, so the caller recognizes again either way.
int RereadAtOtherQuarterTurns(tesseract::TessBaseAPI &api, Pix *&processed, int confidence) {
	if (!processed || confidence >= ORIENTATION_RETRY_BELOW_CONFIDENCE) {
		return 0;
	}
	Pix *best = nullptr;
	int best_quads = 0;
	// A turn must read clearly better and also read well on its own: a page of
	// one or two words gives noisy confidences, and a turned misread of a lone
	// stamp can beat its upright reading without being right.
	int best_confidence = std::max(confidence + ORIENTATION_MIN_GAIN, ORIENTATION_RETRY_BELOW_CONFIDENCE) - 1;
	for (int quads : {2, 1, 3}) {
		Pix *turned = pixRotateOrth(processed, quads);
		if (!turned) {
			continue;
		}
		api.SetImage(turned);
		const int turned_confidence = api.MeanTextConf();
		if (turned_confidence > best_confidence) {
			if (best) {
				pixDestroy(&best);
			}
			best = turned;
			best_quads = quads;
			best_confidence = turned_confidence;
		} else {
			pixDestroy(&turned);
		}
	}
	if (!best) {
		api.SetImage(processed);
		return 0;
	}
	pixDestroy(&processed);
	processed = best;
	api.SetImage(processed);
	return best_quads * 90;
}

void SetOcrImage(tesseract::TessBaseAPI &api, const unsigned char *data, int width, int height, int bytes_per_row,
                 ImageFormat format, int dpi, bool preprocess, double smooth, Pix *&base, Pix *&processed,
                 bool deskew = true, double *straightened = nullptr) {
	if (smooth < 0.0 || smooth > 50.0) {
		throw std::runtime_error(
		    "ocr_smooth must be between 0 and 50 (tenths of a pixel at 300 DPI; maximum 5 pixels)");
	}
	base = preprocess ? BufferToPix(data, width, height, bytes_per_row, format) : nullptr;
	processed = base ? PreprocessPixForOcr(base, dpi, smooth, deskew, straightened) : nullptr;
	Pix *use = processed ? processed : base;
	if (use) {
		api.SetImage(use);
	} else {
		// Fallback: feed raw ARGB32/RGB24 bytes (tesseract grayscales internally).
		const int bpp = (format == ImageFormat::RGB24) ? 3 : 4;
		api.SetImage(data, width, height, bpp, bytes_per_row);
		api.SetSourceResolution(dpi > 0 ? dpi : 300); // else Tesseract guesses it from the size of the type
	}
}

void DestroyPixPair(Pix *processed, Pix *base) {
	if (processed) {
		pixDestroy(&processed);
	}
	if (base) {
		pixDestroy(&base);
	}
}

// Pull UTF-8 / HOCR / TSV from a TessBaseAPI that already has SetImage.
// HOCR/TSV use page_number 0 (single image). Unknown format → text.
void FillTextFromApi(tesseract::TessBaseAPI &api, const std::string &fmt, TextResult &out) {
	out.format = fmt.empty() ? "text" : fmt;
	char *buf = nullptr;
	if (out.format == "hocr") {
		buf = api.GetHOCRText(0);
	} else if (out.format == "tsv") {
		buf = api.GetTSVText(0);
	} else {
		out.format = "text";
		buf = api.GetUTF8Text();
	}
	out.text = buf ? std::string(buf) : std::string();
	delete[] buf;
	out.confidence = api.MeanTextConf();
}

TextResult RecognizeTesseractText(const unsigned char *data, int width, int height, int bytes_per_row,
                                  ImageFormat format, const Options &opt) {
	TextResult out;
	out.backend_used = Backend::Tesseract;
	if (!data || width <= 0 || height <= 0) {
		return out;
	}

	TessCallGuard call_guard(opt);
	if (!EnsureTesseract(opt)) {
		return out;
	}
	auto &api = TlsTess().api;
	ScopedTessVariables scoped_vars(api);
	scoped_vars.Apply(opt);

	Pix *base = nullptr;
	Pix *processed = nullptr;
	SetOcrImage(api, data, width, height, bytes_per_row, format, opt.dpi, opt.preprocess, opt.smooth, base, processed);

	// read_pdf page path always wants plain text; format on Options is for
	// RecognizeImageBlob / ocr_image TVF. Keep text-only here for stability.
	FillTextFromApi(api, "text", out);
	if (out.confidence < ORIENTATION_RETRY_BELOW_CONFIDENCE && processed) {
		RereadAtOtherQuarterTurns(api, processed, out.confidence);
		FillTextFromApi(api, "text", out);
	}
	// Keep the engine warm for the next page on this thread; free only page state.
	api.Clear();
	DestroyPixPair(processed, base);
	return out;
}

WordsResult RecognizeTesseractWords(const unsigned char *data, int width, int height, int bytes_per_row,
                                    ImageFormat format, const Options &opt) {
	WordsResult out;
	out.backend_used = Backend::Tesseract;
	if (!data || width <= 0 || height <= 0) {
		return out;
	}

	TessCallGuard call_guard(opt);
	if (!EnsureTesseract(opt)) {
		return out;
	}
	auto &api = TlsTess().api;
	ScopedTessVariables scoped_vars(api);
	scoped_vars.Apply(opt);

	Pix *base = nullptr;
	Pix *processed = nullptr;
	ReadFrame frame;
	SetOcrImage(api, data, width, height, bytes_per_row, format, opt.dpi, opt.preprocess, opt.smooth, base, processed,
	            true, &frame.tilt);
	frame.width = width;
	frame.height = height;
	frame.straight_width = processed ? pixGetWidth(processed) : width;
	frame.straight_height = processed ? pixGetHeight(processed) : height;

	int rec = api.Recognize(0);
	if (rec != 0) {
		api.Clear();
		DestroyPixPair(processed, base);
		return out;
	}
	out.confidence = api.MeanTextConf();
	if (out.confidence < ORIENTATION_RETRY_BELOW_CONFIDENCE && processed) {
		frame.turn = RereadAtOtherQuarterTurns(api, processed, out.confidence);
		if (api.Recognize(0) != 0) {
			api.Clear();
			DestroyPixPair(processed, base);
			return out;
		}
		out.confidence = api.MeanTextConf();
	}
	const double dpi = static_cast<double>(opt.dpi > 0 ? opt.dpi : 300);
	tesseract::ResultIterator *ri = api.GetIterator();
	if (ri) {
		frame.lean = TurnOfWords(*ri);
		out.rotation = (frame.turn + frame.lean) % 360;
		do {
			if (ri->Empty(tesseract::RIL_WORD)) {
				continue;
			}
			char *word_text = ri->GetUTF8Text(tesseract::RIL_WORD);
			if (!word_text) {
				continue;
			}
			float conf = ri->Confidence(tesseract::RIL_WORD);
			int left = 0, top = 0, right = 0, bottom = 0;
			ri->BoundingBox(tesseract::RIL_WORD, &left, &top, &right, &bottom);
			// Boxes read on a straightened or turned image go back to the page as
			// rendered, so a word box still marks the same spot on the page
			// (citations, redaction) whichever way the scan was fed.
			const Box page = frame.OnPage(left, top, right, bottom);
			const Box upright = frame.Upright(left, top, right, bottom);
			Word w;
			w.text = std::string(word_text);
			delete[] word_text;
			// Convert tesseract top-left pixel coords → PDF points, origin bottom-left.
			w.x0 = page.x0 * 72.0 / dpi;
			w.x1 = page.x1 * 72.0 / dpi;
			w.y0 = (height - page.y1) * 72.0 / dpi;
			w.y1 = (height - page.y0) * 72.0 / dpi;
			w.upright = Box {upright.x0 * 72.0 / dpi, (height - upright.y1) * 72.0 / dpi, upright.x1 * 72.0 / dpi,
			                 (height - upright.y0) * 72.0 / dpi};
			w.confidence = conf;
			if (HasGlyphs(w.text)) {
				out.words.push_back(std::move(w));
			}
		} while (ri->Next(tesseract::RIL_WORD));
		delete ri;
	}
	api.Clear();
	DestroyPixPair(processed, base);
	return out;
}

} // namespace

static std::string LowerAscii(const std::string &name) {
	std::string lower;
	lower.reserve(name.size());
	for (unsigned char c : name) {
		lower.push_back(static_cast<char>(std::tolower(c)));
	}
	return lower;
}

Backend BackendFromString(const std::string &name, const char *function) {
	std::string lower = LowerAscii(name);
	if (lower.empty() || lower == "tesseract" || lower == "default") {
		return Backend::Tesseract;
	}
	if (lower == "external" || lower == "plugin" || lower == "sota") {
		return Backend::External;
	}
	if (lower == "vision" || lower == "apple") {
		return Backend::Vision;
	}
	throw std::runtime_error(std::string(function) +
	                         ": ocr_backend must be 'tesseract', 'vision' or 'external' (got '" + name + "')");
}

std::string NormalizeOutputFormat(const std::string &name) {
	std::string lower = LowerAscii(name);
	if (lower.empty() || lower == "text" || lower == "utf8" || lower == "plain") {
		return "text";
	}
	if (lower == "hocr" || lower == "html" || lower == "hocr_html") {
		return "hocr";
	}
	if (lower == "tsv" || lower == "tsvtext" || lower == "tsv_text") {
		return "tsv";
	}
	throw std::runtime_error("ocr format must be 'text', 'hocr', or 'tsv' (got '" + name + "')");
}

const char *BackendName(Backend b) {
	switch (b) {
	case Backend::External:
		return "external";
	case Backend::Vision:
		return "vision";
	case Backend::Tesseract:
	default:
		return "tesseract";
	}
}

TextResult RecognizeText(const unsigned char *data, int width, int height, int bytes_per_row, ImageFormat format,
                         const Options &opt) {
	if (opt.backend == Backend::External) {
		return RecognizeExternal(data, width, height, bytes_per_row, format, opt);
	}
	if (opt.backend == Backend::Vision) {
		return RecognizeVisionText(data, width, height, bytes_per_row, format, opt);
	}
	return RecognizeTesseractText(data, width, height, bytes_per_row, format, opt);
}

WordsResult RecognizeWords(const unsigned char *data, int width, int height, int bytes_per_row, ImageFormat format,
                           const Options &opt) {
	if (opt.backend == Backend::External) {
		// External plugins currently expose page-level text only. Word boxes
		// would require a richer ABI; return empty words with the page text
		// folded into a single synthetic word when text is available so table
		// paths degrade gracefully rather than hanging.
		WordsResult wr;
		wr.backend_used = Backend::External;
		TextResult tr = RecognizeExternal(data, width, height, bytes_per_row, format, opt);
		wr.confidence = tr.confidence;
		if (HasGlyphs(tr.text)) {
			Word w;
			w.text = tr.text;
			w.x0 = 0;
			w.y0 = 0;
			w.x1 = width * 72.0 / (opt.dpi > 0 ? opt.dpi : 300);
			w.y1 = height * 72.0 / (opt.dpi > 0 ? opt.dpi : 300);
			w.upright = Box {w.x0, w.y0, w.x1, w.y1};
			w.confidence = static_cast<float>(tr.confidence);
			wr.words.push_back(std::move(w));
		}
		return wr;
	}
	if (opt.backend == Backend::Vision) {
		auto read = RecognizeVisionWords(data, width, height, bytes_per_row, format, opt);
		for (auto &word : read.words) {
			word.upright = Box {word.x0, word.y0, word.x1, word.y1};
		}
		const int dpi = opt.dpi > 0 ? opt.dpi : 300;
		if (opt.preprocess && !read.words.empty()) {
			StraightenWords(read.words, data, width, height, bytes_per_row, format, dpi);
		}
		TurnWords(read.words, read.rotation, width * 72.0 / dpi, height * 72.0 / dpi);
		return read;
	}
	return RecognizeTesseractWords(data, width, height, bytes_per_row, format, opt);
}

PdfResult RenderSearchablePdf(const unsigned char *data, int width, int height, int bytes_per_row, ImageFormat format,
                              const std::string &output_base, const Options &opt) {
	PdfResult out;
	if (!data || width <= 0 || height <= 0) {
		return out;
	}
	TessCallGuard call_guard(opt);
	if (!EnsureTesseract(opt)) {
		return out;
	}
	const std::string datadir = ResolveTessdataDir(opt.language, opt.tessdata_dir);
	std::ifstream pdf_font((datadir + "/pdf.ttf").c_str());
	const bool has_pdf_font = pdf_font.good();

	auto &api = TlsTess().api;
	ScopedTessVariables scoped_vars(api);
	scoped_vars.Apply(opt);
	Pix *base = nullptr;
	Pix *processed = nullptr;
	SetOcrImage(api, data, width, height, bytes_per_row, format, opt.dpi, opt.preprocess, opt.smooth, base, processed,
	            false);
	bool rendered = api.Recognize(0) == 0;
	if (rendered && api.MeanTextConf() < ORIENTATION_RETRY_BELOW_CONFIDENCE && processed) {
		out.rotation = RereadAtOtherQuarterTurns(api, processed, api.MeanTextConf());
		rendered = api.Recognize(0) == 0;
	}
	rendered = rendered && RenderTesseractPdf(api, output_base, datadir);
	if (!rendered) {
		api.Clear();
		DestroyPixPair(processed, base);
		std::string message = "pdf_ocr: Tesseract's PDF renderer could not write the text layer";
		if (!has_pdf_font) {
			message += "; pdf.ttf is missing from tessdata ('" + datadir + "')";
		}
		throw std::runtime_error(message);
	}
	out.confidence = api.MeanTextConf();
	if (auto *ri = api.GetIterator()) {
		do {
			if (!ri->Empty(tesseract::RIL_WORD)) {
				out.words++;
			}
		} while (ri->Next(tesseract::RIL_WORD));
		delete ri;
	}
	api.Clear();
	DestroyPixPair(processed, base);
	return out;
}

TextResult RecognizeImageBlob(const unsigned char *data, size_t size, const Options &opt) {
	TextResult out;
	out.backend_used = Backend::Tesseract;
	if (!data || size == 0) {
		if (opt.best_effort) {
			return out;
		}
		// The callers put the name of the function in front.
		throw std::runtime_error("empty image BLOB");
	}
	if (opt.backend == Backend::External) {
		if (opt.best_effort) {
			out.backend_used = Backend::External;
			return out;
		}
		throw std::runtime_error("external OCR backend is not supported for encoded image BLOBs "
		                         "(use tesseract, or decode externally and call the plugin C ABI)");
	}
	if (opt.backend == Backend::Vision) {
		return RecognizeVisionImageBlob(data, size, opt);
	}
	if (opt.smooth < 0.0 || opt.smooth > 50.0) {
		throw std::runtime_error(
		    "ocr_smooth must be between 0 and 50 (tenths of a pixel at 300 DPI; maximum 5 pixels)");
	}

	// leptonica owns the decoder (PNG/JPEG/TIFF/…); no poppler dependency here.
	// Silence residual "Error in pixReadMem: …" chatter on bad inputs (same pattern
	// as TessBaseAPI::Init — actionable errors go through our throw message).
	Pix *pix = nullptr;
	{
		StderrSilence silence;
		pix = pixReadMem(data, size);
	}
	if (!pix) {
		if (opt.best_effort) {
			return out;
		}
		throw std::runtime_error("could not decode image BLOB "
		                         "(expected PNG/JPEG/etc. readable by leptonica, e.g. from pdf_render)");
	}

	TessCallGuard call_guard(opt);
	if (!EnsureTesseract(opt)) {
		pixDestroy(&pix);
		return out;
	}
	auto &api = TlsTess().api;
	ScopedTessVariables scoped_vars(api);
	scoped_vars.Apply(opt);

	const int dpi = opt.dpi > 0 ? opt.dpi : 300;
	// Prefer embedded resolution when present; otherwise stamp dpi for preprocess.
	{
		l_int32 xres = 0, yres = 0;
		pixGetResolution(pix, &xres, &yres);
		if (xres <= 0 || yres <= 0) {
			pixSetResolution(pix, dpi, dpi);
		}
	}

	Pix *processed = nullptr;
	if (opt.preprocess) {
		processed = PreprocessPixForOcr(pix, dpi, opt.smooth);
	}
	Pix *use = processed ? processed : pix;
	api.SetImage(use);

	// Callers (ocr_image) validate format; empty / default → text.
	const std::string fmt = NormalizeOutputFormat(opt.format.empty() ? "text" : opt.format);
	FillTextFromApi(api, fmt, out);
	api.Clear();
	DestroyPixPair(processed, pix);
	return out;
}

} // namespace pdf_ocr
