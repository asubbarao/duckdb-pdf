//===--------------------------------------------------------------------===//
// ocr_ops.cpp — Tesseract + Leptonica implementation (no duckdb, no poppler).
//
// See ocr_ops.hpp for the isolation rationale. Keep this file free of any
// duckdb/ or poppler- includes so it can compile at whatever C++ standard
// the host needs without ODR-colliding with libduckdb_static.
//===--------------------------------------------------------------------===//
#include "ocr_ops.hpp"
#include "ocr_renderer.hpp"
#include "pdf_interrupt.hpp"
#include "vision_ocr.hpp"

#include <tesseract/baseapi.h>
#include <tesseract/ocrclass.h>
#include <tesseract/resultiterator.h>

#include <leptonica/allheaders.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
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

// The shade of the paper, and which way the ink differs from it, measured in tiles so
// that a shadow across the page does not matter.
struct PaperShade {
	Pix *map = nullptr;     // one 8-bit pixel per tile
	bool light_ink = false; // white print on black
	bool uneven = false;    // the light falls off across the page
	int typical = 255;

	PaperShade() = default;
	PaperShade(const PaperShade &) = delete;
	PaperShade &operator=(const PaperShade &) = delete;
	~PaperShade() {
		pixDestroy(&map);
	}
};

static constexpr int TILE = 64;             // pixels; wider than the strokes of a headline
static constexpr int INK_CONTRAST = 24;     // less is noise in the paper
static constexpr int DIM_PAPER = 200;       // darker paper is brightened
static constexpr int BRIGHT_PAPER = 235;    // to this shade
static constexpr double DARK_SIDE = 0.8;    // of the brightest paper: such a tile lies in a shadow, or in a picture
static constexpr double PICTURE_EDGE = 0.7; // from one tile to the next: no shadow falls off so fast

static int HistogramRank(const int (&counts)[256], int total, double rank) {
	int below = 0;
	for (int value = 0; value < 256; value++) {
		below += counts[value];
		if (below > rank * total) {
			return value;
		}
	}
	return 255;
}

void MeasurePaper(Pix *grey, PaperShade &paper) {
	const int w = pixGetWidth(grey), h = pixGetHeight(grey), wpl = pixGetWpl(grey);
	const int columns = (w + TILE - 1) / TILE, rows = (h + TILE - 1) / TILE;
	const l_uint32 *data = pixGetData(grey);
	struct Tile {
		int dark_side, light_side; // the shade of the paper if the ink is light, or dark
	};
	std::vector<Tile> tiles;
	tiles.reserve(static_cast<size_t>(columns) * rows);
	double darker = 0.0, lighter = 0.0;
	for (int row = 0; row < rows; row++) {
		for (int column = 0; column < columns; column++) {
			int counts[256] = {0};
			int total = 0;
			for (int y = row * TILE; y < std::min(h, (row + 1) * TILE); y += 2) {
				const l_uint32 *line = data + static_cast<size_t>(y) * wpl;
				for (int x = column * TILE; x < std::min(w, (column + 1) * TILE); x += 2) {
					counts[GET_DATA_BYTE(line, x)]++;
					total++;
				}
			}
			const int middle = HistogramRank(counts, total, 0.5);
			for (int value = 0; value < 256; value++) {
				if (value < middle - INK_CONTRAST) {
					darker += double(counts[value]) * (middle - value);
				} else if (value > middle + INK_CONTRAST) {
					lighter += double(counts[value]) * (value - middle);
				}
			}
			tiles.push_back(Tile {HistogramRank(counts, total, 0.3), HistogramRank(counts, total, 0.7)});
		}
	}
	paper.map = pixCreate(columns, rows, 8);
	if (!paper.map) {
		return;
	}
	// Black print on white has black pixels far from the shade around them, and no white ones.
	int shades[256] = {0};
	for (auto &tile : tiles) {
		shades[tile.light_side]++;
	}
	paper.light_ink = lighter > 2.0 * darker && HistogramRank(shades, static_cast<int>(tiles.size()), 0.5) < 128;
	std::fill(shades, shades + 256, 0);
	std::vector<int> shade;
	shade.reserve(tiles.size());
	for (auto &tile : tiles) {
		shade.push_back(paper.light_ink ? 255 - tile.dark_side : tile.light_side);
		shades[shade.back()]++;
	}
	paper.typical = HistogramRank(shades, static_cast<int>(tiles.size()), 0.5);
	const int brightest = HistogramRank(shades, static_cast<int>(tiles.size()), 0.9);
	// From the bright paper, go on to every tile that is not much darker than the one
	// before. That covers a shadow, however dark it gets, and stops at the edge of a dark
	// picture or a coloured box, which keeps its own contrast.
	std::vector<char> is_paper(tiles.size(), 0);
	std::vector<int> reached;
	for (int index = 0; index < static_cast<int>(tiles.size()); index++) {
		if (shade[index] >= DARK_SIDE * brightest) {
			is_paper[index] = 1;
			reached.push_back(index);
		}
	}
	const size_t bright = reached.size();
	for (size_t next = 0; next < reached.size(); next++) {
		const int from = reached[next], row = from / columns, column = from % columns;
		for (int to : {column > 0 ? from - 1 : -1, column + 1 < columns ? from + 1 : -1, row > 0 ? from - columns : -1,
		               row + 1 < rows ? from + columns : -1}) {
			if (to >= 0 && !is_paper[to] && shade[to] > PICTURE_EDGE * shade[from]) {
				is_paper[to] = 1;
				reached.push_back(to);
			}
		}
	}
	paper.uneven = (reached.size() - bright) * 20 > tiles.size();
	for (int index = 0; index < static_cast<int>(tiles.size()); index++) {
		const int value = is_paper[index] ? std::max(1, shade[index]) : 0; // 0 is a hole
		pixSetPixel(paper.map, index % columns, index / columns, static_cast<l_uint32>(value));
	}
	if (paper.uneven && pixFillMapHoles(paper.map, columns, rows, L_FILL_BLACK) != 0) {
		paper.uneven = false;
	}
}

