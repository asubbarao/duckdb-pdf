// OCR of one page, and when a page needs it.
#pragma once

#include "pdf_common.hpp"
#include "pdf_input.hpp"
#include "pdf_layout.hpp"
#include "pdf_options.hpp"

namespace duckdb {
namespace pdf {

pdf_ocr::ImageFormat PopplerFormatToOcr(poppler::image::format_enum fmt);

pdf_ocr::Options MakeOcrOptions(const PdfOptions &po, bool best_effort);

// Render a poppler page. POSIX workers render their private documents in parallel;
// Windows retains the global guard. Caller owns the returned poppler::image.
poppler::image RenderPageForOcr(poppler::page *page, int dpi);

bool NativeLayerIsAStampOverAScan(poppler::page *page, const std::vector<MergedTextBox> &boxes);

struct GlyphTally {
	size_t readable = 0;
	size_t unreadable = 0;
};

bool TextLayerIsUnreadable(const GlyphTally &t);

GlyphTally TallyBoxes(const std::vector<MergedTextBox> &boxes);

// Words of the native layer a reader could use: none of their glyphs is unreadable.
// OCR replaces a native layer only when it reads more than this.
size_t ReadableWordCount(const std::vector<MergedTextBox> &boxes);

// The one auto_ocr decision for every grain: a page with no native text, a
// native layer that is only a stamp over a scan (see above), or one that is
// unreadable.
bool AutoOcrWantsPage(poppler::page *page, const std::vector<MergedTextBox> &boxes);

// Page and line grains hold the native text as a string. Only a short one can
// be a stamp, so the word boxes are fetched again only then.
bool AutoOcrWantsPageText(const PdfPage &page, const string &native);

size_t GlyphCount(const string &s);

// What a native layer offers a reader: its glyphs, less any unreadable ones.
size_t ReadableGlyphCount(const string &s);

// Word-level OCR result shape used by read_pdf_words / read_pdf(grain := 'table').
struct OcrWord {
	string text;
	double x0, y0, x1, y1;
	float confidence;
};

// read_pdf_words and read_pdf(grain := 'element') must make the same OCR/native choice
// for a page so their text and geometry cannot drift apart.
bool LoadWordsForPage(const PdfPage &page, const PdfOptions &opt, std::vector<MergedTextBox> &boxes,
                      std::vector<OcrWord> &ocr_boxes);

template <class Result, class Recognize>
std::pair<Result, int32_t> OcrAtCandidateDpis(const PdfOptions &po, Recognize recognize) {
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

pdf_ocr::TextResult OcrPageResult(poppler::page *page, const PdfOptions &po, bool best_effort,
                                  int32_t *dpi_used = nullptr);

vector<string> AlphanumericTokens(const string &text);

double LayerAgreement(const string &layer, const string &ocr);

// Word-level OCR with the same preprocessing + confidence-retry semantics as
// OcrPage. On retry the higher-confidence pass wins, so the returned words carry
// the confidences of whichever attempt was kept.
std::vector<OcrWord> OcrPageWords(poppler::page *page, const PdfOptions &po, bool best_effort);

} // namespace pdf
} // namespace duckdb
