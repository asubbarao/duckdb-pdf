//===--------------------------------------------------------------------===//
// vision_ocr_stub.cpp — non-Apple builds: the Vision backend is unavailable.
// See vision_ocr.hpp.
//===--------------------------------------------------------------------===//
#include "vision_ocr.hpp"

#include <stdexcept>

namespace pdf_ocr {
namespace {

const char *const kUnavailable = "ocr backend 'vision': Apple Vision is only available on macOS";
const char *const kNeedsMac = "this function uses Apple Vision, which is only available on macOS";

} // namespace

bool VisionAvailable() {
	return false;
}

bool VisionReads(const std::string &) {
	return false;
}

bool AreVisionSettings(const std::vector<std::pair<std::string, std::string>> &) {
	return false;
}

TextResult RecognizeVisionText(const unsigned char *, int, int, int, ImageFormat, const Options &opt) {
	TextResult out;
	out.backend_used = Backend::Vision;
	if (!opt.best_effort) {
		throw std::runtime_error(kUnavailable);
	}
	return out;
}

WordsResult RecognizeVisionWords(const unsigned char *, int, int, int, ImageFormat, const Options &opt) {
	WordsResult out;
	out.backend_used = Backend::Vision;
	if (!opt.best_effort) {
		throw std::runtime_error(kUnavailable);
	}
	return out;
}

TextResult RecognizeVisionImageBlob(const unsigned char *, size_t, const Options &opt) {
	TextResult out;
	out.backend_used = Backend::Vision;
	if (!opt.best_effort) {
		throw std::runtime_error(kUnavailable);
	}
	return out;
}

std::vector<Barcode> DetectVisionBarcodes(const unsigned char *, size_t, const std::vector<std::string> &) {
	throw std::runtime_error("barcode detection uses Apple Vision, which is only available on macOS");
}

std::vector<VisionObject> DetectVisionObjects(const unsigned char *, size_t, const std::string &) {
	throw std::runtime_error(kNeedsMac);
}

std::vector<float> VisionEmbedding(const unsigned char *, size_t) {
	throw std::runtime_error(kNeedsMac);
}

std::string StraightenVisionPage(const unsigned char *data, size_t size) {
	return StraightenPhoto(data, size);
}

VisionDocument ReadVisionDocument(const unsigned char *, size_t, const std::string &,
                                  const std::vector<std::string> &) {
	throw std::runtime_error(kNeedsMac);
}

} // namespace pdf_ocr