// Black print on bright, evenly lit paper, whatever the scan was: later steps and
// Tesseract itself use one threshold for the page, or for a large part of it.
Pix *EvenPaper(Pix *grey) {
	PaperShade paper;
	MeasurePaper(grey, paper);
	if (!paper.map) {
		return grey;
	}
	if (paper.light_ink) {
		pixInvert(grey, grey);
	}
	Pix *even = nullptr;
	if (paper.uneven) {
		Pix *gain = pixGetInvBackgroundMap(paper.map, BRIGHT_PAPER, 1, 1);
		even = gain ? pixApplyInvBackgroundGrayMap(grey, gain, TILE, TILE) : nullptr;
		pixDestroy(&gain);
	} else if (paper.typical < DIM_PAPER) {
		even = pixGammaTRC(nullptr, grey, 1.0f, 0, std::max(1, paper.typical * 255 / BRIGHT_PAPER));
	}
	if (even) {
		pixDestroy(&grey);
		return even;
	}
	return grey;
}

static constexpr l_float32 SURE_TILT = 5.0f;
static constexpr l_float32 MIN_TILT_CONFIDENCE = 1.5f;

// The middle height of the marks on the page, in pixels: most are letters without an
// ascender, so it is a little over their x-height. 0 when there are too few to tell.
int LetterHeight(Pix *ink) {
	Boxa *marks = pixConnCompBB(ink, 8);
	std::vector<int> heights;
	for (int i = 0; i < boxaGetCount(marks); i++) {
		l_int32 w = 0, h = 0;
		if (boxaGetBoxGeometry(marks, i, nullptr, nullptr, &w, &h) == 0 && h >= 5 && h <= 100 && w <= 200) {
			heights.push_back(h);
		}
	}
	boxaDestroy(&marks);
	if (heights.size() < 50) {
		return 0;
	}
	std::nth_element(heights.begin(), heights.begin() + heights.size() / 2, heights.end());
	return heights[heights.size() / 2];
}

static constexpr int SMALL_LETTER = 19; // pixels: 7-point type at 300 dpi
static constexpr float ENLARGE = 4.0f / 3.0f;

// How many grey pixels a stroke has from ink to paper, on average: under 2 on a sharp
// scan at 200 dpi or more, 2 to 3 at 100 dpi, and more out of focus.
static constexpr double BLURRED_EDGE = 2.0;

double EdgeWidth(Pix *grey) {
	const int w = pixGetWidth(grey), h = pixGetHeight(grey), wpl = pixGetWpl(grey);
	const l_uint32 *data = pixGetData(grey);
	int counts[256] = {0};
	int total = 0;
	for (int y = 0; y < h; y += 2) {
		for (int x = 0; x < w; x += 2) {
			counts[GET_DATA_BYTE(data + static_cast<size_t>(y) * wpl, x)]++;
			total++;
		}
	}
	const int paper = HistogramRank(counts, total, 0.5);
	int dark = 0;
	for (int value = 0; value < paper * 6 / 10; value++) {
		dark += counts[value];
	}
	if (dark == 0) {
		return 0.0;
	}
	const int ink = HistogramRank(counts, dark, 0.2);
	const int low = ink + (paper - ink) / 4, middle = ink + (paper - ink) / 2, high = paper - (paper - ink) / 4;
	double between = 0.0, edges = 0.0;
	for (int y = 1; y < h; y += 2) {
		const l_uint32 *line = data + static_cast<size_t>(y) * wpl, *above = line - wpl;
		for (int x = 1; x < w; x++) {
			const int value = GET_DATA_BYTE(line, x);
			between += value > low && value < high;
			edges += (value <= middle) != (static_cast<int>(GET_DATA_BYTE(line, x - 1)) <= middle);
			edges += (value <= middle) != (static_cast<int>(GET_DATA_BYTE(above, x)) <= middle);
		}
	}
	return edges > 0 ? between / edges : 0.0;
}

// Clockwise degrees that straighten a slightly tilted grey scan, or 0 when it is
// straight or no lines of text show which way it leans.
double FindTilt(Pix *grey) {
	// The dots of a halftone screen line up at angles of their own; blurred, they are gone.
	Pix *soft = pixBlockconv(grey, 1, 1);
	Pix *ink = soft ? pixThresholdToBinary(soft, 130) : nullptr;
	pixDestroy(&soft);
	l_float32 angle = 0.0f;
	l_float32 conf = 0.0f; // how much sharper the lines are at the best angle than at the worst
	bool found = ink && pixFindSkewSweepAndSearch(ink, &angle, &conf, 4, 2, 7.0f, 1.0f, 0.01f) == 0;
	if (ink && (!found || conf < SURE_TILT || fabsf(angle) > 5.0f)) {
		// A steeper tilt has no clear best angle in reach. A page of few lines has none anywhere.
		l_float32 far_angle = 0.0f, far_conf = 0.0f;
		if (pixFindSkewSweepAndSearch(ink, &far_angle, &far_conf, 4, 2, 20.0f, 1.0f, 0.01f) == 0 &&
		    far_conf > std::max(conf, SURE_TILT)) {
			found = true;
			angle = far_angle;
			conf = far_conf;
		}
	}
	found = found && conf > MIN_TILT_CONFIDENCE && fabsf(angle) > 0.3f;
	pixDestroy(&ink);
	return found ? angle : 0.0;
}

constexpr double RADIANS = 3.14159265358979323846 / 180.0;

// Which way up a page stands, by the letters that reach above the line (b, d, h) and
// below it (g, p, y): there are about three times as many of the first.
struct Standing {
	int turn = 0;       // clockwise degrees that set the page upright
	bool known = false; // false when too few such letters agree, as on a page of figures
	double tilt = 0.0;  // clockwise degrees that then straighten it
	double scale = 1.0; // the page was then made this much larger
};

