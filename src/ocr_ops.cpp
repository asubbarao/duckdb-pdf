//===--------------------------------------------------------------------===//
// ocr_ops.cpp — Tesseract + Leptonica implementation (no duckdb, no poppler).
//
// See ocr_ops.hpp for the isolation rationale. Keep this file free of any
// duckdb/ or poppler- includes so it can compile at whatever C++ standard
// the host needs without ODR-colliding with libduckdb_static.
//===--------------------------------------------------------------------===//
#include "ocr_ops.hpp"
#include "ocr_renderer.hpp"
#include "page_ink.hpp"
#include "pdf_interrupt.hpp"
#include "png_writer.hpp"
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
#include <iterator>
#include <map>
#include <memory>
#include <sstream>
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
	h = PluginHandle();
}

const PluginHandle &LoadPlugin(const std::string &path) {
	// Caller holds PluginMutex through recognition and plugin-owned cleanup.
	auto &cached = CachedPlugin();
	if (cached.lib && cached.path == path) {
		return cached;
	}
	ClosePlugin(cached);
#ifdef _WIN32
	HMODULE lib = LoadLibraryA(path.c_str());
	if (!lib) {
		throw std::runtime_error("external OCR: could not LoadLibrary '" + path + "'");
	}
	auto recognize = reinterpret_cast<PluginRecognizeFn>(GetProcAddress(lib, "pdf_ocr_plugin_recognize"));
	auto free_fn = reinterpret_cast<PluginFreeFn>(GetProcAddress(lib, "pdf_ocr_plugin_free"));
	if (!recognize || !free_fn) {
		FreeLibrary(lib);
		throw std::runtime_error("external OCR: plugin '" + path +
		                         "' is missing pdf_ocr_plugin_recognize / pdf_ocr_plugin_free");
	}
#else
	void *lib = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
	if (!lib) {
		const char *err = dlerror();
		throw std::runtime_error(std::string("external OCR: could not dlopen '") + path +
		                         "': " + (err ? err : "unknown error"));
	}
	const auto symbol = [&](const char *name) {
		dlerror(); // clear any prior error
		void *found = dlsym(lib, name);
		const char *err = dlerror();
		if (err || !found) {
			const std::string message =
			    std::string("external OCR: missing symbol ") + name + " in '" + path + "': " + (err ? err : "null");
			dlclose(lib);
			throw std::runtime_error(message);
		}
		return found;
	};
	auto recognize = reinterpret_cast<PluginRecognizeFn>(symbol("pdf_ocr_plugin_recognize"));
	auto free_fn = reinterpret_cast<PluginFreeFn>(symbol("pdf_ocr_plugin_free"));
#endif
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
	if (opt.external_plugin.empty() && opt.read_png) {
		pdf_interrupt::Check();
		out.text = opt.read_png(
		    pdf_png::Encode({reinterpret_cast<const char *>(data), width, height, static_cast<size_t>(bytes_per_row),
		                     format == ImageFormat::RGB24 ? pdf_png::Format::RGB : pdf_png::Format::BGRX, opt.dpi}));
		return out;
	}
	if (opt.external_plugin.empty()) {
		if (opt.best_effort) {
			return out;
		}
		throw std::runtime_error(
		    "external OCR: give ocr_endpoint := 'http://127.0.0.1:8080/v1/chat/completions', the "
		    "address of a server with a vision model, or ocr_plugin := '/path/to/libyour_ocr.so', a "
		    "library with the C interface of ocr_ops.hpp");
	}
	std::lock_guard<std::mutex> guard(PluginMutex());
	const PluginHandle &plugin = LoadPlugin(opt.external_plugin);
	char *text_ptr = nullptr;
	int conf = -1;
	int rc = plugin.recognize(data, width, height, bytes_per_row, static_cast<int>(format), opt.language.c_str(),
	                          &text_ptr, &conf);
	if (rc != 0) {
		if (text_ptr) {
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

// The models of a Tesseract language expression, e.g. eng and fra of eng+fra.
std::vector<std::string> ModelsOf(const std::string &language) {
	std::vector<std::string> models(1);
	for (const char c : language) {
		if (c == '+') {
			models.emplace_back();
		} else {
			models.back() += c;
		}
	}
	return models;
}

bool ModelExistsIn(const std::string &dir, const std::string &language) {
	if (dir.empty()) {
		return false;
	}
	// A ~name component excludes a model and need not exist on disk.
	bool selected = false;
	for (const auto &model : ModelsOf(language)) {
		if (model.empty()) {
			return false;
		}
		if (model[0] != '~') {
			selected = true;
			if (!std::ifstream(dir + "/" + model + ".traineddata").good()) {
				return false;
			}
		}
	}
	return selected;
}

// True if <dir>/<lang>.traineddata OR <dir>/tessdata/<lang>.traineddata exists.
// Returns the directory to pass to TessBaseAPI::Init (parent of .traineddata).
std::string DirWithModel(const std::string &dir, const std::string &language) {
	// TESSDATA_PREFIX is often the *parent* of tessdata/ (tesseract CLI convention).
	for (const auto &candidate : {dir, dir + "/tessdata"}) {
		if (ModelExistsIn(candidate, language)) {
			return candidate;
		}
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
	// What is compiled into the extension needs no installation.
	return EnsureBundledTessdataDir(language);
}

// Convert raw poppler-style pixels into a 32bpp leptonica Pix. Returns nullptr
// on any failure so the caller can fall back to feeding tesseract the raw
// buffer.
PixHolder BufferToPix(const unsigned char *base, int w, int h, int bpr, ImageFormat format) {
	PixHolder pix(pixCreate(w, h, 32));
	// argb32 in little-endian memory order is B,G,R,A.
	const bool is_rgb24 = format == ImageFormat::RGB24;
	const int step = is_rgb24 ? 3 : 4, red = is_rgb24 ? 0 : 2, blue = 2 - red;
	for (int y = 0; pix && y < h; y++) {
		const unsigned char *px = base + static_cast<size_t>(y) * static_cast<size_t>(bpr);
		l_uint32 *line = pixGetData(pix.get()) + static_cast<size_t>(y) * static_cast<size_t>(pixGetWpl(pix.get()));
		for (int x = 0; x < w; x++, px += step) {
			composeRGBPixel(px[red], px[1], px[blue], &line[x]);
		}
	}
	return pix;
}

// Puts a new picture in the place of the old one. When there is no new one, as without memory, the old one stays.
bool Replace(PixHolder &picture, Pix *made) {
	if (made) {
		picture.reset(made);
	}
	return made != nullptr;
}

template <class T>
T Median(std::vector<T> values) {
	std::nth_element(values.begin(), values.begin() + values.size() / 2, values.end());
	return values[values.size() / 2];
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
	const PixHolder letters(dpi >= SPECK_MIN_DPI ? pixSelectBySize(ink, SPECK_SIZE, SPECK_SIZE, 8, L_SELECT_IF_EITHER,
	                                                               L_SELECT_IF_GTE, nullptr)
	                                             : pixClone(ink));
	const PixHolder paper(letters ? pixDilateBrick(nullptr, letters.get(), INK_MARGIN, INK_MARGIN) : nullptr);
	if (!paper) {
		return;
	}
	pixInvert(paper.get(), paper.get());
	l_float32 shade = 0.0f;
	if (pixGetRankValueMasked(grey, paper.get(), 0, 0, 4, 0.5f, &shade, nullptr) == 0) {
		pixSetMasked(grey, paper.get(), static_cast<l_uint32>(shade));
	}
}

// The shade of the paper, and which way the ink differs from it, measured in tiles so
// that a shadow across the page does not matter.
struct PaperShade {
	PixHolder map;          // one 8-bit pixel per tile
	bool light_ink = false; // white print on black
	bool uneven = false;    // the light falls off across the page
	int typical = 255;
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
	paper.map.reset(pixCreate(columns, rows, 8));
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
		pixSetPixel(paper.map.get(), index % columns, index / columns, static_cast<l_uint32>(value));
	}
	if (paper.uneven && pixFillMapHoles(paper.map.get(), columns, rows, L_FILL_BLACK) != 0) {
		paper.uneven = false;
	}
}

// Black print on bright, evenly lit paper, whatever the scan was: later steps and
// Tesseract itself use one threshold for the page, or for a large part of it.
void EvenPaper(PixHolder &grey) {
	PaperShade paper;
	MeasurePaper(grey.get(), paper);
	if (!paper.map) {
		return;
	}
	if (paper.light_ink) {
		pixInvert(grey.get(), grey.get());
	}
	if (paper.uneven) {
		const PixHolder gain(pixGetInvBackgroundMap(paper.map.get(), BRIGHT_PAPER, 1, 1));
		Replace(grey, gain ? pixApplyInvBackgroundGrayMap(grey.get(), gain.get(), TILE, TILE) : nullptr);
	} else if (paper.typical < DIM_PAPER) {
		Replace(grey, pixGammaTRC(nullptr, grey.get(), 1.0f, 0, std::max(1, paper.typical * 255 / BRIGHT_PAPER)));
	}
}

static constexpr l_float32 SURE_TILT = 5.0f;
static constexpr l_float32 MIN_TILT_CONFIDENCE = 1.5f;

// The middle height of the marks on the page, in pixels: most are letters without an
// ascender, so it is a little over their x-height. 0 when there are too few to tell.
int LetterHeight(Pix *ink) {
	std::vector<int> heights;
	for (const auto &mark : PieceBoxes(ink)) {
		if (mark.Height() >= 5 && mark.Height() <= 100 && mark.Width() <= 200) {
			heights.push_back(mark.Height());
		}
	}
	return heights.size() < 50 ? 0 : Median(std::move(heights));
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
	PixHolder soft(pixBlockconv(grey, 1, 1));
	const PixHolder ink(soft ? pixThresholdToBinary(soft.get(), 130) : nullptr);
	soft.reset();
	l_float32 angle = 0.0f;
	l_float32 conf = 0.0f; // how much sharper the lines are at the best angle than at the worst
	bool found = ink && pixFindSkewSweepAndSearch(ink.get(), &angle, &conf, 4, 2, 7.0f, 1.0f, 0.01f) == 0;
	if (ink && (!found || conf < SURE_TILT || fabsf(angle) > 5.0f)) {
		// A steeper tilt has no clear best angle in reach. A page of few lines has none anywhere.
		l_float32 far_angle = 0.0f, far_conf = 0.0f;
		if (pixFindSkewSweepAndSearch(ink.get(), &far_angle, &far_conf, 4, 2, 20.0f, 1.0f, 0.01f) == 0 &&
		    far_conf > std::max(conf, SURE_TILT)) {
			found = true;
			angle = far_angle;
			conf = far_conf;
		}
	}
	found = found && conf > MIN_TILT_CONFIDENCE && fabsf(angle) > 0.3f;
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
void SetUpright(PixHolder &grey, Standing &standing) {
	// Leptonica's score is the distance from chance in standard deviations. It asks for
	// 8, and one direction must be clearly the better one. Text has 15 to 60.
	static constexpr float SURE = 8.0f, CLEARLY = 2.5f;
	const PixHolder ink(pixThresholdToBinary(grey.get(), 150));
	l_float32 up = 0.0f, left = 0.0f;
	if (ink && pixOrientDetect(ink.get(), &up, &left, 0, 0) == 0) {
		int turn = -1;
		if (std::fabs(up) > std::max(SURE, CLEARLY * std::fabs(left))) {
			turn = up > 0 ? 0 : 180;
		} else if (std::fabs(left) > std::max(SURE, CLEARLY * std::fabs(up))) {
			turn = left > 0 ? 90 : 270;
		}
		if (turn > 0 && Replace(grey, pixRotateOrth(grey.get(), turn / 90))) {
			standing.turn = turn;
		}
		standing.known = turn == standing.turn;
	}
}

// Conservative OCR preprocessing pipeline. Every leptonica call is null-guarded;
// on any failure we return the best Pix produced so far (or nullptr).
//   1. grayscale, as black print on bright and evenly lit paper (see EvenPaper)
//   2. turn a page that was scanned sideways or upside down, and deskew (if |angle| >
//      0.3°) on a canvas large enough to keep the corners; `standing` receives both
//   3. optional halftone smoothing
//   4. clear the paper between the letters (see ClearPaper)
//   5. sharpen a blurred page, and enlarge small print
PixHolder PreprocessPixForOcr(Pix *pixs, int dpi, double smooth, Standing &standing, bool deskew, bool turn,
                              bool enlarge) {
	if (pixGetWidth(pixs) < 16 || pixGetHeight(pixs) < 16) {
		return nullptr;
	}
	PixHolder pixg(pixGetDepth(pixs) == 8 ? pixCopy(nullptr, pixs) : pixConvertTo8(pixs, 0));
	if (!pixg) {
		return nullptr;
	}

	ClearBed(pixg.get(), dpi);
	EvenPaper(pixg);
	if (turn) {
		SetUpright(pixg, standing);
	}
	const double tilt = deskew ? FindTilt(pixg.get()) : 0.0;
	if (tilt != 0.0 && Replace(pixg, pixRotate(pixg.get(), static_cast<l_float32>(tilt * RADIANS), L_ROTATE_AREA_MAP,
	                                           L_BRING_IN_WHITE, pixGetWidth(pixg.get()), pixGetHeight(pixg.get())))) {
		standing.tilt = tilt;
		if (turn && !standing.known) {
			SetUpright(pixg, standing); // the letters are easier to tell now
		}
	}

	// Smooth the halftone screen before adaptive thresholding. A block convolution
	// approximates a small Gaussian while remaining available on every supported
	// Leptonica build.
	const int radius = static_cast<int>(std::lround(smooth / 10.0 * dpi / 300.0));
	if (radius > 0) {
		Replace(pixg, pixBlockconv(pixg.get(), radius, radius));
	}

	PixHolder pixb = Ink(pixg.get());
	if (!pixb) {
		pixSetResolution(pixg.get(), dpi, dpi);
		return pixg;
	}
	const int height = LetterHeight(pixb.get());
	ClearPaper(pixg.get(), pixb.get(), dpi);
	pixb.reset();
	if (EdgeWidth(pixg.get()) > BLURRED_EDGE) {
		Replace(pixg, pixUnsharpMaskingGray(pixg.get(), 5, 1.0f));
	}
	if (enlarge && height > 0 && height < SMALL_LETTER && Replace(pixg, pixScaleGrayLI(pixg.get(), ENLARGE, ENLARGE))) {
		dpi = static_cast<int>(std::lround(dpi * ENLARGE));
		standing.scale = ENLARGE;
	}
	pixSetResolution(pixg.get(), dpi, dpi);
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

#ifdef _WIN32
static int CopyOfStderr() {
	return _dup(_fileno(stderr));
}
static int OpenNullDevice() {
	return _open("NUL", _O_WRONLY);
}
// Closes `file`, which stderr stands for from then on.
static void PointStderrTo(int file) {
	_dup2(file, _fileno(stderr));
	_close(file);
}
#else
static int CopyOfStderr() {
	return dup(fileno(stderr));
}
static int OpenNullDevice() {
	return open("/dev/null", O_WRONLY);
}
static void PointStderrTo(int file) {
	dup2(file, fileno(stderr));
	close(file);
}
#endif

struct StderrSilence {
	StderrSilence() {
		std::lock_guard<std::mutex> guard(g_stderr_silence_lock);
		if (g_stderr_silence_depth++ > 0) {
			return;
		}
		fflush(stderr);
		g_stderr_saved = CopyOfStderr();
		const int devnull = g_stderr_saved >= 0 ? OpenNullDevice() : -1;
		if (devnull >= 0) {
			PointStderrTo(devnull);
		}
	}
	~StderrSilence() {
		std::lock_guard<std::mutex> guard(g_stderr_silence_lock);
		if (--g_stderr_silence_depth > 0 || g_stderr_saved < 0) {
			return;
		}
		fflush(stderr);
		PointStderrTo(g_stderr_saved);
		g_stderr_saved = -1;
	}
	StderrSilence(const StderrSilence &) = delete;
	StderrSilence &operator=(const StderrSilence &) = delete;
};

// An encoded picture, or null when it does not decode: the callers say so, and Leptonica must not.
static PixHolder ReadPicture(const unsigned char *data, size_t size) {
	StderrSilence silence;
	return PixHolder(pixReadMem(data, size));
}

// The picture as a PNG; empty when that fails.
static std::string EncodePng(Pix *picture) {
	StderrSilence silence;
	l_uint8 *bytes = nullptr;
	size_t size = 0;
	std::string png;
	if (pixWriteMemPng(&bytes, &size, picture, 0.0f) == 0) {
		png.assign(reinterpret_cast<const char *>(bytes), size);
	}
	lept_free(bytes);
	return png;
}

static std::string MissingModelMessage(const Options &opt) {
	std::string msg = "OCR: could not load the Tesseract model for language '" + opt.language + "'.";
	if (HasBundledTessdata(opt.language)) {
		msg += " It is bundled in this extension; this usually means tessdata_dir pointed "
		       "at a broken path, or the temp extract of the bundled model failed.";
	} else {
		// Of several languages, the ones to install; Debian writes chi_sim as chi-sim.
		std::string packages, files;
		for (const auto &model : ModelsOf(opt.language)) {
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
	explicit TessCallGuard(const Options &opt) {
		if (opt.vars.empty() && opt.config.empty()) {
			shared = std::shared_lock<std::shared_timed_mutex>(TessVariableMutex());
		} else {
			exclusive = std::unique_lock<std::shared_timed_mutex>(TessVariableMutex());
		}
	}
	std::shared_lock<std::shared_timed_mutex> shared;
	std::unique_lock<std::shared_timed_mutex> exclusive;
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
	const auto models = ModelsOf(opt.language);
	return std::all_of(models.begin(), models.end(), [](const std::string &model) {
		return std::find(std::begin(LATIN), std::end(LATIN), model) != std::end(LATIN);
	});
}

bool EnsureTesseract(const Options &opt) {
	// Resolve + verify the model file BEFORE any TessBaseAPI::Init call.
	// Init with a missing/wrong path is what prints "Failed loading language"
	// and "Please make sure TESSDATA_PREFIX…" to stderr — fix at source.
	std::string datadir = ResolveTessdataDir(opt.language, opt.tessdata_dir);
	if (!ModelExistsIn(datadir, opt.language)) {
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

// The writing systems that Tesseract tells apart, and the model that reads each.
struct ScriptModel {
	const char *script, *model;
};
static constexpr ScriptModel SCRIPT_MODELS[] = {
    {"Arabic", "ara"},   {"Armenian", "hye"}, {"Bengali", "ben"}, {"Cyrillic", "rus"},  {"Devanagari", "hin"},
    {"Ethiopic", "amh"}, {"Georgian", "kat"}, {"Greek", "ell"},   {"Gujarati", "guj"},  {"Gurmukhi", "pan"},
    {"Han", "chi_sim"},  {"Hangul", "kor"},   {"Hebrew", "heb"},  {"Japanese", "jpn"},  {"Kannada", "kan"},
    {"Khmer", "khm"},    {"Korean", "kor"},   {"Lao", "lao"},     {"Malayalam", "mal"}, {"Myanmar", "mya"},
    {"Sinhala", "sin"},  {"Tamil", "tam"},    {"Telugu", "tel"},  {"Thai", "tha"},
};

// The model for the writing on a page that is not in Latin letters, and how sure that is. Found by the shapes of single
// letters, which takes no reading. Handwriting and dust look a little like many scripts, and like letters either way
// up.
struct FoundScript {
	const char *model = nullptr;
	bool is_sure = false;
};

FoundScript FindScript(Pix *page) {
	struct Detector {
		tesseract::TessBaseAPI api;
		bool is_ready = false;
		Detector() {
			const std::string dir = ResolveTessdataDir("osd", "");
			StderrSilence silence;
			is_ready = !dir.empty() && api.Init(dir.c_str(), "osd", tesseract::OEM_TESSERACT_ONLY) == 0;
			if (is_ready) {
				api.SetVariable("debug_file", "/dev/null");
				api.SetPageSegMode(tesseract::PSM_OSD_ONLY);
			}
		}
		~Detector() {
			if (is_ready) {
				api.End();
			}
		}
	};
	thread_local Detector detector;
	FoundScript found;
	if (!detector.is_ready) {
		return found;
	}
	int turn = 0;
	float turn_confidence = 0, confidence = 0;
	const char *script = nullptr;
	detector.api.SetImage(page);
	if (detector.api.DetectOrientationScript(&turn, &turn_confidence, &script, &confidence) && script) {
		for (const auto &known : SCRIPT_MODELS) {
			if (std::strcmp(known.script, script) == 0) {
				found.model = known.model;
			}
		}
		// On print the way up is plain (17 and more), even where two scripts share letters. On handwriting it is not
		// (4).
		found.is_sure = confidence >= 1.5F || turn_confidence >= 10;
		if (!found.is_sure && confidence < 0.5F) {
			found.model = nullptr;
		}
	}
	detector.api.Clear();
	return found;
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

// A page in a photo, seen from straight above. `corners` say where its corners lie in the photo,
// in pixels from the top left: first the top left one, then clockwise.
struct FlatPage {
	PixHolder pix;
	double corners[4][2] = {};

	// Where a point of the flat page lies in the photo: the projection that maps the unit square
	// to the four corners (Heckbert, 1989).
	void InPhoto(double &x, double &y) const {
		const double u = x / pixGetWidth(pix.get()), v = y / pixGetHeight(pix.get());
		const auto &p00 = corners[0], &p10 = corners[1], &p11 = corners[2], &p01 = corners[3];
		const double dx1 = p10[0] - p11[0], dx2 = p01[0] - p11[0], sx = p00[0] - p10[0] + p11[0] - p01[0];
		const double dy1 = p10[1] - p11[1], dy2 = p01[1] - p11[1], sy = p00[1] - p10[1] + p11[1] - p01[1];
		const double area = dx1 * dy2 - dx2 * dy1;
		const double g = (sx * dy2 - dx2 * sy) / area, h = (dx1 * sy - sx * dy1) / area;
		const double depth = g * u + h * v + 1;
		x = ((p10[0] - p00[0] + g * p10[0]) * u + (p01[0] - p00[0] + h * p01[0]) * v + p00[0]) / depth;
		y = ((p10[1] - p00[1] + g * p10[1]) * u + (p01[1] - p00[1] + h * p01[1]) * v + p00[1]) / depth;
	}

	// Whether a point of the photo is on the page.
	bool Holds(double x, double y) const {
		for (int c = 0; c < 4; c++) {
			const auto &from = corners[c], &to = corners[(c + 1) % 4];
			if ((to[0] - from[0]) * (y - from[1]) - (to[1] - from[1]) * (x - from[0]) < 0) {
				return false;
			}
		}
		return true;
	}

	// The box around a box of the flat page, in the photo.
	Box InPhoto(const Box &box) const {
		Box out {1e9, 1e9, -1e9, -1e9};
		for (const double x : {box.x0, box.x1}) {
			for (const double y : {box.y0, box.y1}) {
				double photo_x = x, photo_y = y;
				InPhoto(photo_x, photo_y);
				out.Add({photo_x, photo_y, photo_x, photo_y});
			}
		}
		return out;
	}
};

// A letterhead on a dark band is not part of the bright area. Moves each side of the page outwards
// while what lies just beyond it is not what surrounds the page at the edge of the picture.
void TakeInDarkBands(Pix *grey, double corners[4][2]) {
	constexpr double STEP = 0.01, FURTHEST = 0.3, SAME_SHADE = 20;
	constexpr int SAMPLES = 60;
	const int width = pixGetWidth(grey), height = pixGetHeight(grey), words = pixGetWpl(grey);
	const l_uint32 *data = pixGetData(grey);
	const auto shade = [&](double x, double y) {
		const int column = std::min(width - 1, std::max(0, static_cast<int>(x)));
		const int row = std::min(height - 1, std::max(0, static_cast<int>(y)));
		return static_cast<double>(GET_DATA_BYTE(data + static_cast<size_t>(row) * words, column));
	};
	const auto along = [&](const double *from, const double *to) {
		std::vector<double> shades;
		for (int i = 0; i < SAMPLES; i++) {
			const double t = (i + 0.5) / SAMPLES;
			shades.push_back(shade(from[0] + t * (to[0] - from[0]), from[1] + t * (to[1] - from[1])));
		}
		return Median(std::move(shades));
	};
	const double frame[4][2] = {{2, 2}, {width - 3.0, 2}, {width - 3.0, height - 3.0}, {2, height - 3.0}};
	for (int side = 0; side < 4; side++) {
		// The sides beside this one go on beyond its ends.
		double *ends[2] = {corners[side], corners[(side + 1) % 4]};
		const double *behind[2] = {corners[(side + 3) % 4], corners[(side + 2) % 4]};
		const double around = along(frame[side], frame[(side + 1) % 4]);
		double best = 0;
		const auto moved = [&](int end, double by, double *out) {
			for (int axis = 0; axis < 2; axis++) {
				out[axis] = ends[end][axis] + by * (ends[end][axis] - behind[end][axis]);
			}
		};
		for (double by = 2 * STEP; by <= FURTHEST; by += STEP) {
			double first[2], last[2];
			moved(0, by, first);
			moved(1, by, last);
			if (std::min(first[0], last[0]) < 1 || std::min(first[1], last[1]) < 1 ||
			    std::max(first[0], last[0]) > width - 2 || std::max(first[1], last[1]) > height - 2 ||
			    std::fabs(along(first, last) - around) <= SAME_SHADE) {
				break;
			}
			best = by;
		}
		if (best > 0) {
			double first[2], last[2];
			moved(0, best, first);
			moved(1, best, last);
			std::copy(first, first + 2, ends[0]);
			std::copy(last, last + 2, ends[1]);
		}
	}
}

// Finds a page that lies on something darker, photographed at an angle: a large bright area with
// four straight sides that does not touch the edge of the picture. A scan is never one, since its
// paper reaches the edge or stands square in it. False when there is none.
bool FindFlatPage(Pix *photo, FlatPage &flat) {
	constexpr int LOOK_AT = 600; // pixels of the longer side are enough to find the corners
	constexpr double SMALLEST_SHARE = 0.25, FULLEST = 0.97, SKEWED = 0.01;
	const int width = pixGetWidth(photo), height = pixGetHeight(photo);
	if (std::min(width, height) < LOOK_AT) {
		return false;
	}
	const float scale = static_cast<float>(LOOK_AT) / static_cast<float>(std::max(width, height));
	PixHolder grey(pixConvertTo8(photo, 0));
	const PixHolder reduced(grey ? pixScaleAreaMap(grey.get(), scale, scale) : nullptr);
	grey.reset();
	PixHolder dark = reduced ? Ink(reduced.get()) : nullptr;
	if (!dark) {
		return false;
	}
	const double small_width = pixGetWidth(reduced.get()), small_height = pixGetHeight(reduced.get());
	// Close the letters and lines on the page, so that it is one piece.
	pixInvert(dark.get(), dark.get());
	PixHolder bright(pixCloseSafeBrick(nullptr, dark.get(), 9, 9));
	dark.reset();
	const Pieces pieces(bright.get(), 4);
	bright.reset();
	const auto largest =
	    std::max_element(pieces.boxes.begin(), pieces.boxes.end(), [](const PixelRect &a, const PixelRect &b) {
		    return a.Width() * a.Height() < b.Width() * b.Height();
	    });
	if (largest == pieces.boxes.end()) {
		return false;
	}
	const PixHolder piece = pieces.Picture(static_cast<size_t>(largest - pieces.boxes.begin()));
	const l_uint32 *data = pixGetData(piece.get());
	const int words = pixGetWpl(piece.get());
	// The corners are the points furthest out along the two diagonals.
	double best[4] = {1e9, 1e9, 1e9, 1e9}, area = 0;
	double corners[4][2] = {};
	for (int y = 0; y < largest->Height(); y++) {
		int first = -1, last = -1;
		for (int x = 0; x < largest->Width(); x++) {
			if (GET_DATA_BIT(data + static_cast<size_t>(y) * words, x)) {
				first = first < 0 ? x : first;
				last = x;
			}
		}
		if (first < 0) {
			continue;
		}
		area += last - first + 1;
		const double reach[4] = {double(first + y), double(y - last), double(-last - y), double(first - y)};
		for (int c = 0; c < 4; c++) {
			if (reach[c] < best[c]) {
				best[c] = reach[c];
				corners[c][0] = largest->left + (c == 1 || c == 2 ? last + 1 : first);
				corners[c][1] = largest->top + (c >= 2 ? y + 1 : y);
			}
		}
	}
	double quad = 0, skew = 0;
	for (int c = 0; c < 4; c++) {
		const auto &from = corners[c], &to = corners[(c + 1) % 4];
		quad += 0.5 * (from[0] * to[1] - to[0] * from[1]);
		const double along = std::fabs(to[c % 2] - from[c % 2]), across = std::fabs(to[1 - c % 2] - from[1 - c % 2]);
		skew = std::max(skew, across / std::max(along, 1.0));
	}
	if (largest->left <= 1 || largest->top <= 1 || largest->right >= small_width - 1 ||
	    largest->bottom >= small_height - 1 || quad <= SMALLEST_SHARE * small_width * small_height ||
	    area <= FULLEST * quad || quad <= FULLEST * area || skew <= SKEWED) {
		return false;
	}
	TakeInDarkBands(reduced.get(), corners);
	for (int c = 0; c < 4; c++) {
		flat.corners[c][0] = corners[c][0] / scale;
		flat.corners[c][1] = corners[c][1] / scale;
	}
	const auto side = [&](int a, int b) {
		return std::hypot(flat.corners[a][0] - flat.corners[b][0], flat.corners[a][1] - flat.corners[b][1]);
	};
	const int page_width = static_cast<int>(std::min<double>(width, std::max(side(0, 1), side(3, 2))));
	const int page_height = static_cast<int>(std::min<double>(height, std::max(side(0, 3), side(1, 2))));
	Pta *from = ptaCreate(4), *to = ptaCreate(4);
	for (int c = 0; c < 4; c++) {
		ptaAddPt(from, static_cast<l_float32>(flat.corners[c][0]), static_cast<l_float32>(flat.corners[c][1]));
		ptaAddPt(to, static_cast<l_float32>(c == 1 || c == 2 ? page_width : 0),
		         static_cast<l_float32>(c >= 2 ? page_height : 0));
	}
	const PixHolder projected(pixProjectivePta(photo, to, from, L_BRING_IN_WHITE));
	ptaDestroy(&from);
	ptaDestroy(&to);
	if (projected) {
		flat.pix = Cut(projected.get(), {0, 0, page_width, page_height});
	}
	return flat.pix != nullptr;
}

// A picture of 32 bits, or a grey one of 8, as the other functions take one.
std::vector<unsigned char> RgbBytes(Pix *pix) {
	const int width = pixGetWidth(pix), height = pixGetHeight(pix), words = pixGetWpl(pix);
	const bool is_grey = pixGetDepth(pix) == 8;
	std::vector<unsigned char> bytes(static_cast<size_t>(width) * height * 3);
	for (int y = 0; y < height; y++) {
		const l_uint32 *line = pixGetData(pix) + static_cast<size_t>(y) * words;
		for (int x = 0; x < width; x++) {
			l_int32 r = 0, g = 0, b = 0;
			if (is_grey) {
				r = g = b = GET_DATA_BYTE(line, x);
			} else {
				extractRGBValues(line[x], &r, &g, &b);
			}
			unsigned char *pixel = &bytes[(static_cast<size_t>(y) * width + x) * 3];
			pixel[0] = static_cast<unsigned char>(r);
			pixel[1] = static_cast<unsigned char>(g);
			pixel[2] = static_cast<unsigned char>(b);
		}
	}
	return bytes;
}

// The page in a rendered photo; false when there is none or the caller wants no such help.
bool FindFlatPage(const unsigned char *data, int width, int height, int bytes_per_row, ImageFormat format,
                  const Options &opt, FlatPage &flat) {
	if (!opt.preprocess || opt.backend == Backend::External) {
		return false;
	}
	const PixHolder photo = BufferToPix(data, width, height, bytes_per_row, format);
	return photo && FindFlatPage(photo.get(), flat);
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

// The ink that runs on for `length` pixels, across or down the page, with the gaps of a worn line closed.
PixHolder LongRuns(Pix *ink, bool across, int length, int gap) {
	const PixHolder closed(ink ? pixCloseSafeBrick(nullptr, ink, across ? gap : 1, across ? 1 : gap) : nullptr);
	const PixHolder runs(closed ? pixOpenBrick(nullptr, closed.get(), across ? length : 1, across ? 1 : length)
	                            : nullptr);
	return PixHolder(runs ? pixDilateBrick(nullptr, runs.get(), across ? gap : 3, across ? 3 : gap) : nullptr);
}

// The straight lines drawn on a page with clean paper, in pixels from its top left corner. A
// line is long, thin and unbroken, which letters are not. One that is a little askew is a stair
// of shorter pieces.
std::vector<Box> FindRules(Pix *grey, int dpi) {
	std::vector<Box> rules;
	const PixHolder ink = Ink(grey);
	const int length = std::max(8, dpi * 3 / 10), gap = std::max(1, dpi / 50), thick = std::max(3, dpi / 18);
	for (const bool across : {true, false}) {
		const PixHolder joined = LongRuns(ink.get(), across, length, gap);
		for (const auto &box : PieceBoxes(joined.get())) {
			const int w = box.Width(), h = box.Height();
			if ((across ? h : w) > thick || (across ? w : h) < 4 * (across ? h : w)) {
				continue; // a bar, a picture or a stamp
			}
			const double middle_x = box.left + 0.5 * w, middle_y = box.top + 0.5 * h;
			rules.push_back(across ? Box {double(box.left), middle_y, double(box.right), middle_y}
			                       : Box {middle_x, double(box.top), middle_x, double(box.bottom)});
		}
	}
	return rules;
}

// Vision reads a tilted page as it is. Turn the middle of each word's box about the
// middle of the page, and take off what the tilt added to its width and height. The lines
// drawn on the page are found on the straight picture.
void StraightenWords(WordsResult &read, const unsigned char *data, int width, int height, int bytes_per_row,
                     ImageFormat format, int dpi) {
	PixHolder page = BufferToPix(data, width, height, bytes_per_row, format);
	PixHolder grey(page ? pixConvertTo8(page.get(), 0) : nullptr);
	page.reset();
	if (!grey) {
		return;
	}
	const double tilt = FindTilt(grey.get());
	if (tilt != 0.0) {
		Replace(grey, pixRotate(grey.get(), static_cast<l_float32>(tilt * RADIANS), L_ROTATE_AREA_MAP, L_BRING_IN_WHITE,
		                        0, 0));
	}
	EvenPaper(grey);
	const double points = 72.0 / dpi, page_height = height * points;
	for (const Box &rule : FindRules(grey.get(), dpi)) {
		read.rules.push_back(
		    {rule.x0 * points, page_height - rule.y1 * points, rule.x1 * points, page_height - rule.y0 * points});
	}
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
	for (auto &line : lines) {
		std::vector<double> middles, heights;
		for (const Box *box : line.second) {
			middles.push_back(0.5 * (box->y0 + box->y1));
			heights.push_back(box->y1 - box->y0);
		}
		const double middle = Median(std::move(middles)), height = Median(std::move(heights));
		for (Box *box : line.second) {
			box->y0 = middle - 0.5 * height;
			box->y1 = middle + 0.5 * height;
		}
	}
}

// The sixteenth of the page with the most letters on it: enough to tell which way up the page
// is without reading all of it. A page with little on it is read whole.
PixelRect SampleArea(Pix *page) {
	static constexpr int GRID = 8, SPAN = 2, ENOUGH_LETTERS = 150;
	const int w = pixGetWidth(page), h = pixGetHeight(page);
	int letters[GRID][GRID] = {};
	const PixHolder ink(pixThresholdToBinary(page, 150));
	for (const auto &mark : PieceBoxes(ink.get())) {
		const int longer = std::max(mark.Width(), mark.Height());
		if (longer >= 8 && longer <= 100) {
			letters[(mark.top + mark.Height() / 2) * GRID / h][(mark.left + mark.Width() / 2) * GRID / w]++;
		}
	}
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
		return {0, 0, w, h};
	}
	return {best_column * w / GRID, best_row * h / GRID, (best_column + SPAN) * w / GRID, (best_row + SPAN) * h / GRID};
}

// Reads the image that the API holds. False when that fails or the query is cancelled, which Tesseract asks for at
// every word. Asking the API for text without this first reads the image as well, but cannot be cancelled.
bool Recognize(tesseract::TessBaseAPI &api) {
	tesseract::ETEXT_DESC monitor;
	monitor.cancel = [](void *, int) {
		return pdf_interrupt::IsCancelled(); // the callers check again
	};
	return api.Recognize(&monitor) == 0;
}

// How well a part of the page reads after so many clockwise quarter turns.
int SampleConfidence(tesseract::TessBaseAPI &api, Pix *page, const PixelRect &area, int quads) {
	const PixHolder part = Cut(page, area);
	const PixHolder turned(part ? pixRotateOrth(part.get(), quads) : nullptr);
	if (!turned) {
		return 0;
	}
	pixCopyResolution(turned.get(), page);
	api.SetImage(turned.get());
	return Recognize(api) ? api.MeanTextConf() : 0;
}

void TurnPage(PixHolder &page, int quads) {
	if (Pix *turned = pixRotateOrth(page.get(), quads)) {
		pixCopyResolution(turned, page.get());
		page.reset(turned);
	}
}

// Capitals and commas, as in a list of licences, look like small letters upside down. So a
// part of a page that was turned by its letters is read both ways.
static constexpr int READS_WELL = 75; // nothing does upside down

void CheckTurn(tesseract::TessBaseAPI &api, PixHolder &page, Standing &standing) {
	if (standing.turn == 0) {
		return;
	}
	const auto area = SampleArea(page.get());
	const int back = (360 - standing.turn) / 90;
	const int confidence = SampleConfidence(api, page.get(), area, 0);
	if (confidence < READS_WELL && SampleConfidence(api, page.get(), area, back) >= confidence + ORIENTATION_MIN_GAIN) {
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

// One reading: the engine of this thread with the settings of the caller, and the page it reads. Frees the page at the
// end and keeps the engine warm for the next one.
struct TesseractCall {
	explicit TesseractCall(const Options &opt)
	    : opt(opt), guard(opt), is_ready(EnsureTesseract(opt)), api(TlsTess().api), variables(api) {
		if (is_ready) {
			variables.Apply(opt);
		}
	}
	~TesseractCall() {
		if (is_ready) {
			api.Clear();
		}
	}

	// Has Tesseract read what PreprocessPixForOcr makes of the picture, or else the picture itself.
	void SetPicture(Pix *picture, bool deskew, bool turn, bool enlarge) {
		if (opt.preprocess) {
			processed = PreprocessPixForOcr(picture, opt.dpi, opt.smooth, standing, deskew, turn, enlarge);
		}
		if (processed) {
			CheckTurn(api, processed, standing);
		}
		api.SetImage(processed ? processed.get() : picture);
	}

	void SetBitmap(const unsigned char *data, int width, int height, int bytes_per_row, ImageFormat format,
	               bool deskew = true) {
		if (const PixHolder picture =
		        opt.preprocess ? BufferToPix(data, width, height, bytes_per_row, format) : nullptr) {
			SetPicture(picture.get(), deskew, LettersShowStanding(opt), true);
			return;
		}
		// Feed raw ARGB32/RGB24 bytes (tesseract grayscales internally).
		api.SetImage(data, width, height, format == ImageFormat::RGB24 ? 3 : 4, bytes_per_row);
		api.SetSourceResolution(opt.dpi); // else Tesseract guesses it from the size of the type
	}

	bool IsReadBadly(int confidence) const {
		return processed && ReadsBadly(standing, confidence);
	}

	// Turns the page so that it reads better and returns by how many clockwise quarters. 0 when it cannot.
	int TurnBetter() {
		const int quads = BetterTurn(api, processed.get());
		if (quads != 0) {
			TurnPage(processed, quads);
			api.SetImage(processed.get());
		}
		return quads;
	}

	const Options &opt;
	TessCallGuard guard;
	const bool is_ready; // false when there is no model and the caller can do without
	tesseract::TessBaseAPI &api;
	ScopedTessVariables variables;
	PixHolder processed;
	Standing standing;
};

// Pull UTF-8 / HOCR / TSV from a TessBaseAPI that already has SetImage.
// HOCR/TSV use page_number 0 (single image). False when there is no reading.
bool FillTextFromApi(tesseract::TessBaseAPI &api, const std::string &format, TextResult &out) {
	out.format = format;
	if (!Recognize(api)) {
		return false;
	}
	char *buf = format == "hocr" ? api.GetHOCRText(0) : format == "tsv" ? api.GetTSVText(0) : api.GetUTF8Text();
	out.text = buf ? buf : "";
	delete[] buf;
	out.confidence = api.MeanTextConf();
	return true;
}

// The boxes in hocr and tsv belong to the picture as it was given, so only for text it may be turned.
TextResult ReadText(TesseractCall &call, const std::string &format) {
	TextResult out;
	if (FillTextFromApi(call.api, format, out) && format == "text" && call.IsReadBadly(out.confidence) &&
	    call.TurnBetter() != 0) {
		TextResult turned;
		FillTextFromApi(call.api, format, turned);
		if (ReadsClearlyBetter(turned.confidence, out.confidence)) {
			out = std::move(turned);
		}
	}
	return out;
}

TextResult RecognizeTesseractText(const unsigned char *data, int width, int height, int bytes_per_row,
                                  ImageFormat format, const Options &opt) {
	TesseractCall call(opt);
	if (!call.is_ready) {
		return TextResult();
	}
	call.SetBitmap(data, width, height, bytes_per_row, format);
	auto out = ReadText(call, "text");
	pdf_interrupt::Check();
	return out;
}

// Tesseract takes a short mark that stands alone for dirt, such as the "2" and the "1" in
// the quantity column of an invoice. Returns the marks as large as letters that are in none
// of the words it read, but beside one, joined into words.
std::vector<PixelRect> UnreadMarks(Pix *page, const std::vector<PixelRect> &read) {
	static constexpr size_t MOST_LETTERS = 4; // longer words are found, or are no words
	static constexpr size_t MOST_MARKS = 150; // a page with more is full of dirt or pictures
	std::vector<PixelRect> found;
	std::vector<int> heights;
	for (auto &word : read) {
		heights.push_back(word.Height());
	}
	if (heights.size() < 5) {
		return found;
	}
	const int line_height = Median(std::move(heights));
	const PixHolder ink(pixThresholdToBinary(page, 150));
	if (!ink) {
		return found;
	}
	for (auto &word : read) {
		pixRasterop(ink.get(), word.left - 2, word.top - 2, word.Width() + 4, word.Height() + 4, PIX_CLR, nullptr, 0,
		            0);
	}
	std::vector<PixelRect> letters;
	for (const auto &mark : PieceBoxes(ink.get())) {
		const int w = mark.Width(), h = mark.Height();
		if (2 * h >= line_height && 2 * h <= 3 * line_height && w <= 2 * line_height && 6 * w >= h) {
			letters.push_back(mark);
		}
	}
	std::sort(letters.begin(), letters.end(), [](const PixelRect &a, const PixelRect &b) { return a.left < b.left; });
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
		found[at].Add(letter);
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
std::string ReadMark(tesseract::TessBaseAPI &api, Pix *page, const PixelRect &mark, int &confidence) {
	const int margin = std::max(4, mark.Height() / 2);
	const PixHolder part(pixCreate(mark.Width() + 2 * margin, mark.Height() + 2 * margin, 8));
	if (!part) {
		return std::string();
	}
	l_uint32 paper = 255;
	pixGetPixel(page, std::max(0, mark.left - 2), std::max(0, mark.top - 2), &paper);
	pixSetAllGray(part.get(), static_cast<l_int32>(paper));
	pixRasterop(part.get(), margin - 1, margin - 1, mark.Width() + 2, mark.Height() + 2, PIX_SRC, page, mark.left - 1,
	            mark.top - 1);
	pixCopyResolution(part.get(), page);
	api.SetImage(part.get());
	std::string word;
	confidence = 0;
	if (Recognize(api)) {
		char *text = api.GetUTF8Text();
		word = text ? text : "";
		delete[] text;
		confidence = api.MeanTextConf();
	}
	word.erase(std::remove_if(word.begin(), word.end(), [](unsigned char c) { return c <= ' '; }), word.end());
	return word;
}

// A word in a box of the image Tesseract read, on the page of `frame`. Boxes
// read on a straightened or turned image go back to the page as rendered, so a
// word box still marks the same spot on the page (citations, redaction)
// whichever way the scan was fed.
Word WordOnPage(const ReadFrame &frame, double points, std::string text, float confidence, const PixelRect &box) {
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
	return word;
}

// A rule drawn down the page. It may lean a little where the page does not.
struct DownRule {
	double x_top, x_bottom;
	int top, bottom;

	double At(double y) const {
		return x_top + (x_bottom - x_top) * (y - top) / std::max(1, bottom - top);
	}
	double Middle() const {
		return 0.5 * (x_top + x_bottom);
	}
};

// One line of a cell in a column between two rules: the box of its letters, and
// the numbers of the marks it is made of.
struct CellLine {
	PixelRect box;
	std::vector<int> marks;
};

// The column of a table between two rules, when its lines stand so close that
// hardly any paper is between them. Tesseract reads two such lines as one.
struct TightColumn {
	DownRule left_rule, right_rule;
	PixelRect area; // around both, in pixels of the page
	Pieces marks;
	std::vector<CellLine> lines;
};

// The rules of at least an inch that run down the page, from left to right, and
// takes them out of the ink, so that a digit that touches one is free again.
std::vector<DownRule> TakeOutDownRules(Pix *ink, int dpi) {
	std::vector<DownRule> rules;
	const int gap = std::max(1, dpi / 50), thick = std::max(3, dpi / 18);
	const PixHolder joined = LongRuns(ink, false, std::max(8, dpi * 3 / 10), gap);
	const Pieces pieces(joined.get(), 8);
	for (size_t i = 0; i < pieces.boxes.size(); i++) {
		const int x = pieces.boxes[i].left, y = pieces.boxes[i].top;
		const int w = pieces.boxes[i].Width(), h = pieces.boxes[i].Height();
		if (h < dpi || w > thick + h / 30) {
			continue; // short, or a bar or a picture
		}
		const PixHolder piece = pieces.Picture(i);
		// Where the middle of the ink is in the first and the last tenth.
		double ends[2] = {x + 0.5 * w, x + 0.5 * w};
		for (const int end : {0, 1}) {
			double sum = 0, count = 0;
			for (int row = 0; row < h / 10; row++) {
				for (int column = 0; column < w; column++) {
					l_uint32 dot = 0;
					pixGetPixel(piece.get(), column, end ? h - 1 - row : row, &dot);
					sum += dot ? column : 0;
					count += dot;
				}
			}
			ends[end] = count > 0 ? x + sum / count : ends[end];
		}
		rules.push_back(DownRule {ends[0], ends[1], y, y + h});
		const PixHolder wide(pixDilateBrick(nullptr, piece.get(), 3, 1));
		if (wide) {
			pixRasterop(ink, x, y, w, h, PIX_SUBTRACT, wide.get(), 0, 0);
		}
	}
	std::sort(rules.begin(), rules.end(), [](const DownRule &a, const DownRule &b) { return a.Middle() < b.Middle(); });
	return rules;
}

// Whether a longer rule stands right beside this one.
bool IsHalfOfDoubleRule(const std::vector<DownRule> &rules, const DownRule &rule, int narrow) {
	return std::any_of(rules.begin(), rules.end(), [&](const DownRule &other) {
		return std::fabs(other.Middle() - rule.Middle()) < narrow && other.bottom - other.top > rule.bottom - rule.top;
	});
}

// Cuts the column into lines. Lines lean with the page and shift from cell to
// cell, so each letter is joined to the one on its left. False when the lines
// have paper between them.
bool FindTightLines(Pix *ink, int dpi, TightColumn &column) {
	static constexpr size_t FEWEST_LINES = 8;
	static constexpr double TIGHT = 1.45; // from line to line, in heights of a letter; single spacing has 1.7
	const auto &area = column.area;
	column.marks = Pieces(Cut(ink, area).get(), 8);
	auto marks = column.marks.boxes;
	std::vector<int> heights;
	for (auto &mark : marks) {
		const int w = mark.Width(), h = mark.Height();
		const double middle = area.left + mark.left + 0.5 * w, down = area.top + mark.top + 0.5 * h;
		if (middle < column.left_rule.At(down) || middle > column.right_rule.At(down)) {
			mark = PixelRect {0, 0, 0, 0}; // of the next column
			continue;
		}
		if (h >= dpi / 25 && h <= dpi / 6 && 6 * w >= h) {
			heights.push_back(h);
		}
	}
	if (heights.size() < 2 * FEWEST_LINES) {
		return false;
	}
	const int height = Median(std::move(heights));

	std::vector<int> by_left(marks.size());
	for (size_t i = 0; i < marks.size(); i++) {
		by_left[i] = static_cast<int>(i);
	}
	std::sort(by_left.begin(), by_left.end(), [&](int a, int b) { return marks[a].left < marks[b].left; });
	auto &lines = column.lines;
	std::vector<PixelRect> last; // the letter each line ends with so far
	for (const int i : by_left) {
		const auto &mark = marks[i];
		if (3 * mark.Height() < 2 * height || 2 * mark.Height() > 3 * height || 6 * mark.Width() < height) {
			continue;
		}
		int at = -1, most = 0;
		for (size_t n = 0; n < lines.size(); n++) {
			const int shared = std::min(mark.bottom, last[n].bottom) - std::max(mark.top, last[n].top);
			if (10 * shared > 6 * std::min(mark.Height(), last[n].Height()) && shared > most &&
			    mark.left - last[n].right < 2 * height) {
				at = static_cast<int>(n);
				most = shared;
			}
		}
		if (at < 0) {
			lines.push_back(CellLine {mark, {i}});
			last.push_back(mark);
			continue;
		}
		auto &line = lines[at];
		line.box.Add(mark);
		line.marks.push_back(i);
		last[at] = mark;
	}
	std::sort(lines.begin(), lines.end(), [](const CellLine &a, const CellLine &b) { return a.box.top < b.box.top; });
	if (lines.size() < FEWEST_LINES) {
		return false;
	}
	std::vector<int> steps;
	for (size_t n = 1; n < lines.size(); n++) {
		steps.push_back(lines[n].box.top - lines[n - 1].box.top);
	}
	const int step = Median(std::move(steps));
	if (step > TIGHT * height || step < 0.8 * height) {
		return false;
	}
	// The commas, and the signs in front. A comma hangs below its line, and
	// nothing small stands on top of one.
	for (size_t i = 0; i < marks.size(); i++) {
		const auto &mark = marks[i];
		if (mark.Height() == 0 || 3 * mark.Height() >= 2 * height ||
		    mark.Width() * mark.Height() < height * height / 60) {
			continue;
		}
		const int x = (mark.left + mark.right) / 2, y = (mark.top + mark.bottom) / 2;
		for (auto &line : lines) {
			if (x > line.box.left - 2 * height && x < line.box.right + height / 2 && y > line.box.top + height / 5 &&
			    y < line.box.bottom + height / 4) {
				line.marks.push_back(static_cast<int>(i));
				break;
			}
		}
	}
	for (auto &line : lines) {
		for (const int i : line.marks) {
			line.box.Add(marks[i]);
		}
	}
	return true;
}

static constexpr int LINE_MARGIN = 10; // pixels of paper around it

// The line alone on clean paper, twice as large and with soft edges, which
// small bold type needs.
PixHolder PictureOfLine(Pix *page, const TightColumn &column, const CellLine &line, int soften) {
	const int margin = LINE_MARGIN;
	const int width = line.box.Width() + 2 * margin, height = line.box.Height() + 2 * margin;
	const PixHolder mask(pixCreate(width, height, 1)), cell(pixCreate(width, height, 8));
	if (!mask || !cell) {
		return nullptr;
	}
	for (const int i : line.marks) {
		const auto &box = column.marks.boxes[i];
		const PixHolder mark = column.marks.Picture(i);
		pixRasterop(mask.get(), box.left - line.box.left + margin, box.top - line.box.top + margin, box.Width(),
		            box.Height(), PIX_PAINT, mark.get(), 0, 0);
	}
	const PixHolder wide(pixDilateBrick(nullptr, mask.get(), 3, 3));
	pixSetAllGray(cell.get(), 255);
	const int left = column.area.left + line.box.left - margin, top = column.area.top + line.box.top - margin;
	const PixHolder part = Cut(page, {left, top, left + width, top + height});
	if (!wide || !part || pixGetWidth(part.get()) != width || pixGetHeight(part.get()) != height) {
		return nullptr;
	}
	pixCombineMasked(cell.get(), part.get(), wide.get());
	PixHolder larger(pixScaleGrayLI(cell.get(), 2.0f, 2.0f));
	for (int pass = 0; larger && soften > 0 && pass < 2; pass++) {
		Replace(larger, pixBlockconv(larger.get(), soften, soften));
	}
	if (larger) {
		pixSetResolution(larger.get(), 2 * pixGetXRes(page), 2 * pixGetYRes(page));
	}
	return larger;
}

// A letter that was read as a 4, and what its ink looks like.
struct Four {
	enum Shape { CLOSED, OPEN, PLUS, UNCLEAR };
	size_t at; // in the text
	Shape shape;
};

struct LineRead {
	std::string text;
	int confidence = -1;
	std::vector<Four> fours;
};

// Whether the ink has what a 4 has: an eye, or a bar from edge to edge below
// its middle.
Four::Shape ShapeOfFour(Pix *mark) {
	static constexpr double EYE = 0.013; // of the box; the nick under the flag of a 1 is smaller
	static constexpr double BAR = 0.85;  // of the width
	const int width = pixGetWidth(mark), height = pixGetHeight(mark);
	const PixHolder framed(pixAddBorder(mark, 1, 0));
	const PixHolder paper(framed ? pixInvert(nullptr, framed.get()) : nullptr);
	const Pieces spots(paper.get(), 4);
	int eye = 0;
	for (size_t i = 0; i < spots.boxes.size(); i++) {
		if (spots.boxes[i].left > 0) { // the paper around the letter starts at 0
			l_int32 pixels = 0;
			pixCountPixels(spots.Picture(i).get(), &pixels, nullptr);
			eye = std::max(eye, static_cast<int>(pixels));
		}
	}
	if (eye >= EYE * width * height) {
		return Four::CLOSED;
	}
	// The longest row of ink at the middle, and where the bar of a 4 is.
	int middle = 0, lower = 0;
	for (int y = 4 * height / 10; y < 76 * height / 100; y++) {
		int dark = 0;
		for (int x = 0; x < width; x++) {
			l_uint32 dot = 0;
			pixGetPixel(mark, x, y, &dot);
			dark += static_cast<int>(dot);
		}
		auto &longest = 10 * y < 6 * height ? middle : lower;
		longest = std::max(longest, dark);
	}
	if (20 * width > 17 * height && 5 * width < 7 * height) {
		return middle > BAR * width ? Four::PLUS : Four::UNCLEAR;
	}
	// Two letters in one piece tell nothing.
	return lower >= BAR * width || width >= height ? Four::UNCLEAR : Four::OPEN;
}

// Alone in its line, the point of .048 is read as a minus, a quote or not at all. In a number the ink
// tells: a minus is flat, and a point is not.
void CorrectPoints(std::string &text, const TightColumn &column, const CellLine &line) {
	const auto is_digit = [](char c) {
		return std::isdigit(static_cast<unsigned char>(c)) || c == 'O';
	};
	const auto first = std::find_if(text.begin(), text.end(), is_digit);
	if (first == text.end() ||
	    std::any_of(text.begin(), text.end(), [](unsigned char c) { return std::isalpha(c) && c != 'O'; })) {
		return;
	}
	int first_digit = line.box.right;
	size_t dots = 0, bars = 0;
	std::vector<std::pair<int, bool>> specks; // where it begins, and whether it is flat
	for (const int i : line.marks) {
		const auto &mark = column.marks.boxes[i];
		const int x = mark.left, width = mark.Width(), height = mark.Height();
		if (2 * height >= line.box.Height()) {
			first_digit = std::min(first_digit, x);
		} else {
			const bool is_flat = 3 * height < line.box.Height() && 5 * width >= 8 * height;
			specks.emplace_back(x, is_flat);
			(is_flat ? bars : dots)++;
		}
	}
	bool has_point = false, has_minus = false;
	for (auto &mark : specks) {
		if (mark.first < first_digit) {
			(mark.second ? has_minus : has_point) = true;
		}
	}
	const std::string digits(first, text.end());
	if (has_point && digits.find_first_of(".,") == std::string::npos) {
		text = (has_minus ? "-." : ".") + digits;
		return;
	}
	// The same inside a number: 5-050.
	const size_t dash = text.find('-', static_cast<size_t>(first - text.begin()));
	if (dash != std::string::npos && dots > 0 && bars == 0 && dash + 1 < text.size() && is_digit(text[dash + 1]) &&
	    digits.find_first_of(".,") == std::string::npos) {
		text[dash] = '.';
	}
}

LineRead ReadCellLine(tesseract::TessBaseAPI &api, Pix *page, const TightColumn &column, const CellLine &line,
                      int soften) {
	LineRead read;
	const PixHolder cell = PictureOfLine(page, column, line, soften);
	if (!cell) {
		return read;
	}
	api.SetImage(cell.get());
	tesseract::ResultIterator *letters = Recognize(api) ? api.GetIterator() : nullptr;
	if (letters) {
		do {
			char *text = letters->Empty(tesseract::RIL_SYMBOL) ? nullptr : letters->GetUTF8Text(tesseract::RIL_SYMBOL);
			if (!text) {
				continue;
			}
			if (!read.text.empty() && letters->IsAtBeginningOf(tesseract::RIL_WORD)) {
				read.text += ' ';
			}
			if (std::string(text) == "4") {
				int left = 0, top = 0, right = 0, bottom = 0;
				letters->BoundingBox(tesseract::RIL_SYMBOL, &left, &top, &right, &bottom);
				const int x = (left + right) / 4 - LINE_MARGIN + line.box.left;
				int nearest = -1, best = 1 << 30;
				for (const int i : line.marks) {
					const auto &mark = column.marks.boxes[i];
					const int away = std::abs(mark.left + mark.Width() / 2 - x);
					if (2 * mark.Height() > line.box.Height() && away < best) {
						best = away;
						nearest = i;
					}
				}
				if (nearest >= 0) {
					read.fours.push_back({read.text.size(), ShapeOfFour(column.marks.Picture(nearest).get())});
				}
			}
			read.text += text;
			delete[] text;
		} while (letters->Next(tesseract::RIL_SYMBOL));
		read.confidence = HasGlyphs(read.text) ? api.MeanTextConf() : -1;
		CorrectPoints(read.text, column, line);
		delete letters;
	}
	return read;
}

// A number has no letter O in it, and no space beside its comma or after its sign.
void CorrectNumber(std::string &text) {
	size_t digits = 0;
	for (const unsigned char c : text) {
		digits += std::isdigit(c) ? 1 : 0;
		if (std::isalpha(c) && c != 'O' && c != 'o') {
			return;
		}
	}
	if (digits == 0) {
		return;
	}
	// What is left of a rule beside the number.
	while (text[0] == '|' || text[0] == ' ') {
		text.erase(0, 1);
	}
	std::replace(text.begin(), text.end(), 'O', '0');
	std::replace(text.begin(), text.end(), 'o', '0');
	// A plus read in pieces: +-, -+-, 4+.
	const size_t sign = text.find_first_not_of("+-4");
	const size_t plus = text.find('+');
	if (sign != std::string::npos && plus != std::string::npos && plus < sign) {
		text = "+" + text.substr(std::min(sign, text.find_last_of("+-") + 1));
	}
	for (size_t i = text.size() - 1; i-- > 1;) {
		const std::string before = ",.+-", after = ",.";
		if (text[i] == ' ' &&
		    (before.find(text[i - 1]) != std::string::npos || after.find(text[i + 1]) != std::string::npos)) {
			text.erase(i, 1);
		}
	}
}

// In small bold type a 1 with a long flag, and a plus, are read as a 4. Where
// the 4 of the page has an eye, one without it is none.
void CorrectFours(std::vector<std::pair<Word, std::vector<Four>>> &cells) {
	size_t others = 0, closed = 0;
	for (auto &cell : cells) {
		for (auto &four : cell.second) {
			(four.shape == Four::CLOSED ? closed : others)++;
		}
	}
	if (closed < 5 || 5 * closed < others) {
		return;
	}
	for (auto &cell : cells) {
		auto &text = cell.first.text;
		for (size_t i = cell.second.size(); i-- > 0;) {
			const auto &four = cell.second[i];
			if (four.shape == Four::PLUS && four.at > 0 && text[four.at - 1] == '+') {
				text.erase(four.at, 1); // the plus was read twice
				continue;
			}
			const bool is_sign = four.shape == Four::PLUS && four.at == 0 && text.size() > 1;
			if (!is_sign && four.shape != Four::OPEN) {
				continue;
			}
			text[four.at] = is_sign ? '+' : '1';
			if (is_sign && (text[1] == '-' || text[1] == '+')) {
				text.erase(1, 1); // the other half of the plus
			}
		}
	}
}

// Lines this close cannot be told apart once the table leans or was pasted together from parts, so
// that one half stands a little higher. Follows each row from a column to the next, and gives the
// upright boxes of a row one height.
class RowLevels {
public:
	void Add(std::vector<Word *> &column) {
		const double shift = MeanShift();
		columns++;
		for (Word *word : column) {
			auto &box = word->upright;
			Row *row = nullptr;
			double most = 0.5 * (box.y1 - box.y0);
			for (auto &other : rows) {
				const double shared = std::min(box.y1, other.y1) - std::max(box.y0, other.y0);
				if (shared > most) {
					most = shared;
					row = &other;
				}
			}
			if (!row) {
				rows.push_back(Row {box.y0, box.y1, box.y0 - shift, box.y1 - shift});
				row = &rows.back();
			}
			row->cells++;
			row->y0 = box.y0;
			row->y1 = box.y1;
			box.y0 = row->level_y0;
			box.y1 = row->level_y1;
		}
	}

	// The top of the first row that most columns have: the names of the columns are above it.
	double Top() const {
		double top = 0;
		for (auto &row : rows) {
			if (2 * row.cells >= columns) {
				top = std::max(top, row.level_y1);
			}
		}
		return top;
	}

	// The names of the rows, in front of the first column that was read again.
	void AddLabel(Word &word) const {
		auto &box = word.upright;
		const Row *row = nullptr;
		double most = 0.5 * (box.y1 - box.y0);
		for (auto &other : rows) {
			const double height = other.level_y1 - other.level_y0;
			const double shared = std::min(box.y1, other.level_y1) - std::max(box.y0, other.level_y0);
			if (shared > most && box.y1 - box.y0 < 2 * height) {
				most = shared;
				row = &other;
			}
		}
		if (row) {
			box.y0 = row->level_y0;
			box.y1 = row->level_y1;
		}
	}

private:
	struct Row {
		double y0, y1; // where the last column has it
		double level_y0, level_y1;
		size_t cells = 0;
	};
	std::vector<Row> rows;
	size_t columns = 0;

	double MeanShift() const {
		double sum = 0;
		for (auto &row : rows) {
			sum += row.y0 - row.level_y0;
		}
		return rows.empty() ? 0 : sum / static_cast<double>(rows.size());
	}
};

using CellLines = std::vector<std::pair<Word, std::vector<Four>>>;

struct ReadColumn {
	CellLines lines;
	Box area; // upright, from rule to rule
};

// Whether most lines of a column are numbers of two digits or more. The axis of a graph, a logo or
// a formula between two lines of a drawing can look like a tight column too.
bool HoldsNumbers(const CellLines &lines) {
	size_t numbers = 0;
	for (auto &line : lines) {
		size_t digits = 0, letters = 0;
		for (const unsigned char c : line.first.text) {
			digits += std::isdigit(c) ? 1 : 0;
			letters += std::isalpha(c) ? 1 : 0;
		}
		numbers += digits >= 2 && letters == 0;
	}
	return 10 * numbers >= 7 * lines.size() && numbers > 0;
}

// Reads the columns of numbers of one drawn table whose lines stand too close for the page reader
// again, each line alone. Adds the place of the table, if it is one, to `tables`. False when no such
// column is left to look at. The API has lost the page after that.
bool RereadTightTable(tesseract::TessBaseAPI &api, Pix *page, Pix *ink, const std::vector<DownRule> &rules,
                      std::vector<bool> &is_done, const ReadFrame &frame, int page_dpi, WordsResult &out,
                      std::vector<Box> &tables) {
	const double points = 72.0 / page_dpi;
	const int dpi = static_cast<int>(page_dpi * frame.scale);
	// Another table on the page, above or below the one at hand, gets a turn of its own.
	const auto are_beside = [](const DownRule &a, const DownRule &b) {
		return std::min(a.bottom, b.bottom) - std::max(a.top, b.top) > std::min(a.bottom - a.top, b.bottom - b.top) / 2;
	};
	std::vector<ReadColumn> columns;
	std::vector<size_t> around; // the rules in front of those columns
	const int narrow = dpi / 8; // two rules closer than this are one double rule
	for (size_t i = 0; i < rules.size(); i++) {
		if (is_done[i] || (!around.empty() && !are_beside(rules[i], rules[around.front()]))) {
			continue;
		}
		is_done[i] = true;
		size_t next = i + 1;
		while (next < rules.size() &&
		       (rules[next].Middle() - rules[i].Middle() < narrow ||
		        std::min(rules[i].bottom, rules[next].bottom) - std::max(rules[i].top, rules[next].top) < dpi)) {
			next++;
		}
		if (IsHalfOfDoubleRule(rules, rules[i], narrow) || next == rules.size() ||
		    rules[next].Middle() - rules[i].Middle() > 3 * dpi) {
			continue;
		}
		TightColumn column;
		column.left_rule = rules[i];
		column.right_rule = rules[next];
		column.area = PixelRect {static_cast<int>(std::min(rules[i].x_top, rules[i].x_bottom)),
		                         std::max(rules[i].top, rules[next].top),
		                         static_cast<int>(std::max(rules[next].x_top, rules[next].x_bottom)) + 1,
		                         std::min(rules[i].bottom, rules[next].bottom)};
		if (FindTightLines(ink, dpi, column)) {
			ReadColumn read;
			double sum = 0;
			for (auto &line : column.lines) {
				static constexpr int SURE = 90;
				LineRead best;
				for (const int soften : {1, 2, 3}) {
					auto next_read = ReadCellLine(api, page, column, line, soften);
					if (next_read.confidence > best.confidence) {
						best = std::move(next_read);
					}
					if (best.confidence >= SURE) {
						break;
					}
				}
				if (best.confidence < 0) {
					continue;
				}
				sum += best.confidence;
				const PixelRect box {column.area.left + line.box.left, column.area.top + line.box.top,
				                     column.area.left + line.box.right, column.area.top + line.box.bottom};
				read.lines.emplace_back(
				    WordOnPage(frame, points, std::move(best.text), static_cast<float>(best.confidence), box),
				    std::move(best.fours));
			}
			double before = 0, count = 0;
			read.area = WordOnPage(frame, points, "", 0,
			                       PixelRect {column.area.left, column.area.top + column.lines.front().box.top,
			                                  column.area.right, column.area.top + column.lines.back().box.bottom})
			                .upright;
			for (auto &word : out.words) {
				if (read.area.HoldsMiddleOf(word.upright)) {
					before += word.confidence;
					count++;
				}
			}
			if (HoldsNumbers(read.lines) && sum * count >= before * static_cast<double>(read.lines.size())) {
				around.push_back(i);
				columns.push_back(std::move(read));
			}
		}
	}
	if (around.empty()) {
		return false;
	}
	if (columns.size() < 2) {
		return true; // no table, but another one may follow
	}
	CellLines cells;
	RowLevels levels;
	for (auto &column : columns) {
		out.words.erase(std::remove_if(out.words.begin(), out.words.end(),
		                               [&](const Word &word) { return column.area.HoldsMiddleOf(word.upright); }),
		                out.words.end());
		std::vector<Word *> lines;
		for (auto &line : column.lines) {
			lines.push_back(&line.first);
		}
		levels.Add(lines);
		std::move(column.lines.begin(), column.lines.end(), std::back_inserter(cells));
	}
	// The rules of this table, and its upright box.
	const DownRule first = rules[around.front()];
	Box table {cells.front().first.upright};
	for (auto &cell : cells) {
		table.Add(cell.first.upright);
	}
	for (auto &rule : rules) {
		if (!IsHalfOfDoubleRule(rules, rule, narrow) && are_beside(rule, first)) {
			const int x = static_cast<int>(std::lround(rule.Middle()));
			const auto box = WordOnPage(frame, points, "", 0, PixelRect {x, rule.top, x, rule.bottom}).upright;
			out.rules.push_back({box.x0, box.y0, box.x0, box.y1});
			table.x0 = std::min(table.x0, box.x0);
			table.x1 = std::max(table.x1, box.x0);
		}
	}
	// Its edges, which tie the columns of names to those of numbers: a rule across that leans is not found.
	for (const double edge : {levels.Top() + 1, table.y0 - 1}) {
		out.rules.push_back({table.x0, edge, table.x1, edge});
	}
	// What the page reader made of the rules themselves.
	const Box around_table {table.x0 - 2, table.y0 - 2, table.x1 + 2, table.y1 + 2};
	const auto is_mark = [&](const Word &word) {
		return word.text.find_first_not_of("|[]{}()!") == std::string::npos && around_table.HoldsMiddleOf(word.upright);
	};
	out.words.erase(std::remove_if(out.words.begin(), out.words.end(), is_mark), out.words.end());
	for (auto &word : out.words) {
		if (word.upright.x1 < cells.front().first.upright.x1) {
			levels.AddLabel(word);
		}
	}
	CorrectFours(cells);
	for (auto &cell : cells) {
		CorrectNumber(cell.first.text);
		out.words.push_back(std::move(cell.first));
	}
	tables.push_back(Box {table.x0, table.y0, table.x1, levels.Top()});
	return true;
}

// The same for all such tables on the page. Returns where they are.
std::vector<Box> RereadTightTables(tesseract::TessBaseAPI &api, Pix *page, const ReadFrame &frame, int page_dpi,
                                   WordsResult &out) {
	std::vector<Box> tables;
	const PixHolder ink(pixThresholdToBinary(page, 150));
	if (!ink) {
		return tables;
	}
	const auto rules = TakeOutDownRules(ink.get(), static_cast<int>(page_dpi * frame.scale));
	std::vector<bool> is_done(rules.size(), false);
	const auto mode = api.GetPageSegMode();
	api.SetPageSegMode(tesseract::PSM_SINGLE_LINE);
	while (RereadTightTable(api, page, ink.get(), rules, is_done, frame, page_dpi, out, tables)) {
	}
	api.SetPageSegMode(mode);
	return tables;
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
	const double points = 72.0 / page_dpi;
	std::vector<PixelRect> read;
	auto add = [&](std::string text, float confidence, const PixelRect &box) {
		if (!HasGlyphs(text)) {
			return;
		}
		out.words.push_back(WordOnPage(frame, points, std::move(text), confidence, box));
	};
	do {
		char *text = words->Empty(tesseract::RIL_WORD) ? nullptr : words->GetUTF8Text(tesseract::RIL_WORD);
		if (!text) {
			continue;
		}
		PixelRect box {0, 0, 0, 0};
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
void AddRules(Pix *processed, const ReadFrame &frame, int page_dpi, const std::vector<Box> &known, WordsResult &read) {
	const double points = 72.0 / page_dpi;
	for (const Box &rule : FindRules(processed, static_cast<int>(page_dpi * frame.scale))) {
		const Box box = frame.Upright(static_cast<int>(rule.x0), static_cast<int>(rule.y0), static_cast<int>(rule.x1),
		                              static_cast<int>(rule.y1));
		const Box line {box.x0 * points, (frame.height - box.y1) * points, box.x1 * points,
		                (frame.height - box.y0) * points};
		// In a table that was read again its rules are known already.
		const double middle = 0.5 * (line.y0 + line.y1);
		if (std::any_of(known.begin(), known.end(), [&](const Box &table) {
			    return line.x0 > table.x0 - 2 && line.x1 < table.x1 + 2 && middle > table.y0 && middle < table.y1;
		    })) {
			continue;
		}
		read.rules.push_back(line);
	}
}

WordsResult RecognizeTesseractWords(const unsigned char *data, int width, int height, int bytes_per_row,
                                    ImageFormat format, const Options &opt) {
	WordsResult out;
	TesseractCall call(opt);
	if (!call.is_ready) {
		return out;
	}
	call.SetBitmap(data, width, height, bytes_per_row, format);
	auto &api = call.api;
	Pix *processed = call.processed.get();
	const auto &standing = call.standing;
	ReadFrame frame;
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
	if (const int quads = is_read && call.IsReadBadly(out.confidence) ? call.TurnBetter() : 0) {
		processed = call.processed.get();
		frame.turn = (frame.turn + 90 * quads) % 360;
		WordsResult turned;
		ReadWordsFromApi(api, frame, opt.dpi, recover ? processed : nullptr, turned);
		if (ReadsClearlyBetter(turned.confidence, out.confidence)) {
			out = std::move(turned);
		}
	}
	if (processed && !out.words.empty()) {
		std::vector<Box> tables;
		if (recover && is_read && frame.lean == 0) {
			tables = RereadTightTables(api, processed, frame, opt.dpi, out);
		}
		AddRules(processed, frame, opt.dpi, tables, out);
	}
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
	if (lower.empty() || lower == "auto" || lower == "default") {
		return Backend::Auto;
	}
	if (lower == "tesseract") {
		return Backend::Tesseract;
	}
	if (lower == "external" || lower == "plugin" || lower == "sota") {
		return Backend::External;
	}
	if (lower == "vision" || lower == "apple") {
		return Backend::Vision;
	}
	throw std::runtime_error(std::string(function) +
	                         ": ocr_backend must be 'auto', 'tesseract', 'vision' or 'external' (got '" + name + "')");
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
	case Backend::Auto:
		return "auto";
	case Backend::Tesseract:
	default:
		return "tesseract";
	}
}

// Reads the page in a photo from its flat picture, and puts the words back where they stand in
// the photo. Their upright boxes stay those of the flat page, at the top left of the photo.
static WordsResult ReadFlatPage(const FlatPage &flat, int height, const Options &opt) {
	const int flat_width = pixGetWidth(flat.pix.get()), flat_height = pixGetHeight(flat.pix.get());
	const auto pixels = RgbBytes(flat.pix.get());
	auto read = RecognizeWords(pixels.data(), flat_width, flat_height, flat_width * 3, ImageFormat::RGB24, opt);
	const double points = 72.0 / opt.dpi, lower = (height - flat_height) * points;
	for (auto &word : read.words) {
		const Box box = flat.InPhoto(
		    {word.x0 / points, flat_height - word.y1 / points, word.x1 / points, flat_height - word.y0 / points});
		word.x0 = box.x0 * points;
		word.x1 = box.x1 * points;
		word.y0 = (height - box.y1) * points;
		word.y1 = (height - box.y0) * points;
		word.upright.y0 += lower;
		word.upright.y1 += lower;
	}
	for (auto &rule : read.rules) {
		rule.y0 += lower;
		rule.y1 += lower;
	}
	return read;
}

// The engine that Auto reads with first: Vision where it is and knows the language.
static Options FirstReader(const Options &opt) {
	Options first = opt;
	// Settings of Tesseract mean Tesseract.
	const bool is_tesseracts = opt.psm != 3 || opt.oem != 3 || opt.smooth > 0 || !opt.config.empty() ||
	                           !opt.tessdata_dir.empty() || (!opt.vars.empty() && !AreVisionSettings(opt.vars));
	if (!is_tesseracts && VisionReads(opt.language)) {
		first.backend = Backend::Vision;
		// When macOS fails, Tesseract reads. A wrong setting is still an error.
		first.best_effort = opt.best_effort || opt.vars.empty();
	} else {
		first.backend = Backend::Tesseract;
	}
	return first;
}

// Whether a word is a number, or in the dictionary of the model that this thread has loaded.
static bool MakesSense(const std::string &word) {
	const auto from = word.find_first_not_of("\"'([{-+$.,|"), to = word.find_last_not_of("\"')]}.,:;!?%|-");
	if (from == std::string::npos || to == std::string::npos || to < from) {
		return false;
	}
	const std::string text = word.substr(from, to - from + 1);
	const bool is_number = text.find_first_of("0123456789") != std::string::npos &&
	                       text.find_first_not_of("0123456789.,:/-+%") == std::string::npos;
	return is_number || (text.size() >= 3 && TlsTess().api.IsValidWord(text.c_str()) > 0);
}

// Whether a word can have been written in Latin letters on a page in another script. Short words and capitals come out
// of any letters.
static bool IsNoLookAlike(const std::string &word) {
	const bool is_short = word.size() < 4 || word.find_first_of("abcdefghijklmnopqrstuvwxyz") == std::string::npos;
	return MakesSense(word) && (!is_short || word.find_first_of("0123456789") != std::string::npos);
}

// The share of the letters that Tesseract read on this thread that are in such words. On handwriting, drawings and
// other scripts it reads marks that are neither, and covers their ink all the same.
struct Sense {
	double known = 0, latin = 0, all = 0;
	void Add(const std::string &word) {
		const auto letters = static_cast<double>(word.size());
		all += letters;
		known += MakesSense(word) ? letters : 0;
		latin += IsNoLookAlike(word) && word.find_first_of("0123456789") == std::string::npos ? letters : 0;
	}
	double Share() const {
		return all > 0 ? known / all : 0;
	}
};

static Sense SenseOf(const WordsResult &read) {
	Sense sense;
	for (const auto &word : read.words) {
		sense.Add(word.text);
	}
	return sense;
}

static Sense SenseOf(const TextResult &read) {
	Sense sense;
	std::istringstream words(read.text);
	for (std::string word; words >> word;) {
		sense.Add(word);
	}
	return sense;
}

static void DropLookAlikes(WordsResult &read) {
	read.words.erase(std::remove_if(read.words.begin(), read.words.end(),
	                                [](const Word &word) { return !IsNoLookAlike(word.text); }),
	                 read.words.end());
}

static void DropLookAlikes(TextResult &read) {
	std::istringstream lines(read.text);
	read.text.clear();
	for (std::string line; std::getline(lines, line);) {
		std::istringstream words(line);
		std::string kept;
		for (std::string word; words >> word;) {
			if (IsNoLookAlike(word)) {
				kept += (kept.empty() ? "" : " ") + word;
			}
		}
		read.text += kept.empty() ? "" : kept + "\n";
	}
}

// Reads a page with Tesseract, in the language that its letters belong to when none was asked for. English makes
// letters that look alike out of Russian, and such text looks as if it were read. So a page that
// reads badly is looked at for its script, and read with the model for that. Without that model the look-alikes go,
// and the result says which model is missing.
template <class READ>
static auto ReadInItsScript(const std::function<PixHolder()> &picture, const Options &opt, const READ &read_with)
    -> decltype(read_with(opt)) {
	static constexpr double FEW = 30;
	// Look-alikes of ten scripts made up to a tenth of such words, and the worst faxes in English a third.
	static constexpr double HARDLY_LATIN = 0.2;
	static constexpr int READS_BADLY = 65;
	auto read = read_with(opt);
	if (!opt.any_language || read.confidence >= READS_BADLY || opt.format != "text") {
		return read;
	}
	const auto sense = SenseOf(read); // the dictionary is that of the model that has just read
	if (sense.all < FEW) {
		return read;
	}
	const PixHolder page = picture();
	const auto script = page ? FindScript(page.get()) : FoundScript();
	if (!script.model) {
		return read;
	}
	Options other = opt;
	other.any_language = false;
	other.language = std::string(script.model) + "+" + opt.language;
	if (ResolveTessdataDir(other.language, other.tessdata_dir).empty()) {
		other.language = script.model;
	}
	if (ModelExistsIn(ResolveTessdataDir(other.language, other.tessdata_dir), other.language)) {
		auto better = read_with(other);
		return ReadsClearlyBetter(better.confidence, read.confidence) ? better : read;
	}
	if (script.is_sure && sense.latin < HARDLY_LATIN * sense.all) {
		DropLookAlikes(read);
		read.missing_language = script.model;
	}
	return read;
}

// Tesseract, for what Vision left unread. The settings are Vision's.
static Options SecondReader(const Options &first) {
	Options second = first;
	second.backend = Backend::Tesseract;
	second.best_effort = true;
	second.vars.clear();
	return second;
}

// Reads with `first`, and where Vision found nothing with Tesseract.
template <class READ>
static TextResult ReadWithEither(const Options &first, READ read) {
	auto out = read(first);
	if (!HasGlyphs(out.text) && first.again && first.backend == Backend::Vision) {
		out = read(SecondReader(first));
	}
	return out;
}

TextResult RecognizeText(const unsigned char *data, int width, int height, int bytes_per_row, ImageFormat format,
                         const Options &opt) {
	FlatPage flat;
	if (FindFlatPage(data, width, height, bytes_per_row, format, opt, flat)) {
		const auto pixels = RgbBytes(flat.pix.get());
		const int flat_width = pixGetWidth(flat.pix.get());
		return RecognizeText(pixels.data(), flat_width, pixGetHeight(flat.pix.get()), flat_width * 3,
		                     ImageFormat::RGB24, opt);
	}
	if (opt.backend == Backend::Auto) {
		return ReadWithEither(FirstReader(opt), [&](const Options &reader) {
			return RecognizeText(data, width, height, bytes_per_row, format, reader);
		});
	}
	if (opt.backend == Backend::External) {
		return RecognizeExternal(data, width, height, bytes_per_row, format, opt);
	}
	auto read = opt.backend == Backend::Vision
	                ? RecognizeVisionText(data, width, height, bytes_per_row, format, opt)
	                : ReadInItsScript([&]() { return BufferToPix(data, width, height, bytes_per_row, format); }, opt,
	                                  [&](const Options &in) {
		                                  return RecognizeTesseractText(data, width, height, bytes_per_row, format, in);
	                                  });
	if (!HasGlyphs(read.text)) {
		if (const PixHolder grey = GreyPicture(data, width, height, bytes_per_row, format)) {
			ClearBed(grey.get(), opt.dpi);
			read.unread = UnreadShare(LetterMarks(grey.get(), opt.dpi), {});
		}
	}
	return read;
}

static WordsResult ReadWords(const unsigned char *data, int width, int height, int bytes_per_row, ImageFormat format,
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
			w.x1 = width * 72.0 / opt.dpi;
			w.y1 = height * 72.0 / opt.dpi;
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
		if (opt.preprocess && !read.words.empty()) {
			StraightenWords(read, data, width, height, bytes_per_row, format, opt.dpi);
		}
		const double page_width = width * 72.0 / opt.dpi, page_height = height * 72.0 / opt.dpi;
		for (auto &word : read.words) {
			word.upright = TurnBox(word.upright, read.rotation, page_width, page_height);
		}
		for (auto &rule : read.rules) {
			rule = TurnBox(rule, read.rotation, page_width, page_height);
		}
		LevelLines(read.words);
		return read;
	}
	return ReadInItsScript(
	    [&]() { return BufferToPix(data, width, height, bytes_per_row, format); }, opt,
	    [&](const Options &in) { return RecognizeTesseractWords(data, width, height, bytes_per_row, format, in); });
}

static size_t CountLetters(const WordsResult &read) {
	size_t letters = 0;
	for (const auto &word : read.words) {
		for (const unsigned char c : word.text) {
			letters += (c & 0xC0) != 0x80; // not the later bytes of a character
		}
	}
	return letters;
}

// Takes out the words that Tesseract read across the lines of the page, such as an upright stamp on a page that was
// turned. It reads nonsense there, and such tall boxes tie lines together. Returns whether there were any.
static bool DropWordsAcross(WordsResult &read) {
	const auto is_across = [](const Word &word) {
		return word.text.size() >= 3 && word.upright.y1 - word.upright.y0 > 2.5 * (word.upright.x1 - word.upright.x0);
	};
	std::vector<Box> strips;
	for (const auto &word : read.words) {
		if (is_across(word)) {
			const double length = word.upright.y1 - word.upright.y0;
			strips.push_back({word.upright.x0, word.upright.y0 - length, word.upright.x1, word.upright.y1 + length});
		}
	}
	// The scraps beside them are of the same writing.
	const auto is_scrap = [&](const Word &word) {
		static constexpr size_t SHORT = 4;
		return is_across(word) ||
		       (word.text.size() <= SHORT && std::any_of(strips.begin(), strips.end(), [&](const Box &strip) {
			        return strip.HoldsMiddleOf(word.upright);
		        }));
	};
	const bool any = !strips.empty();
	read.words.erase(std::remove_if(read.words.begin(), read.words.end(), is_scrap), read.words.end());
	return any;
}

// The letters that were read, each weighed with the confidence of its word.
static double SureLetters(const WordsResult &read) {
	double letters = 0;
	for (const auto &word : read.words) {
		letters += static_cast<double>(word.text.size()) * std::max(0.0F, word.confidence) / 100;
	}
	return letters;
}

static bool IsInside(const Word &word, const Box &area) {
	return area.HoldsMiddleOf({word.x0, word.y0, word.x1, word.y1});
}

// Takes out what Tesseract read where it was sure of little, and returns those words by the area they stood in.
static std::vector<std::pair<Box, std::vector<Word>>> TakeScraps(const std::vector<Box> &marks, WordsResult &read) {
	static constexpr float SURE = 80;
	std::vector<Word> sure;
	std::copy_if(read.words.begin(), read.words.end(), std::back_inserter(sure),
	             [](const Word &word) { return word.confidence >= SURE; });
	std::vector<std::pair<Box, std::vector<Word>>> scraps;
	for (const auto &area : UnreadAreas(marks, sure)) {
		const auto from = std::stable_partition(read.words.begin(), read.words.end(),
		                                        [&](const Word &word) { return !IsInside(word, area); });
		scraps.emplace_back(area, std::vector<Word>(from, read.words.end()));
		read.words.erase(from, read.words.end());
	}
	return scraps;
}

// What one engine makes of a part of the page that was cut out, in points of the page.
struct PartRead {
	std::vector<Word> words;
	double score = 0; // letters, weighed with the confidence
};

static PartRead ReadPart(Pix *part, int quads, double left, double lower, double points, const Options &opt) {
	static constexpr int LEAST_SURE_VISION = 45, LEAST_SURE_TESSERACT = 65;
	PartRead out;
	PixHolder turned(quads ? pixRotateOrth(part, quads) : pixClone(part));
	if (!turned) {
		return out;
	}
	const int width = pixGetWidth(turned.get()), height = pixGetHeight(turned.get());
	const auto pixels = RgbBytes(turned.get());
	turned.reset();
	auto read = ReadWords(pixels.data(), width, height, width * 3, ImageFormat::RGB24, opt);
	if (read.confidence < (read.backend_used == Backend::Vision ? LEAST_SURE_VISION : LEAST_SURE_TESSERACT)) {
		return out;
	}
	out.score = static_cast<double>(CountLetters(read)) * read.confidence;
	const double scale = opt.dpi / 72.0;
	for (auto &word : read.words) {
		int x0 = static_cast<int>(word.x0 * scale), x1 = static_cast<int>(word.x1 * scale);
		int y0 = height - static_cast<int>(word.y1 * scale), y1 = height - static_cast<int>(word.y0 * scale);
		UnturnBox(90 * quads, pixGetWidth(part), pixGetHeight(part), x0, y0, x1, y1);
		word.x0 = left + x0 * points;
		word.x1 = left + x1 * points;
		word.y0 = lower + (pixGetHeight(part) - y1) * points;
		word.y1 = lower + (pixGetHeight(part) - y0) * points;
		out.words.push_back(std::move(word));
	}
	return out;
}

// Reads the parts of the page again whose ink no word covers: each cut out, larger, without what was read already, and
// turned when its lines run up or down. Adds words and changes none. With `is_apart` they come after all others.
static void ReadLeftovers(Pix *grey, const std::vector<Box> &marks, const Options &first, bool is_apart,
                          WordsResult &read) {
	static constexpr size_t MOST_PARTS = 3;
	static constexpr double MARGIN = 6;              // points
	static constexpr int SMALL = 36, LONGEST = 6000; // pixels
	const int dpi = first.dpi, width = pixGetWidth(grey), height = pixGetHeight(grey);
	const double scale = dpi / 72.0;
	auto areas = UnreadAreas(marks, read.words);
	if (areas.size() > MOST_PARTS) {
		areas.resize(MOST_PARTS);
	}
	if (areas.empty()) {
		return;
	}
	const PixHolder page(pixCopy(nullptr, grey));
	if (!page) {
		return;
	}
	for (const auto &word : read.words) {
		BOX *box = boxCreate(static_cast<int>(word.x0 * scale), static_cast<int>(height - word.y1 * scale),
		                     static_cast<int>((word.x1 - word.x0) * scale) + 1,
		                     static_cast<int>((word.y1 - word.y0) * scale) + 1);
		pixSetInRectArbitrary(page.get(), box, 255);
		boxDestroy(&box);
	}
	int line = -1;
	for (const auto &word : read.words) {
		line = std::max(line, word.line);
	}
	double below = 0; // parts that stand another way than the page come after it
	for (const auto &area : areas) {
		pdf_interrupt::Check();
		const int x0 = std::max(0, static_cast<int>((area.x0 - MARGIN) * scale)),
		          x1 = std::min(width, static_cast<int>((area.x1 + MARGIN) * scale));
		const int y0 = std::max(0, static_cast<int>(height - (area.y1 + MARGIN) * scale)),
		          y1 = std::min(height, static_cast<int>(height - (area.y0 - MARGIN) * scale));
		PixHolder part = Cut(page.get(), {x0, y0, x1, y1});
		if (!part) {
			continue;
		}
		std::vector<Box> inside;
		std::vector<double> heights;
		for (const auto &mark : marks) {
			if (mark.x0 >= area.x0 && mark.x1 <= area.x1 && mark.y0 >= area.y0 && mark.y1 <= area.y1) {
				inside.push_back(mark);
				heights.push_back((mark.y1 - mark.y0) * scale);
			}
		}
		double larger = 1;
		if (Median(std::move(heights)) < SMALL && 2 * std::max(x1 - x0, y1 - y0) < LONGEST &&
		    Replace(part, pixScaleGrayLI(part.get(), 2.0f, 2.0f))) {
			larger = 2;
		}
		Options opt = first;
		opt.dpi = static_cast<int>(dpi * larger);
		opt.best_effort = true;
		const double points = 1.0 / (scale * larger), left = x0 / scale, lower = (height - y1) / scale;
		PartRead best;
		int turn = 0;
		const auto consider = [&](int quads, const Options &options, double better) {
			auto other = ReadPart(part.get(), quads, left, lower, points, options);
			if (other.score > better * best.score) {
				best = std::move(other);
				turn = 90 * quads;
			}
		};
		// The lines of a part that lies askew run neither way, so that one is read both ways.
		const bool is_sideways = LinesRunDown(part.get());
		if (!is_sideways || FindTilt(part.get()) != 0.0) {
			consider(0, opt, 1.0);
		}
		if (is_sideways) {
			consider(1, opt, 1.0);
			consider(3, opt, 1.0);
		}
		// As any language, and with the other engine, when there are fewer letters than marks.
		if (opt.backend == Backend::Vision && best.score < 60.0 * static_cast<double>(inside.size())) {
			if (opt.any_language) {
				Options any = opt;
				any.language = "auto";
				consider(turn / 90, any, 1.2);
			}
			consider(turn / 90, SecondReader(opt), 1.2);
		}
		// A part whose ink is still not in words is a picture or a drawing.
		const auto covered = static_cast<size_t>(
		    std::count_if(inside.begin(), inside.end(), [&](const Box &mark) { return IsRead(mark, best.words); }));
		if (best.words.empty() || 3 * covered < inside.size()) {
			continue;
		}
		const double page_width = width / scale, page_height = height / scale;
		const int base = line + 1;
		const double top = below - 20;
		for (auto &word : best.words) {
			word.line = word.line < 0 ? -1 : base + word.line;
			line = std::max(line, word.line);
			const Box here {word.x0, word.y0, word.x1, word.y1};
			if (turn == read.rotation && !is_apart) {
				word.upright = TurnBox(here, turn, page_width, page_height);
			} else {
				const Box stands = TurnBox(here, turn, page_width, page_height);
				const double tall = turn % 180 == 0 ? page_height : page_width;
				word.upright = Box {stands.x0, top + stands.y0 - tall, stands.x1, top + stands.y1 - tall};
				below = std::min(below, word.upright.y0);
			}
			read.words.push_back(std::move(word));
		}
	}
}

WordsResult RecognizeWords(const unsigned char *data, int width, int height, int bytes_per_row, ImageFormat format,
                           const Options &opt) {
	if (opt.backend == Backend::External) {
		return ReadWords(data, width, height, bytes_per_row, format, opt);
	}
	const PixHolder grey = GreyPicture(data, width, height, bytes_per_row, format);
	std::vector<Box> marks;
	if (grey) {
		ClearBed(grey.get(), opt.dpi);
		marks = LetterMarks(grey.get(), opt.dpi);
	}
	FlatPage flat;
	if (FindFlatPage(data, width, height, bytes_per_row, format, opt, flat)) {
		auto read = ReadFlatPage(flat, height, opt);
		if (opt.backend == Backend::Auto && opt.again && grey) {
			// What stands beside that page, such as a stamp on the black around it.
			const double scale = opt.dpi / 72.0;
			marks.erase(std::remove_if(marks.begin(), marks.end(),
			                           [&](const Box &mark) {
				                           return flat.Holds(0.5 * (mark.x0 + mark.x1) * scale,
				                                             height - 0.5 * (mark.y0 + mark.y1) * scale);
			                           }),
			            marks.end());
			ReadLeftovers(grey.get(), read.words.empty() ? LetterMarks(grey.get(), opt.dpi, true) : marks,
			              FirstReader(opt), true, read);
		}
		return read;
	}
	const auto read_with = [&](const Options &options) {
		auto read = ReadWords(data, width, height, bytes_per_row, format, options);
		read.unread = UnreadShare(marks, read.words);
		return read;
	};
	if (opt.backend != Backend::Auto) {
		return read_with(opt);
	}
	// What may stay unread, and how much more the other engine has to offer. Found on pages whose text is known.
	static constexpr double LITTLE = 0.1, MORE = 1.1;
	static constexpr int SURE_ENOUGH = 70;
	static constexpr double MOSTLY_WORDS = 0.7;
	const Options first = FirstReader(opt);
	WordsResult best = read_with(first);
	if (!opt.again || !grey) {
		return best;
	}
	if (!best.missing_language.empty()) {
		return best; // the parts would be read as look-alikes too
	}
	const auto is_read = [&]() {
		return best.unread <= LITTLE && !best.words.empty();
	};
	if (!is_read() && first.backend == Backend::Vision && opt.any_language && !marks.empty()) {
		const auto script = FindScript(grey.get());
		if (script.model && VisionReads(script.model)) {
			Options other = first;
			other.language = script.model;
			auto read = read_with(other);
			if (CountLetters(read) > CountLetters(best)) {
				best = std::move(read);
			}
		}
	}
	if (is_read() && first.backend == Backend::Vision) {
		return best;
	}
	if (first.backend == Backend::Vision && !marks.empty()) {
		WordsResult other = read_with(SecondReader(first));
		if ((other.confidence >= SURE_ENOUGH || SenseOf(other).Share() >= MOSTLY_WORDS) &&
		    static_cast<double>(CountLetters(other)) >= MORE * static_cast<double>(CountLetters(best))) {
			best = std::move(other);
		}
	}
	const bool is_across = best.backend_used == Backend::Tesseract && DropWordsAcross(best);
	if (best.backend_used == Backend::Tesseract && best.unread > LITTLE) {
		// A part that lies askew on the page comes out as scraps. Without them it is cut out whole, and read straight.
		WordsResult sure = best;
		auto scraps = TakeScraps(marks, sure);
		const size_t kept = sure.words.size();
		if (kept < best.words.size()) {
			ReadLeftovers(grey.get(), marks, first, false, sure);
			for (auto &part : scraps) {
				const bool is_read_again =
				    std::any_of(sure.words.begin() + static_cast<std::ptrdiff_t>(kept), sure.words.end(),
				                [&](const Word &word) { return IsInside(word, part.first); });
				if (!is_read_again) {
					std::move(part.second.begin(), part.second.end(), std::back_inserter(sure.words));
				}
			}
			if (SureLetters(sure) > MORE * SureLetters(best)) {
				sure.unread = UnreadShare(marks, sure.words);
				return sure;
			}
		}
	}
	if (is_across || best.unread > LITTLE) {
		ReadLeftovers(grey.get(), marks, first, false, best);
		best.unread = UnreadShare(marks, best.words);
	}
	if (best.words.empty()) {
		// Not a word so far: perhaps the only print is very small, such as a stamp at the edge.
		ReadLeftovers(grey.get(), LetterMarks(grey.get(), opt.dpi, true), first, false, best);
	}
	return best;
}

PdfResult RenderSearchablePdf(const unsigned char *data, int width, int height, int bytes_per_row, ImageFormat format,
                              const std::string &output_base, const Options &opt) {
	PdfResult out;
	TesseractCall call(opt);
	if (!call.is_ready) {
		return out;
	}
	auto &api = call.api;
	call.SetBitmap(data, width, height, bytes_per_row, format, false);
	bool rendered = Recognize(api);
	const int confidence = rendered ? api.MeanTextConf() : 0;
	int quads = 0;
	if (rendered && call.IsReadBadly(confidence)) {
		quads = call.TurnBetter();
		if (quads != 0 && (!Recognize(api) || !ReadsClearlyBetter(api.MeanTextConf(), confidence))) {
			TurnPage(call.processed, 4 - quads);
			quads = 0;
		}
		if (quads == 0) {
			api.SetImage(call.processed.get()); // the renderer needs the reading of the whole page
			rendered = Recognize(api);
		}
	}
	out.rotation = (call.standing.turn + 90 * quads) % 360;
	const std::string &datadir = TlsTess().datapath;
	if (!rendered || !RenderTesseractPdf(api, output_base, datadir)) {
		pdf_interrupt::Check();
		std::string message = "pdf_ocr: Tesseract's PDF renderer could not write the text layer";
		if (!std::ifstream(datadir + "/pdf.ttf").good()) {
			message += "; pdf.ttf is missing from tessdata ('" + datadir + "')";
		}
		throw std::runtime_error(message);
	}
	out.confidence = api.MeanTextConf();
	if (opt.any_language && out.confidence < ORIENTATION_RETRY_BELOW_CONFIDENCE) {
		// Perhaps the letters are not English ones. See ReadInItsScript.
		const PixHolder page =
		    call.processed ? std::move(call.processed) : BufferToPix(data, width, height, bytes_per_row, format);
		const auto script = page ? FindScript(page.get()) : FoundScript();
		Options other = opt;
		other.any_language = false;
		other.language = script.model ? std::string(script.model) + "+" + opt.language : opt.language;
		if (script.model && ModelExistsIn(ResolveTessdataDir(other.language, other.tessdata_dir), other.language)) {
			api.Clear();
			const auto better = RenderSearchablePdf(data, width, height, bytes_per_row, format, output_base, other);
			if (!ReadsClearlyBetter(better.confidence, out.confidence)) {
				other.language = opt.language;
				return RenderSearchablePdf(data, width, height, bytes_per_row, format, output_base, other);
			}
			return better;
		}
	}
	if (auto *ri = api.GetIterator()) {
		do {
			if (!ri->Empty(tesseract::RIL_WORD)) {
				out.words++;
			}
		} while (ri->Next(tesseract::RIL_WORD));
		delete ri;
	}
	pdf_interrupt::Check();
	return out;
}

// The picture as a PNG, which every server reads.
static std::string AsPng(const unsigned char *data, size_t size) {
	static const unsigned char SIGNATURE[] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n'};
	if (size >= sizeof(SIGNATURE) && std::equal(std::begin(SIGNATURE), std::end(SIGNATURE), data)) {
		return std::string(reinterpret_cast<const char *>(data), size);
	}
	const PixHolder picture = ReadPicture(data, size);
	const std::string png = picture ? EncodePng(picture.get()) : std::string();
	if (png.empty()) {
		throw std::runtime_error("could not decode image BLOB (expected PNG/JPEG/etc. readable by leptonica)");
	}
	return png;
}

static TextResult TesseractTextOfBlob(const unsigned char *data, size_t size, const Options &opt) {
	const bool only_text = opt.format == "text";
	// leptonica owns the decoder (PNG/JPEG/TIFF/…); no poppler dependency here.
	PixHolder pix = ReadPicture(data, size);
	if (!pix) {
		if (opt.best_effort) {
			return TextResult();
		}
		throw std::runtime_error("could not decode image BLOB "
		                         "(expected PNG/JPEG/etc. readable by leptonica, e.g. from pdf_render)");
	}

	TesseractCall call(opt);
	if (!call.is_ready) {
		return TextResult();
	}
	// Prefer embedded resolution when present; otherwise stamp dpi for preprocess.
	if (pixGetXRes(pix.get()) <= 0 || pixGetYRes(pix.get()) <= 0) {
		pixSetResolution(pix.get(), opt.dpi, opt.dpi);
	}
	// The boxes in hocr and tsv belong to the picture as it was given, so it is not turned
	// and keeps its size.
	FlatPage flat;
	if (only_text && opt.preprocess && FindFlatPage(pix.get(), flat)) {
		pix = std::move(flat.pix);
		pixSetResolution(pix.get(), opt.dpi, opt.dpi);
	}
	call.SetPicture(pix.get(), true, only_text && LettersShowStanding(opt), only_text);
	pix.reset();
	auto out = ReadText(call, opt.format);
	pdf_interrupt::Check();
	return out;
}

TextResult RecognizeImageBlob(const unsigned char *data, size_t size, const Options &opt) {
	if (size == 0) {
		// The callers put the name of the function in front.
		throw std::runtime_error("empty image BLOB");
	}
	if (opt.backend == Backend::External) {
		if (!opt.read_png) {
			throw std::runtime_error(
			    "backend 'external' needs endpoint: 'http://127.0.0.1:8080/v1/chat/completions', the "
			    "address of a server with a vision model");
		}
		TextResult out;
		out.backend_used = Backend::External;
		out.text = opt.read_png(AsPng(data, size));
		return out;
	}
	if (opt.backend == Backend::Auto) {
		Options first = FirstReader(opt);
		if (opt.format != "text") {
			first.backend = Backend::Tesseract;
		}
		return ReadWithEither(first, [&](const Options &reader) { return RecognizeImageBlob(data, size, reader); });
	}
	if (opt.backend == Backend::Vision) {
		return RecognizeVisionImageBlob(data, size, opt);
	}
	return ReadInItsScript([&]() { return ReadPicture(data, size); }, opt,
	                       [&](const Options &in) { return TesseractTextOfBlob(data, size, in); });
}

std::string StraightenPhoto(const unsigned char *data, size_t size) {
	const PixHolder photo = ReadPicture(data, size);
	if (!photo) {
		throw std::runtime_error("could not decode image BLOB (expected e.g. PNG, JPEG or TIFF)");
	}
	FlatPage flat;
	return FindFlatPage(photo.get(), flat) ? EncodePng(flat.pix.get()) : std::string();
}

// An encoded picture in grey, or null when it does not decode.
static PixHolder ReadGrey(const unsigned char *data, size_t size) {
	const PixHolder picture = ReadPicture(data, size);
	return PixHolder(picture ? pixConvertTo8(picture.get(), 0) : nullptr);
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

// As ImageTilt. Changes the picture.
static double PageTilt(PixHolder &grey) {
	if (!grey || pixGetWidth(grey.get()) < 16 || pixGetHeight(grey.get()) < 16) {
		return 0.0;
	}
	EvenPaper(grey);
	const double tilt = FindTilt(grey.get());
	if (tilt != 0.0) {
		return tilt;
	}
	// The lines of a page that lies on its side run from top to bottom.
	const PixHolder turned(pixRotateOrth(grey.get(), 1));
	return turned ? FindTilt(turned.get()) : 0.0;
}

double ImageTilt(const unsigned char *data, size_t size) {
	PixHolder grey = ReadGrey(data, size);
	return PageTilt(grey);
}

ImageQuality MeasureImage(const unsigned char *data, size_t size) {
	PixHolder grey = ReadGrey(data, size);
	if (!grey) {
		throw std::runtime_error("could not decode image BLOB (expected e.g. PNG, JPEG or TIFF)");
	}
	ImageQuality quality;
	quality.width = pixGetWidth(grey.get());
	quality.height = pixGetHeight(grey.get());
	if (quality.width >= 16 && quality.height >= 16) {
		quality.sharpness = std::min(Sharpness(grey.get(), true), Sharpness(grey.get(), false));
	}
	quality.tilt = PageTilt(grey);
	return quality;
}

} // namespace pdf_ocr
