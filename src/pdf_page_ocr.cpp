// OCR of one page, and when a page needs it.
#include "pdf_page_ocr.hpp"
#include "logical_order.hpp"
#include "pdf_layout.hpp"
#include "pdf_options.hpp"
#include "pdf_table_grid.hpp"

namespace duckdb {
namespace pdf {

//===--------------------------------------------------------------------===//
// OCR bridge — poppler render (this TU) + tesseract/leptonica (ocr_ops TU)
//===--------------------------------------------------------------------===//

pdf_ocr::ImageFormat PopplerFormatToOcr(poppler::image::format_enum fmt) {
	if (fmt == poppler::image::format_rgb24) {
		return pdf_ocr::ImageFormat::RGB24;
	}
	return pdf_ocr::ImageFormat::ARGB32;
}

pdf_ocr::Options MakeOcrOptions(const PdfOptions &po, bool best_effort) {
	pdf_ocr::Options o;
	o.language = po.ocr_language;
	o.dpi = po.ocr_dpi;
	o.smooth = po.ocr_smooth;
	o.psm = po.ocr_psm;
	o.oem = po.ocr_oem;
	o.tessdata_dir = po.tessdata_dir;
	o.preprocess = po.ocr_preprocess;
	o.best_effort = best_effort;
	o.again = po.ocr_retry;
	o.any_language = !po.ocr_language_was_given;
	o.backend = pdf_ocr::BackendFromString(po.ocr_backend, po.function.c_str());
	o.external_plugin = po.ocr_plugin;
	o.read_png = po.read_png;
	o.vars = po.ocr_vars;
	o.config = po.ocr_config;
	return o;
}

poppler::image RenderPageForOcr(poppler::page *page, int dpi) {
	PopplerDocGuard poppler_guard;
	PreparePopplerForRendering();
	poppler::page_renderer renderer;
	renderer.set_render_hint(poppler::page_renderer::antialiasing, true);
	renderer.set_render_hint(poppler::page_renderer::text_antialiasing, true);
	return renderer.render_page(page, dpi, dpi);
}

int32_t OcrDpi(const PdfPage &page, const PdfOptions &po) {
	// The longer side of an 11 by 17 inch page at 300 dpi. A page up to that size is always read at it.
	constexpr double ENOUGH_PIXELS = 5100;
	PopplerDocGuard poppler_guard;
	const auto rect = page->page_rect();
	const double inches = std::max(rect.width(), rect.height()) / 72.0;
	if (po.ocr_dpi_was_given || inches * po.ocr_dpi <= ENOUGH_PIXELS) {
		return po.ocr_dpi;
	}
	const double scan_dpi = page.ScanDotsPerInch();
	if (scan_dpi <= 0) {
		return po.ocr_dpi;
	}
	return static_cast<int32_t>(std::min<double>(po.ocr_dpi, std::ceil(std::max(scan_dpi, ENOUGH_PIXELS / inches))));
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

bool NativeLayerIsAStampOverAScan(const PdfPage &page, const std::vector<pdf_page::Word> &boxes) {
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
	if (!page.ShowsMoreThanText()) {
		return false;
	}
	poppler::image img = RenderPageForOcr(page.get(), STAMP_PROBE_DPI);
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

bool TextLayerIsUnreadable(const GlyphTally &t) {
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

GlyphTally TallyBoxes(const std::vector<pdf_page::Word> &boxes) {
	GlyphTally t;
	for (auto &b : boxes) {
		auto bt = TallyGlyphs(b.text);
		t.readable += bt.readable;
		t.unreadable += bt.unreadable;
	}
	return t;
}

size_t ReadableWordCount(const std::vector<pdf_page::Word> &boxes) {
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

static size_t AlphanumericWordCount(const std::vector<pdf_page::Word> &boxes) {
	size_t count = 0;
	for (auto &box : boxes) {
		count += AlphanumericWordCount(box.text);
	}
	return count;
}

static constexpr size_t AUTO_OCR_MIN_CONTENT_WORDS = 10;

bool AutoOcrWantsPage(const PdfPage &page, const std::vector<pdf_page::Word> &boxes) {
	if (TextLayerIsUnreadable(TallyBoxes(boxes))) {
		return true;
	}
	// A short page is not a scan. There must be something on it that is not text.
	return AlphanumericWordCount(boxes) < AUTO_OCR_MIN_CONTENT_WORDS ? page.ShowsMoreThanText()
	                                                                 : NativeLayerIsAStampOverAScan(page, boxes);
}

bool AutoOcrWantsPageText(const PdfPage &page, const string &native) {
	if (TextLayerIsUnreadable(TallyGlyphs(native))) {
		return true;
	}
	if (AlphanumericWordCount(native) < AUTO_OCR_MIN_CONTENT_WORDS) {
		return page.ShowsMoreThanText();
	}
	if (native.size() > STAMP_PROBE_MAX_TEXT_BYTES) {
		return false;
	}
	return NativeLayerIsAStampOverAScan(page, MergeSpacelessBoxes(page.Words()));
}

size_t GlyphCount(const string &s) {
	size_t n = 0;
	for (unsigned char c : s) {
		if (!std::isspace(c)) {
			n++;
		}
	}
	return n;
}

size_t ReadableGlyphCount(const string &s) {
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
		pdf_interrupt::Check(); // a cancelled query looks like a failure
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
		pdf_interrupt::Check(); // a cancelled query looks like a failure
		throw IOException("%s", string(e.what()));
	}
}

bool LoadWordsForPage(const PdfPage &page, const PdfOptions &opt, std::vector<pdf_page::Word> &boxes,
                      pdf_ocr::WordsResult &ocr) {
	boxes.clear();
	ocr = pdf_ocr::WordsResult();
	if (opt.force_ocr) {
		// Probe native first so best_effort can stay false on image-only pages
		// (loud missing-model error under explicit ocr:=true).
		boxes = MergeSpacelessBoxes(page.Words());
		const bool has_native = !boxes.empty();
		ocr = OcrPageWords(page, opt, /*best_effort=*/has_native);
		if (!ocr.words.empty()) {
			boxes.clear();
			return true;
		}
		return false;
	}
	boxes = MergeSpacelessBoxes(page.Words());
	if (!opt.auto_ocr || !AutoOcrWantsPage(page, boxes)) {
		return false;
	}
	ocr = OcrPageWords(page, opt, /*best_effort=*/true);
	// Over a stamp, OCR wins only when it read more than the stamp itself.
	if (ocr.words.size() <= ReadableWordCount(boxes)) {
		ocr.words.clear();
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
static bool RetryAtDoubleDpi(const PdfOptions &po, pdf_ocr::Backend reader, int confidence) {
	return po.ocr_retry && reader == pdf_ocr::Backend::Tesseract && confidence < 55 && po.ocr_dpi < 400;
}

std::vector<pdf_page::Rule> RulesOnScan(const pdf_ocr::WordsResult &read) {
	std::vector<pdf_page::Rule> rules;
	for (const auto &box : read.rules) {
		pdf_page::Rule rule;
		rule.x0 = box.x0;
		rule.y0 = box.y0;
		rule.x1 = box.x1;
		rule.y1 = box.y1;
		rules.push_back(rule);
	}
	return rules;
}

// The tables drawn with lines on a scan, each a row per line of text. `table_of` gets the
// table of each word, or -1.
static std::vector<LayoutWord> DrawnTables(const std::vector<LayoutWord> &words,
                                           const std::vector<pdf_page::Rule> &rules, std::vector<int> &table_of) {
	std::vector<LayoutWord> tables;
	table_of.assign(words.size(), -1);
	for (const auto &table : ReconstructTableGrids(words, rules)) {
		if (!table.is_ruled || table.cells.empty() || table.cells.front().size() < 2) {
			continue;
		}
		LayoutWord block;
		block.is_table = true;
		block.x0 = table.x0;
		block.y0 = table.y0;
		block.x1 = table.x1;
		block.y1 = table.y1;
		for (const auto &row : table.cells) {
			string line;
			for (auto cell : row) {
				std::replace(cell.begin(), cell.end(), '\n', ' ');
				line += (line.empty() || cell.empty() ? "" : " ") + cell;
			}
			block.text += (line.empty() || block.text.empty() ? "" : "\n") + line;
		}
		for (size_t i = 0; i < words.size(); i++) {
			if (table_of[i] < 0 && table.Contains(words[i].x0, words[i].y0, words[i].x1, words[i].y1)) {
				table_of[i] = static_cast<int>(tables.size());
			}
		}
		tables.push_back(std::move(block));
	}
	return tables;
}

// The text in the order an engine read it, but for what lines on the page tie together: the
// cells of a drawn table come row by row, each row a line, and what is written on a line comes
// after the label in front of that line.
static string TextWithDrawnRows(const std::vector<LayoutWord> &words, const std::vector<int> &line_of,
                                const std::vector<pdf_page::Rule> &rules) {
	std::vector<int> table_of;
	const auto tables = DrawnTables(words, rules, table_of);
	std::vector<bool> is_written(tables.size(), false);

	// The lines, with the box of each.
	struct Line {
		string text;
		double x0, y0, x1, y1;
		int table, answer = -1;
		bool is_answer = false;
	};
	std::vector<Line> lines;
	for (size_t i = 0; i < words.size(); i++) {
		const auto &word = words[i];
		if (i == 0 || line_of[i] != line_of[i - 1] || table_of[i] != table_of[i - 1]) {
			lines.push_back({word.text, word.x0, word.y0, word.x1, word.y1, table_of[i]});
			continue;
		}
		auto &line = lines.back();
		line.text += " " + word.text;
		line.x0 = MinValue(line.x0, word.x0);
		line.y0 = MinValue(line.y0, word.y0);
		line.x1 = MaxValue(line.x1, word.x1);
		line.y1 = MaxValue(line.y1, word.y1);
	}
	for (const auto &rule : rules) {
		if (!rule.Horizontal()) {
			continue;
		}
		// What stands on the rule, and the nearest thing before its start at that height.
		int answer = -1, label = -1;
		for (size_t i = 0; i < lines.size(); i++) {
			const auto &line = lines[i];
			const double height = line.y1 - line.y0;
			if (line.table >= 0 || line.y1 < rule.y0 - 0.6 * height || line.y0 > rule.y0 - 0.5 * height) {
				continue;
			}
			if (line.x0 >= rule.x0 - 0.5 * height && line.x1 <= rule.x1 + 0.5 * height) {
				answer = answer < 0 ? static_cast<int>(i) : -2; // two things on a rule are no answer
			} else if (line.x1 <= rule.x0 + 0.5 * height && (label < 0 || line.x1 > lines[label].x1)) {
				label = static_cast<int>(i);
			}
		}
		if (answer >= 0 && label >= 0 && !lines[answer].is_answer && lines[label].answer < 0) {
			lines[label].answer = answer;
			lines[answer].is_answer = true;
		}
	}
	string text;
	for (const auto &line : lines) {
		if (line.table >= 0) {
			text += is_written[line.table] ? "" : tables[line.table].text + "\n";
			is_written[line.table] = true;
		} else if (!line.is_answer) {
			text += line.text;
			for (int next = line.answer; next >= 0; next = lines[next].answer) {
				text += " " + lines[next].text;
			}
			text += "\n";
		}
	}
	return text;
}

// The words of a scan, put into lines and columns the way the words of a text page are.
// Tesseract's own text follows the blocks it cut the page into, which splits a table without
// rules into columns: every description of an invoice first, and the amounts at the end.
// Vision's does the same, but it tells columns of text apart better than their boxes do. So it
// stays, unless its lines are the cells of rows.
static pdf_ocr::TextResult OcrPageLaidOut(const PdfPage &page, const PdfOptions &po, bool best_effort,
                                          int32_t *dpi_used) {
	const auto read = OcrPageWords(page, po, best_effort, dpi_used);
	std::vector<LayoutWord> words;
	words.reserve(read.words.size());
	for (auto &word : read.words) {
		words.push_back(LayoutWordFromOcr(word));
	}
	std::vector<int> line_of;
	for (auto &word : read.words) {
		if (word.line >= 0) {
			line_of.push_back(word.line);
		}
	}
	if (!words.empty() && line_of.size() == words.size() && !LayoutScanHasRows(words, line_of)) {
		pdf_ocr::TextResult out;
		out.text = TextWithDrawnRows(words, line_of, RulesOnScan(read));
		out.confidence = read.confidence;
		out.backend_used = read.backend_used;
		out.unread = read.unread;
		out.missing_language = read.missing_language;
		return out;
	}
	// The layout looks for columns of text and would part a drawn table between its own.
	std::vector<int> table_of;
	auto tables = DrawnTables(words, RulesOnScan(read), table_of);
	if (!tables.empty()) {
		for (size_t i = 0; i < words.size(); i++) {
			if (table_of[i] < 0) {
				tables.push_back(std::move(words[i]));
			}
		}
		words = std::move(tables);
	}
	auto size = PageDisplayDimensions(*page);
	if (read.rotation % 180 != 0) {
		std::swap(size.first, size.second);
	}
	pdf_ocr::TextResult out;
	out.text = LayoutPageText(words, size.first, size.second);
	out.confidence = read.confidence;
	out.backend_used = read.backend_used;
	out.unread = read.unread;
	out.missing_language = read.missing_language;
	return out;
}

pdf_ocr::TextResult OcrPageResult(const PdfPage &page, const PdfOptions &po, bool best_effort, int32_t *dpi_used) {
	auto opt = MakeOcrOptions(po, best_effort);
	// Chinese and Japanese have no spaces to tell the columns of a page from its text by. The
	// second pair of names is Vision's.
	bool has_spaces = true;
	for (const char *without : {"chi", "jpn", "zh", "ja"}) {
		has_spaces = has_spaces && opt.language.rfind(without, 0) != 0;
	}
	if (opt.backend != pdf_ocr::Backend::External && LayoutIsAuto(po.layout) && has_spaces) {
		return OcrPageLaidOut(page, po, best_effort, dpi_used);
	}
	auto [first, dpi] = OcrAtCandidateDpis<pdf_ocr::TextResult>(page, po, [&](int32_t candidate_dpi) {
		auto dpi_opt = opt;
		dpi_opt.dpi = candidate_dpi;
		return OcrBitmapText(RenderPageForOcr(page.get(), candidate_dpi), dpi_opt);
	});
	if (dpi_used)
		*dpi_used = dpi;
	if (po.ocr_dpi_was_list)
		return first;
	if (RetryAtDoubleDpi(po, first.backend_used, first.confidence)) {
		auto opt2 = opt;
		opt2.dpi = dpi * 2;
		poppler::image img2 = RenderPageForOcr(page.get(), dpi * 2);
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

vector<string> AlphanumericTokens(const string &text) {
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

double LayerAgreement(const string &layer, const string &ocr) {
	auto layer_tokens = AlphanumericTokens(layer);
	auto ocr_tokens = AlphanumericTokens(ocr);
	const std::set<string> ocr_words(ocr_tokens.begin(), ocr_tokens.end());
	idx_t matched = 0;
	for (const auto &token : layer_tokens) {
		matched += ocr_words.count(token);
	}
	return layer_tokens.empty() ? 1.0 : static_cast<double>(matched) / layer_tokens.size();
}

static string OcrPage(const PdfPage &page, const PdfOptions &po, bool best_effort) {
	return OcrPageResult(page, po, best_effort).text;
}

// Marks the words of a Hebrew or Arabic page, whose letters OCR gives in typed order, so
// that its lines are read from the right. Names and phrases in Latin letters among them run
// to the right; Tesseract lists the words of one in that order.
static void MarkRightToLeft(std::vector<pdf_ocr::Word> &words) {
	size_t to_left = 0;
	std::vector<char> is_latin;
	is_latin.reserve(words.size());
	for (auto &word : words) {
		bool latin = false;
		for (size_t i = 0; i < word.text.size();) {
			utf8proc_int32_t character = 0;
			const auto length = utf8proc_iterate(reinterpret_cast<const utf8proc_uint8_t *>(word.text.data()) + i,
			                                     static_cast<utf8proc_ssize_t>(word.text.size() - i), &character);
			i += static_cast<size_t>(MaxValue<utf8proc_ssize_t>(length, 1));
			if (length <= 0) {
				continue;
			}
			if (pdf_page::RunsToTheLeft(static_cast<uint32_t>(character))) {
				word.right_to_left = true;
			} else if (character < 0x250 && utf8proc_category(character) >= UTF8PROC_CATEGORY_LU &&
			           utf8proc_category(character) <= UTF8PROC_CATEGORY_LO) {
				latin = true;
			}
		}
		to_left += word.right_to_left;
		is_latin.push_back(latin && !word.right_to_left);
	}
	if (2 * to_left <= words.size()) {
		return;
	}
	int run = 0;
	for (size_t i = 0; i < words.size(); i++) {
		words[i].right_to_left = true;
		if (is_latin[i]) {
			run += i == 0 || !is_latin[i - 1];
			words[i].turned_run = run;
		}
	}
}

pdf_ocr::WordsResult OcrPageWords(const PdfPage &page, const PdfOptions &po, bool best_effort, int32_t *dpi_used) {
	auto opt = MakeOcrOptions(po, best_effort);
	std::vector<std::pair<int32_t, double>> raster_heights;
	auto [first, dpi] = OcrAtCandidateDpis<pdf_ocr::WordsResult>(page, po, [&](int32_t candidate_dpi) {
		auto dpi_opt = opt;
		dpi_opt.dpi = candidate_dpi;
		auto image = RenderPageForOcr(page.get(), candidate_dpi);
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
	if (!po.ocr_dpi_was_list && RetryAtDoubleDpi(po, first.backend_used, first.confidence)) {
		auto opt2 = opt;
		opt2.dpi = dpi * 2;
		poppler::image img2 = RenderPageForOcr(page.get(), dpi * 2);
		pdf_ocr::WordsResult second = OcrBitmapWords(img2, opt2);
		if (second.confidence > first.confidence) {
			first = std::move(second);
			dpi *= 2;
			raster_height_points = img2.height() * 72.0 / dpi;
		}
	}
	if (dpi_used) {
		*dpi_used = dpi;
	}
	// From the raster, whose y goes up, to the page, whose y goes down.
	auto flip = [&](double &y0, double &y1) {
		const double top = raster_height_points - y1;
		y1 = raster_height_points - y0;
		y0 = top;
	};
	for (auto &word : first.words) {
		flip(word.y0, word.y1);
		flip(word.upright.y0, word.upright.y1);
	}
	for (auto &rule : first.rules) {
		flip(rule.y0, rule.y1);
	}
	MarkRightToLeft(first.words);
	return std::move(first);
}

} // namespace pdf
} // namespace duckdb