// Turns the page upright if its letters show which way that is.
void SetUpright(Pix *&grey, Standing &standing) {
	// Leptonica's score is the distance from chance in standard deviations. It asks for
	// 8, and one direction must be clearly the better one. Text has 15 to 60.
	static constexpr float SURE = 8.0f, CLEARLY = 2.5f;
	Pix *ink = pixThresholdToBinary(grey, 150);
	l_float32 up = 0.0f, left = 0.0f;
	if (ink && pixOrientDetect(ink, &up, &left, 0, 0) == 0) {
		int turn = -1;
		if (std::fabs(up) > std::max(SURE, CLEARLY * std::fabs(left))) {
			turn = up > 0 ? 0 : 180;
		} else if (std::fabs(left) > std::max(SURE, CLEARLY * std::fabs(up))) {
			turn = left > 0 ? 90 : 270;
		}
		Pix *turned = turn > 0 ? pixRotateOrth(grey, turn / 90) : nullptr;
		if (turned) {
			pixDestroy(&grey);
			grey = turned;
			standing.turn = turn;
		}
		standing.known = turn == 0 || turned;
	}
	pixDestroy(&ink);
}

// Conservative OCR preprocessing pipeline. Every leptonica call is null-guarded;
// on any failure we return the best Pix produced so far (or nullptr).
//   1. grayscale, as black print on bright and evenly lit paper (see EvenPaper)
//   2. turn a page that was scanned sideways or upside down, and deskew (if |angle| >
//      0.3°) on a canvas large enough to keep the corners; `standing` receives both
//   3. optional halftone smoothing
//   4. clear the paper between the letters (see ClearPaper)
//   5. sharpen a blurred page, and enlarge small print
Pix *PreprocessPixForOcr(Pix *pixs, int dpi, double smooth, Standing &standing, bool deskew, bool turn, bool enlarge) {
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

	pixg = EvenPaper(pixg);
	if (turn) {
		SetUpright(pixg, standing);
	}
	const double tilt = deskew ? FindTilt(pixg) : 0.0;
	if (tilt != 0.0) {
		Pix *pixr = pixRotate(pixg, static_cast<l_float32>(tilt * RADIANS), L_ROTATE_AREA_MAP, L_BRING_IN_WHITE,
		                      pixGetWidth(pixg), pixGetHeight(pixg));
		if (pixr) {
			pixDestroy(&pixg);
			pixg = pixr;
			standing.tilt = tilt;
			if (turn && !standing.known) {
				SetUpright(pixg, standing); // the letters are easier to tell now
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
	const int height = LetterHeight(pixb);
	ClearPaper(pixg, pixb, dpi);
	pixDestroy(&pixb);
	if (EdgeWidth(pixg) > BLURRED_EDGE) {
		if (Pix *sharp = pixUnsharpMaskingGray(pixg, 5, 1.0f)) {
			pixDestroy(&pixg);
			pixg = sharp;
		}
	}
	if (enlarge && height > 0 && height < SMALL_LETTER) {
		if (Pix *larger = pixScaleGrayLI(pixg, ENLARGE, ENLARGE)) {
			pixDestroy(&pixg);
			pixg = larger;
			dpi = static_cast<int>(std::lround(dpi * ENLARGE));
			standing.scale = ENLARGE;
		}
	}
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
		// Of several languages, the ones to install; Debian writes chi_sim as chi-sim.
		std::string packages, files;
		const std::string languages = opt.language + "+";
		for (size_t start = 0; start < languages.size();) {
			const size_t end = languages.find('+', start);
			const std::string model = languages.substr(start, end - start);
			start = end + 1;
			if (model.empty() || model[0] == '~' || model == "eng") {
				continue;
			}
			packages += " tesseract-ocr-" + model;
			files += (files.empty() ? "" : " and ") + model + ".traineddata";
		}
		std::replace(packages.begin(), packages.end(), '_', '-');
		msg += " Install a language model — macOS: `brew install tesseract-lang`; Debian/Ubuntu: "
		       "`apt-get install" +
		       packages + "`; Windows: the UB Mannheim installer; or download " + files +
		       " from https://github.com/tesseract-ocr/tessdata_fast.";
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

// Whether the languages asked for are written in Latin letters, whose ascenders and
// descenders SetUpright counts. Russian has more letters like p and y than like b and d,
// and would be turned upside down.
bool LettersShowStanding(const Options &opt) {
	static const char *const LATIN[] = {"afr", "bos", "cat", "ces", "cym", "dan", "deu",   "eng",         "epo", "est",
	                                    "eus", "fin", "fra", "gle", "glg", "hrv", "hun",   "ind",         "isl", "ita",
	                                    "lat", "lav", "lit", "msa", "nld", "nor", "pol",   "por",         "ron", "slk",
	                                    "slv", "spa", "sqi", "swa", "swe", "tur", "Latin", "script/Latin"};
	const std::string languages = opt.language + "+";
	for (size_t start = 0; start < languages.size();) {
		const size_t end = languages.find('+', start);
		const std::string model = languages.substr(start, end - start);
		if (std::none_of(std::begin(LATIN), std::end(LATIN), [&](const char *latin) { return model == latin; })) {
			return false;
		}
		start = end + 1;
	}
	return true;
}

bool EnsureTesseract(const Options &opt) {
	// Resolve + verify the model file BEFORE any TessBaseAPI::Init call.
	// Init with a missing/wrong path is what prints "Failed loading language"
	// and "Please make sure TESSDATA_PREFIX…" to stderr — fix at source.
	std::string datadir = ResolveTessdataDir(opt.language, opt.tessdata_dir);
	if (datadir.empty() || !ModelExistsIn(datadir, opt.language)) {
		// English comes with the extension, so a page is only ever left unread for a
		// language that was asked for by name. Empty text would hide that.
		if (opt.best_effort && (opt.language == "eng" || !opt.tessdata_dir.empty())) {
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
		static std::once_flag quiet;
		std::call_once(quiet, [&] {
			// Notes such as "Detected 160 diacritics" are for people who tune Tesseract.
			eng.api.SetVariable("debug_file", "/dev/null");
			setMsgSeverity(L_SEVERITY_NONE);
		});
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
// is the judge. When a page reads badly, a part of it is read again as it stands, a
// half turn and both quarter turns from the image Tesseract was given. If one turn reads
// clearly better, so must the whole page, and then that reading replaces the first. A page that reads well is never
// re-read, so upright scans and digital pages cost nothing extra.
static constexpr int ORIENTATION_RETRY_BELOW_CONFIDENCE = 60;
static constexpr int ORIENTATION_MIN_GAIN = 15;

// A page whose letters showed which way up it is gets a second look only when it reads
// like one that is not: a poor scan is not worth three more readings.
static constexpr int ORIENTATION_DOUBT_BELOW_CONFIDENCE = 40;

bool ReadsBadly(const Standing &standing, int confidence) {
	return confidence < (standing.known ? ORIENTATION_DOUBT_BELOW_CONFIDENCE : ORIENTATION_RETRY_BELOW_CONFIDENCE);
}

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
	double scale = 1.0; // the image Tesseract read was then made this much larger

	void Unscale(int &left, int &top, int &right, int &bottom) const {
		for (int *edge : {&left, &top, &right, &bottom}) {
			*edge = static_cast<int>(std::lround(*edge / scale));
		}
	}

	// A box Tesseract measured, on the page as it was scanned. That of a tilted word
	// is the upright box around it.
	Box OnPage(int left, int top, int right, int bottom) const {
		Unscale(left, top, right, bottom);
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
		Unscale(left, top, right, bottom);
		const bool sideways = (turn + lean) % 180 != 0;
		// Turning forwards is undoing the rest of a full turn.
		UnturnBox((360 - lean) % 360, sideways ? straight_height : straight_width,
		          sideways ? straight_width : straight_height, left, top, right, bottom);
		const double dx = 0.5 * (straight_width - width), dy = 0.5 * (straight_height - height);
		const double x = sideways ? dy : dx, y = sideways ? dx : dy;
		return Box {left - x, top - y, right - x, bottom - y};
	}
};

// The straight lines drawn on a page with clean paper, in pixels from its top left corner. A
// line is long, thin and unbroken, which letters are not. One that is a little askew is a stair
// of shorter pieces.
std::vector<Box> FindRules(Pix *grey, int dpi) {
	std::vector<Box> rules;
	Pix *ink = nullptr;
	if (pixOtsuAdaptiveThreshold(grey, pixGetWidth(grey), pixGetHeight(grey), 0, 0, 0.1f, nullptr, &ink) != 0) {
		return rules;
	}
	const int length = std::max(8, dpi * 3 / 10), gap = std::max(1, dpi / 50), thick = std::max(3, dpi / 18);
	for (const bool across : {true, false}) {
		// Close the gaps of a worn line, and keep what runs on for a third of an inch.
		Pix *closed = across ? pixCloseSafeBrick(nullptr, ink, gap, 1) : pixCloseSafeBrick(nullptr, ink, 1, gap);
		Pix *runs = closed ? pixOpenBrick(nullptr, closed, across ? length : 1, across ? 1 : length) : nullptr;
		Pix *joined = runs ? pixDilateBrick(nullptr, runs, across ? gap : 3, across ? 3 : gap) : nullptr;
		Boxa *boxes = joined ? pixConnCompBB(joined, 8) : nullptr;
		for (int i = 0; boxes && i < boxaGetCount(boxes); i++) {
			l_int32 x = 0, y = 0, w = 0, h = 0;
			boxaGetBoxGeometry(boxes, i, &x, &y, &w, &h);
			if ((across ? h : w) > thick || (across ? w : h) < 4 * (across ? h : w)) {
				continue; // a bar, a picture or a stamp
			}
			const double right = x + w, bottom = y + h, middle_x = x + 0.5 * w, middle_y = y + 0.5 * h;
			rules.push_back(across ? Box {double(x), middle_y, right, middle_y}
			                       : Box {middle_x, double(y), middle_x, bottom});
		}
		boxaDestroy(&boxes);
		pixDestroy(&joined);
		pixDestroy(&runs);
		pixDestroy(&closed);
	}
	pixDestroy(&ink);
	return rules;
}

// Vision reads a tilted page as it is. Turn the middle of each word's box about the
// middle of the page, and take off what the tilt added to its width and height. The lines
// drawn on the page are found on the straight picture.
void StraightenWords(WordsResult &read, const unsigned char *data, int width, int height, int bytes_per_row,
                     ImageFormat format, int dpi) {
	Pix *page = BufferToPix(data, width, height, bytes_per_row, format);
	Pix *grey = page ? pixConvertRGBToGray(page, 0.0f, 0.0f, 0.0f) : nullptr;
	const double tilt = grey ? FindTilt(grey) : 0.0;
	if (grey && tilt != 0.0) {
		if (Pix *straight =
		        pixRotate(grey, static_cast<l_float32>(tilt * RADIANS), L_ROTATE_AREA_MAP, L_BRING_IN_WHITE, 0, 0)) {
			pixDestroy(&grey);
			grey = straight;
		}
	}
	if (grey) {
		grey = EvenPaper(grey);
		const double points = 72.0 / dpi, page_height = height * points;
		for (const Box &rule : FindRules(grey, dpi)) {
			read.rules.push_back(
			    {rule.x0 * points, page_height - rule.y1 * points, rule.x1 * points, page_height - rule.y0 * points});
		}
	}
	pixDestroy(&grey);
	pixDestroy(&page);
	if (tilt == 0.0) {
		return;
	}
	const double c = std::cos(tilt * RADIANS), s = std::sin(tilt * RADIANS);
	const double middle_x = width * 36.0 / dpi, middle_y = height * 36.0 / dpi;
	for (auto &word : read.words) {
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

// Puts the upright box of a word or a line on a sideways or upside-down page the way a turn
// by `turn` clockwise degrees leaves it. The page size is in points.
Box TurnBox(const Box &box, int turn, double width, double height) {
	switch (turn) { // y goes up from `height` below the top, before and after
	case 90:
		return Box {box.y0, height - box.x1, box.y1, height - box.x0};
	case 180:
		return Box {width - box.x1, height - box.y1, width - box.x0, height - box.y0};
	case 270:
		return Box {height - box.y1, height - width + box.x0, height - box.y0, height - width + box.x1};
	default:
		return box;
	}
}

// Handwriting and curled paper climb and fall along a line, more than the lines stand apart.
// The engine has followed each line, so its words are set level: the middle and the height
// of all of them are those of the middle one.
void LevelLines(std::vector<Word> &words) {
	std::map<int, std::vector<Box *>> lines;
	for (auto &word : words) {
		if (word.line >= 0) {
			lines[word.line].push_back(&word.upright);
		}
	}
	auto median = [](std::vector<double> values) {
		std::nth_element(values.begin(), values.begin() + values.size() / 2, values.end());
		return values[values.size() / 2];
	};
	for (auto &line : lines) {
		std::vector<double> middles, heights;
		for (const Box *box : line.second) {
			middles.push_back(0.5 * (box->y0 + box->y1));
			heights.push_back(box->y1 - box->y0);
		}
		const double middle = median(middles), height = median(heights);
		for (Box *box : line.second) {
			box->y0 = middle - 0.5 * height;
			box->y1 = middle + 0.5 * height;
		}
	}
}

// The sixteenth of the page with the most letters on it: enough to tell which way up the page
// is without reading all of it. A page with little on it is read whole.
Box SampleArea(Pix *page) {
	static constexpr int GRID = 8, SPAN = 2, ENOUGH_LETTERS = 150;
	const int w = pixGetWidth(page), h = pixGetHeight(page);
	int letters[GRID][GRID] = {};
	Pix *ink = pixThresholdToBinary(page, 150);
	Boxa *marks = ink ? pixConnCompBB(ink, 8) : nullptr;
	for (int i = 0; i < boxaGetCount(marks); i++) {
		l_int32 x = 0, y = 0, mark_w = 0, mark_h = 0;
		if (boxaGetBoxGeometry(marks, i, &x, &y, &mark_w, &mark_h) == 0 && std::max(mark_w, mark_h) >= 8 &&
		    std::max(mark_w, mark_h) <= 100) {
			letters[(y + mark_h / 2) * GRID / h][(x + mark_w / 2) * GRID / w]++;
		}
	}
	boxaDestroy(&marks);
	pixDestroy(&ink);
	int best = -1, best_row = 0, best_column = 0;
	for (int row = 0; row + SPAN <= GRID; row++) {
		for (int column = 0; column + SPAN <= GRID; column++) {
			int count = 0;
			for (int cell = 0; cell < SPAN * SPAN; cell++) {
				count += letters[row + cell / SPAN][column + cell % SPAN];
			}
			if (count > best) {
				best = count;
				best_row = row;
				best_column = column;
			}
		}
	}
	if (best < ENOUGH_LETTERS) {
		return Box {0, 0, double(w), double(h)};
	}
	return Box {double(best_column * w / GRID), double(best_row * h / GRID), double((best_column + SPAN) * w / GRID),
	            double((best_row + SPAN) * h / GRID)};
}

// Reads the image that the API holds. False when that fails or the query is cancelled, which Tesseract asks for at
// every word. Asking the API for text without this first reads the image as well, but cannot be cancelled.
bool Recognize(tesseract::TessBaseAPI &api) {
	tesseract::ETEXT_DESC monitor;
	monitor.cancel = [](void *, int) {
		try {
			pdf_interrupt::Check();
			return false;
		} catch (...) {
			return true; // an exception must not pass through Tesseract; the callers check again
		}
	};
	return api.Recognize(&monitor) == 0;
}

// How well a part of the page reads after so many clockwise quarter turns.
int SampleConfidence(tesseract::TessBaseAPI &api, Pix *page, const Box &area, int quads) {
	BOX *box = boxCreate(static_cast<int>(area.x0), static_cast<int>(area.y0), static_cast<int>(area.x1 - area.x0),
	                     static_cast<int>(area.y1 - area.y0));
	Pix *part = box ? pixClipRectangle(page, box, nullptr) : nullptr;
	boxDestroy(&box);
	Pix *turned = part ? pixRotateOrth(part, quads) : nullptr;
	pixDestroy(&part);
	if (!turned) {
		return 0;
	}
	pixCopyResolution(turned, page);
	api.SetImage(turned);
	const int confidence = Recognize(api) ? api.MeanTextConf() : 0;
	pixDestroy(&turned);
	return confidence;
}

void TurnPage(Pix *&page, int quads) {
	if (Pix *turned = pixRotateOrth(page, quads)) {
		pixCopyResolution(turned, page);
		pixDestroy(&page);
		page = turned;
	}
}

// Capitals and commas, as in a list of licences, look like small letters upside down. So a
// part of a page that was turned by its letters is read both ways.
static constexpr int READS_WELL = 75; // nothing does upside down

void CheckTurn(tesseract::TessBaseAPI &api, Pix *&page, Standing &standing) {
	if (standing.turn == 0) {
		return;
	}
	const auto area = SampleArea(page);
	const int back = (360 - standing.turn) / 90;
	const int confidence = SampleConfidence(api, page, area, 0);
	if (confidence < READS_WELL && SampleConfidence(api, page, area, back) >= confidence + ORIENTATION_MIN_GAIN) {
		TurnPage(page, back);
		standing.turn = 0;
	}
}

// The clockwise quarter turns after which a badly read page is worth a second reading, or 0.
// A turn must read clearly better and also read well on its own: a page of one or two words
// gives noisy confidences, and a turned misread of a lone stamp can beat its upright reading
// without being right.
int BetterTurn(tesseract::TessBaseAPI &api, Pix *page) {
	const auto area = SampleArea(page);
	int best_quads = 0;
	int best =
	    std::max(SampleConfidence(api, page, area, 0) + ORIENTATION_MIN_GAIN, ORIENTATION_RETRY_BELOW_CONFIDENCE) - 1;
	for (int quads : {2, 1, 3}) {
		const int confidence = SampleConfidence(api, page, area, quads);
		if (confidence > best) {
			best = confidence;
			best_quads = quads;
		}
	}
	return best_quads;
}

bool ReadsClearlyBetter(int confidence, int than) {
	return confidence >= std::max(than + ORIENTATION_MIN_GAIN, ORIENTATION_RETRY_BELOW_CONFIDENCE);
}

void SetOcrImage(tesseract::TessBaseAPI &api, const unsigned char *data, int width, int height, int bytes_per_row,
                 ImageFormat format, int dpi, bool preprocess, double smooth, Pix *&base, Pix *&processed,
                 Standing &standing, bool letters_show_standing, bool deskew = true) {
	if (smooth < 0.0 || smooth > 50.0) {
		throw std::runtime_error(
		    "ocr_smooth must be between 0 and 50 (tenths of a pixel at 300 DPI; maximum 5 pixels)");
	}
	base = preprocess ? BufferToPix(data, width, height, bytes_per_row, format) : nullptr;
	processed = base ? PreprocessPixForOcr(base, dpi, smooth, standing, deskew, letters_show_standing, true) : nullptr;
	Pix *use = processed ? processed : base;
	if (processed) {
		CheckTurn(api, processed, standing);
		use = processed;
	}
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
// HOCR/TSV use page_number 0 (single image). Unknown format → text. False when there is no reading.
bool FillTextFromApi(tesseract::TessBaseAPI &api, const std::string &fmt, TextResult &out) {
	out.format = fmt.empty() ? "text" : fmt;
	char *buf = nullptr;
	if (!Recognize(api)) {
		out.text.clear();
		out.confidence = 0;
		return false;
	}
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
	return true;
}

void RereadTurned(tesseract::TessBaseAPI &api, Pix *&page, TextResult &out) {
	const int quads = BetterTurn(api, page);
	if (quads == 0) {
		return;
	}
	TurnPage(page, quads);
	api.SetImage(page);
	TextResult turned = out;
	FillTextFromApi(api, "text", turned);
	if (ReadsClearlyBetter(turned.confidence, out.confidence)) {
		out = std::move(turned);
	}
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
	Standing standing;
	SetOcrImage(api, data, width, height, bytes_per_row, format, opt.dpi, opt.preprocess, opt.smooth, base, processed,
	            standing, LettersShowStanding(opt));

	// read_pdf page path always wants plain text; format on Options is for
	// RecognizeImageBlob / ocr_image TVF. Keep text-only here for stability.
	const bool is_read = FillTextFromApi(api, "text", out);
	if (is_read && processed && ReadsBadly(standing, out.confidence)) {
		RereadTurned(api, processed, out);
	}
	// Keep the engine warm for the next page on this thread; free only page state.
	api.Clear();
	DestroyPixPair(processed, base);
	pdf_interrupt::Check();
	return out;
}

// A box in pixels of the image Tesseract read; y goes down.
struct PixelBox {
	int left, top, right, bottom;

	int Height() const {
		return bottom - top;
	}
	// Whether the two stand on one line: they share half the height of the lower one.
	bool Beside(const PixelBox &other) const {
		return 2 * (std::min(bottom, other.bottom) - std::max(top, other.top)) >= std::min(Height(), other.Height());
	}
};

// Tesseract takes a short mark that stands alone for dirt, such as the "2" and the "1" in
// the quantity column of an invoice. Returns the marks as large as letters that are in none
// of the words it read, but beside one, joined into words.
std::vector<PixelBox> UnreadMarks(Pix *page, const std::vector<PixelBox> &read) {
	static constexpr size_t MOST_LETTERS = 4; // longer words are found, or are no words
	static constexpr size_t MOST_MARKS = 150; // a page with more is full of dirt or pictures
	std::vector<PixelBox> found;
	std::vector<int> heights;
	for (auto &word : read) {
		heights.push_back(word.Height());
	}
	if (heights.size() < 5) {
		return found;
	}
	std::nth_element(heights.begin(), heights.begin() + heights.size() / 2, heights.end());
	const int line_height = heights[heights.size() / 2];
	Pix *ink = pixThresholdToBinary(page, 150);
	if (!ink) {
		return found;
	}
	for (auto &word : read) {
		pixRasterop(ink, word.left - 2, word.top - 2, word.right - word.left + 4, word.Height() + 4, PIX_CLR, nullptr,
		            0, 0);
	}
	Boxa *marks = pixConnCompBB(ink, 8);
	pixDestroy(&ink);
	std::vector<PixelBox> letters;
	for (int i = 0; i < boxaGetCount(marks); i++) {
		l_int32 x = 0, y = 0, w = 0, h = 0;
		if (boxaGetBoxGeometry(marks, i, &x, &y, &w, &h) == 0 && 2 * h >= line_height && 2 * h <= 3 * line_height &&
		    w <= 2 * line_height && 6 * w >= h) {
			letters.push_back(PixelBox {x, y, x + w, y + h});
		}
	}
	boxaDestroy(&marks);
	std::sort(letters.begin(), letters.end(), [](const PixelBox &a, const PixelBox &b) { return a.left < b.left; });
	std::vector<size_t> joined;
	for (auto &letter : letters) {
		size_t at = found.size();
		for (size_t i = 0; i < found.size(); i++) {
			if (found[i].Beside(letter) && letter.left - found[i].right <= line_height / 3) {
				at = i;
			}
		}
		if (at == found.size()) {
			found.push_back(letter);
			joined.push_back(1);
			continue;
		}
		auto &word = found[at];
		word = PixelBox {word.left, std::min(word.top, letter.top), std::max(word.right, letter.right),
		                 std::max(word.bottom, letter.bottom)};
		joined[at]++;
	}
	size_t kept = 0;
	for (size_t i = 0; i < found.size(); i++) {
		bool beside = false;
		// The box of a word can end before its last letter, which is then no mark of its own.
		bool alone = true;
		for (auto &word : read) {
			if (word.Beside(found[i])) {
				beside = true;
				alone = alone && (10 * (word.left - found[i].right) > 7 * line_height ||
				                  10 * (found[i].left - word.right) > 7 * line_height);
			}
		}
		if (joined[i] <= MOST_LETTERS && beside && alone) {
			found[kept++] = found[i];
		}
	}
	found.resize(kept <= MOST_MARKS ? kept : 0);
	return found;
}

// Reads one short word alone. The API has lost the page after that.
std::string ReadMark(tesseract::TessBaseAPI &api, Pix *page, const PixelBox &mark, int &confidence) {
	const int margin = std::max(4, mark.Height() / 2);
	const int width = mark.right - mark.left;
	Pix *part = pixCreate(width + 2 * margin, mark.Height() + 2 * margin, 8);
	if (!part) {
		return std::string();
	}
	l_uint32 paper = 255;
	pixGetPixel(page, std::max(0, mark.left - 2), std::max(0, mark.top - 2), &paper);
	pixSetAllGray(part, static_cast<l_int32>(paper));
	pixRasterop(part, margin - 1, margin - 1, width + 2, mark.Height() + 2, PIX_SRC, page, mark.left - 1, mark.top - 1);
	pixCopyResolution(part, page);
	api.SetImage(part);
	std::string word;
	confidence = 0;
	if (Recognize(api)) {
		char *text = api.GetUTF8Text();
		word = text ? text : "";
		delete[] text;
		confidence = api.MeanTextConf();
	}
	pixDestroy(&part);
	word.erase(std::remove_if(word.begin(), word.end(), [](unsigned char c) { return c <= ' '; }), word.end());
	return word;
}

static constexpr int RECOVER_CONFIDENCE = 70;

// The words on the image the API holds, with their boxes on the page of `frame`. Given that
// image, the marks Tesseract left out are read too. False when there is no reading.
bool ReadWordsFromApi(tesseract::TessBaseAPI &api, ReadFrame &frame, int page_dpi, Pix *page_image, WordsResult &out) {
	if (!Recognize(api)) {
		return false;
	}
	out.confidence = api.MeanTextConf();
	tesseract::ResultIterator *words = api.GetIterator();
	if (!words) {
		return true;
	}
	frame.lean = TurnOfWords(*words);
	out.rotation = (frame.turn + frame.lean) % 360;
	// From pixels of the page as rendered to points.
	const double points = 72.0 / (page_dpi > 0 ? page_dpi : 300);
	std::vector<PixelBox> read;
	auto add = [&](std::string text, float confidence, const PixelBox &box) {
		if (!HasGlyphs(text)) {
			return;
		}
		// Boxes read on a straightened or turned image go back to the page as
		// rendered, so a word box still marks the same spot on the page
		// (citations, redaction) whichever way the scan was fed.
		const Box page = frame.OnPage(box.left, box.top, box.right, box.bottom);
		const Box upright = frame.Upright(box.left, box.top, box.right, box.bottom);
		Word word;
		word.text = std::move(text);
		// Convert tesseract top-left pixel coords → PDF points, origin bottom-left.
		word.x0 = page.x0 * points;
		word.x1 = page.x1 * points;
		word.y0 = (frame.height - page.y1) * points;
		word.y1 = (frame.height - page.y0) * points;
		word.upright = Box {upright.x0 * points, (frame.height - upright.y1) * points, upright.x1 * points,
		                    (frame.height - upright.y0) * points};
		word.confidence = confidence;
		out.words.push_back(std::move(word));
	};
	do {
		char *text = words->Empty(tesseract::RIL_WORD) ? nullptr : words->GetUTF8Text(tesseract::RIL_WORD);
		if (!text) {
			continue;
		}
		PixelBox box {0, 0, 0, 0};
		words->BoundingBox(tesseract::RIL_WORD, &box.left, &box.top, &box.right, &box.bottom);
		read.push_back(box);
		add(text, words->Confidence(tesseract::RIL_WORD), box);
		delete[] text;
	} while (words->Next(tesseract::RIL_WORD));
	delete words;

	if (!page_image || frame.lean != 0 || out.confidence < RECOVER_CONFIDENCE) {
		return true;
	}
	const auto marks = UnreadMarks(page_image, read);
	if (marks.empty()) {
		return true;
	}
	const auto mode = api.GetPageSegMode();
	api.SetPageSegMode(tesseract::PSM_SINGLE_LINE);
	for (auto &mark : marks) {
		int confidence = 0;
		auto text = ReadMark(api, page_image, mark, confidence);
		// Signs are what specks and corners of drawings are taken for.
		const bool is_word =
		    std::all_of(text.begin(), text.end(), [](unsigned char c) { return std::isalnum(c) || c >= 0x80; });
		if (is_word && confidence >= RECOVER_CONFIDENCE) {
			add(std::move(text), static_cast<float>(confidence), mark);
		}
	}
	api.SetPageSegMode(mode);
	return true;
}

// The lines drawn on the image that Tesseract read, where its words have their upright boxes.
void AddRules(Pix *processed, const ReadFrame &frame, int page_dpi, WordsResult &read) {
	const double points = 72.0 / (page_dpi > 0 ? page_dpi : 300);
	for (const Box &rule : FindRules(processed, static_cast<int>((page_dpi > 0 ? page_dpi : 300) * frame.scale))) {
		const Box box = frame.Upright(static_cast<int>(rule.x0), static_cast<int>(rule.y0), static_cast<int>(rule.x1),
		                              static_cast<int>(rule.y1));
		read.rules.push_back(
		    {box.x0 * points, (frame.height - box.y1) * points, box.x1 * points, (frame.height - box.y0) * points});
	}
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
	Standing standing;
	SetOcrImage(api, data, width, height, bytes_per_row, format, opt.dpi, opt.preprocess, opt.smooth, base, processed,
	            standing, LettersShowStanding(opt));
	frame.width = width;
	frame.height = height;
	frame.tilt = standing.tilt;
	frame.turn = standing.turn;
	frame.scale = standing.scale;
	frame.straight_width = processed ? static_cast<int>(std::lround(pixGetWidth(processed) / frame.scale)) : width;
	frame.straight_height = processed ? static_cast<int>(std::lround(pixGetHeight(processed) / frame.scale)) : height;
	if (standing.turn % 180 != 0) {
		std::swap(frame.straight_width, frame.straight_height);
	}

	// A caller who chose the segmentation or a variable gets what Tesseract makes of it.
	const bool recover = processed && opt.psm == tesseract::PSM_AUTO && opt.vars.empty() && opt.config.empty();
	const bool is_read = ReadWordsFromApi(api, frame, opt.dpi, recover ? processed : nullptr, out);
	if (is_read && processed && ReadsBadly(standing, out.confidence)) {
		if (const int quads = BetterTurn(api, processed)) {
			TurnPage(processed, quads);
			api.SetImage(processed);
			frame.turn = (frame.turn + 90 * quads) % 360;
			WordsResult turned;
			ReadWordsFromApi(api, frame, opt.dpi, recover ? processed : nullptr, turned);
			if (ReadsClearlyBetter(turned.confidence, out.confidence)) {
				out = std::move(turned);
			}
		}
	}
	if (processed && !out.words.empty()) {
		AddRules(processed, frame, opt.dpi, out);
	}
	api.Clear();
	DestroyPixPair(processed, base);
	pdf_interrupt::Check();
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
			StraightenWords(read, data, width, height, bytes_per_row, format, dpi);
		}
		for (auto &word : read.words) {
			word.upright = TurnBox(word.upright, read.rotation, width * 72.0 / dpi, height * 72.0 / dpi);
		}
		for (auto &rule : read.rules) {
			rule = TurnBox(rule, read.rotation, width * 72.0 / dpi, height * 72.0 / dpi);
		}
		LevelLines(read.words);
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
	Standing standing;
	SetOcrImage(api, data, width, height, bytes_per_row, format, opt.dpi, opt.preprocess, opt.smooth, base, processed,
	            standing, LettersShowStanding(opt), false);
	out.rotation = standing.turn;
	bool rendered = Recognize(api);
	if (rendered && processed && ReadsBadly(standing, api.MeanTextConf())) {
		const int confidence = api.MeanTextConf();
		int quads = BetterTurn(api, processed);
		if (quads != 0) {
			TurnPage(processed, quads);
			api.SetImage(processed);
			if (!Recognize(api) || !ReadsClearlyBetter(api.MeanTextConf(), confidence)) {
				TurnPage(processed, 4 - quads);
				quads = 0;
			}
		}
		if (quads == 0) {
			api.SetImage(processed); // the renderer needs the reading of the whole page
			rendered = Recognize(api);
		}
		out.rotation = (standing.turn + 90 * quads) % 360;
	}
	rendered = rendered && RenderTesseractPdf(api, output_base, datadir);
	if (!rendered) {
		api.Clear();
		DestroyPixPair(processed, base);
		pdf_interrupt::Check();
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
	pdf_interrupt::Check();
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

	// Callers (ocr_image) validate format; empty / default → text.
	const std::string fmt = NormalizeOutputFormat(opt.format.empty() ? "text" : opt.format);
	// The boxes in hocr and tsv belong to the picture as it was given, so it is not turned
	// and keeps its size.
	const bool only_text = fmt == "text";
	Pix *processed = nullptr;
	Standing standing;
	if (opt.preprocess) {
		processed =
		    PreprocessPixForOcr(pix, dpi, opt.smooth, standing, true, only_text && LettersShowStanding(opt), only_text);
	}
	if (processed) {
		CheckTurn(api, processed, standing);
	}
	api.SetImage(processed ? processed : pix);
	const bool is_read = FillTextFromApi(api, fmt, out);
	if (is_read && only_text && processed && ReadsBadly(standing, out.confidence)) {
		RereadTurned(api, processed, out);
	}
	api.Clear();
	DestroyPixPair(processed, pix);
	pdf_interrupt::Check();
	return out;
}

// An encoded picture in grey, or null when it does not decode.
static Pix *ReadGrey(const unsigned char *data, size_t size) {
	Pix *picture = nullptr;
	{
		StderrSilence silence;
		picture = pixReadMem(data, size);
	}
	Pix *grey = picture ? pixConvertTo8(picture, 0) : nullptr;
	pixDestroy(&picture);
	return grey;
}

// The share of the steps along one direction that a blur over nine pixels takes away.
static double Sharpness(Pix *grey, bool across) {
	const int reach = 4, span = 2 * reach + 1;
	const int lines = across ? pixGetHeight(grey) : pixGetWidth(grey);
	const int length = across ? pixGetWidth(grey) : pixGetHeight(grey);
	const l_uint32 *pixels = pixGetData(grey);
	const int words = pixGetWpl(grey);
	std::vector<int> line(static_cast<size_t>(length));
	double steps = 0, lost = 0;
	for (int i = 0; i < lines; i++) {
		for (int j = 0; j < length; j++) {
			line[j] = GET_DATA_BYTE(pixels + static_cast<size_t>(across ? i : j) * words, across ? j : i);
		}
		for (int j = reach; j + reach + 1 < length; j++) {
			// The step between two sums of nine pixels is that between the two they do not share.
			const double step = std::abs(line[j + 1] - line[j]);
			const double blurred = std::abs(line[j + reach + 1] - line[j - reach]) / static_cast<double>(span);
			steps += step;
			lost += std::max(0.0, step - blurred);
		}
	}
	return steps > 0 ? lost / steps : 0;
}

ImageQuality MeasureImage(const unsigned char *data, size_t size) {
	Pix *grey = ReadGrey(data, size);
	if (!grey) {
		throw std::runtime_error("could not decode image BLOB (expected e.g. PNG, JPEG or TIFF)");
	}
	ImageQuality quality;
	quality.width = pixGetWidth(grey);
	quality.height = pixGetHeight(grey);
	if (quality.width >= 16 && quality.height >= 16) {
		quality.sharpness = std::min(Sharpness(grey, true), Sharpness(grey, false));
	}
	pixDestroy(&grey);
	quality.tilt = ImageTilt(data, size);
	return quality;
}

double ImageTilt(const unsigned char *data, size_t size) {
	Pix *grey = ReadGrey(data, size);
	if (!grey || pixGetWidth(grey) < 16 || pixGetHeight(grey) < 16) {
		pixDestroy(&grey);
		return 0.0;
	}
	grey = EvenPaper(grey);
	double tilt = FindTilt(grey);
	if (tilt == 0.0) {
		// The lines of a page that lies on its side run from top to bottom.
		Pix *turned = pixRotateOrth(grey, 1);
		tilt = turned ? FindTilt(turned) : 0.0;
		pixDestroy(&turned);
	}
	pixDestroy(&grey);
	return tilt;
}

} // namespace pdf_ocr
