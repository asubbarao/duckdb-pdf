// OCR of one page, and when a page needs it.
#pragma once

#include "pdf_common.hpp"
#include "pdf_input.hpp"
#include "pdf_layout.hpp"
#include "pdf_options.hpp"

namespace duckdb {
namespace pdf {

pdf_ocr::Options MakeOcrOptions(const PdfOptions &po, bool best_effort);

// Render a poppler page. POSIX workers render their private documents in parallel;
// Windows retains the global guard. Caller owns the returned poppler::image.
// All of a page, or the part of it that `x`, `y`, `width` and `height` say, in pixels.
poppler::image RenderPageForOcr(poppler::page *page, int dpi, int x = -1, int y = -1, int width = -1, int height = -1);

bool NativeLayerIsAStampOverAScan(const PdfPage &page, const std::vector<pdf_page::Word> &boxes);

struct GlyphTally {
	size_t readable = 0;
	size_t unreadable = 0;
};

bool TextLayerIsUnreadable(const GlyphTally &t);

GlyphTally TallyBoxes(const std::vector<pdf_page::Word> &boxes);

// Words of the native layer a reader could use: none of their glyphs is unreadable.
// OCR replaces a native layer only when it reads more than this.
size_t ReadableWordCount(const std::vector<pdf_page::Word> &boxes);

// The one auto_ocr decision for every grain: a page with no native text, a
// native layer that is only a stamp over a scan (see above), or one that is
// unreadable.
bool AutoOcrWantsPage(const PdfPage &page, const std::vector<pdf_page::Word> &boxes);

// Page and line grains hold the native text as a string. Only a short one can
// be a stamp, so the word boxes are fetched again only then.
bool AutoOcrWantsPageText(const PdfPage &page, const string &native);

// The share of the letters on a page that are drawn as shapes beside its text, which so is not all that the page says.
double DrawnBesideText(const PdfPage &page);

// Whether OCR read more than the native text offers a reader: its glyphs, less any unreadable ones.
bool OcrReadMore(const string &ocr, const string &native);

// Word-level OCR result shape used by read_pdf_words / read_pdf(grain := 'table').
// read_pdf_words and read_pdf(grain := 'element') must make the same OCR/native choice
// for a page so their text and geometry cannot drift apart.
bool LoadWordsForPage(const PdfPage &page, const PdfOptions &opt, std::vector<pdf_page::Word> &boxes,
                      pdf_ocr::WordsResult &ocr);

// The resolution to read the page at when the options name none: 300, and less for a large scan
// that has less itself, such as a photo that was made a page of 66 inches.
int32_t OcrDpi(const PdfPage &page, const PdfOptions &po);

// Whether to read a page again at twice the resolution. The 55 threshold is Tesseract's
// MeanTextConf scale. Vision's line confidence is not comparable and Vision does not gain from
// a larger render, so a retry there would only double the work.
bool RetryAtDoubleDpi(const PdfOptions &po, pdf_ocr::Backend reader, int confidence);

// The reading that `recognize` is surest of: at each of the resolutions the options list, or at
// the one for the page and, where that reads badly and `may_retry`, at twice as many dots too.
template <class Result, class Recognize>
std::pair<Result, int32_t> OcrAtBestDpi(const PdfPage &page, const PdfOptions &po, Recognize recognize,
                                        bool may_retry = true) {
	int32_t best_dpi = po.ocr_dpi_was_list ? po.ocr_dpis.front() : OcrDpi(page, po);
	Result best = recognize(best_dpi);
	const auto consider = [&](int32_t dpi) {
		auto result = recognize(dpi);
		if (result.confidence > best.confidence) {
			best = std::move(result);
			best_dpi = dpi;
		}
	};
	if (po.ocr_dpi_was_list) {
		for (size_t i = 1; i < po.ocr_dpis.size(); i++) {
			consider(po.ocr_dpis[i]);
		}
	} else if (may_retry && RetryAtDoubleDpi(po, best.backend_used, best.confidence)) {
		consider(best_dpi * 2);
	}
	return {std::move(best), best_dpi};
}

pdf_ocr::TextResult OcrPageResult(const PdfPage &page, const PdfOptions &po, bool best_effort,
                                  int32_t *dpi_used = nullptr);

vector<string> AlphanumericTokens(const string &text);

double LayerAgreement(const string &layer, const string &ocr);

// The lines drawn on a scan, as the rules of a page of text are.
std::vector<pdf_page::Rule> RulesOnScan(const pdf_ocr::WordsResult &read);

// Word-level OCR with the same preprocessing + confidence-retry semantics as
// OcrPage. On retry the higher-confidence pass wins, so the returned words carry
// the confidences of whichever attempt was kept.
pdf_ocr::WordsResult OcrPageWords(const PdfPage &page, const PdfOptions &po, bool best_effort,
                                  int32_t *dpi_used = nullptr);

} // namespace pdf
} // namespace duckdb
