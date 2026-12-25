// The pictures stored in a PDF, one at a time.
//
// Data of a JPEG, JPEG 2000 or fax filter is passed through as it is stored. Everything else
// is decoded, and wrapped as PNG where that loses nothing.
#include "qpdf_images.hpp"
#include "pdf_interrupt.hpp"
#include "png_writer.hpp"
#include "qpdf_guard.hpp"
#include "qpdf_internal.hpp"
#include "qpdf_ops.hpp"

#include <qpdf/Pipeline.hh>
#include <qpdf/QPDF.hh>
#include <qpdf/QPDFObjectHandle.hh>
#include <qpdf/QPDFPageDocumentHelper.hh>
#include <qpdf/QPDFPageObjectHelper.hh>

#include <cstdint>
#include <map>
#include <stdexcept>
#include <vector>

namespace pdf_qpdf {

namespace {

// A stream filter name with the leading slash stripped ('FlateDecode'). PDF
// permits inline-image abbreviations; XObjects use full names, but we normalize
// the handful of abbreviations defensively.
std::string NormalizeFilterName(const std::string &raw) {
	std::string n = (!raw.empty() && raw[0] == '/') ? raw.substr(1) : raw;
	if (n == "DCT") {
		return "DCTDecode";
	}
	if (n == "CCF") {
		return "CCITTFaxDecode";
	}
	if (n == "Fl") {
		return "FlateDecode";
	}
	if (n == "LZW") {
		return "LZWDecode";
	}
	if (n == "RL") {
		return "RunLengthDecode";
	}
	if (n == "AHx") {
		return "ASCIIHexDecode";
	}
	if (n == "A85") {
		return "ASCII85Decode";
	}
	return n;
}

std::vector<std::string> StreamFilterNames(QPDFObjectHandle dict) {
	std::vector<std::string> names;
	if (!dict.isDictionary()) {
		return names;
	}
	auto filter = dict.getKey("/Filter");
	auto add = [&](QPDFObjectHandle item) {
		if (item.isName()) {
			names.push_back(NormalizeFilterName(item.getName()));
		}
	};
	if (filter.isName()) {
		add(filter);
	} else if (filter.isArray()) {
		int n = filter.getArrayNItems();
		for (int i = 0; i < n; i++) {
			add(filter.getArrayItem(i));
		}
	}
	return names;
}

// Raw PDF colorspace name: a name directly ('DeviceRGB') or the leading name of
// a colorspace array ('ICCBased', 'Indexed', 'DeviceN', ...). Empty if absent.
std::string ColorSpaceName(QPDFObjectHandle dict) {
	if (!dict.isDictionary()) {
		return std::string();
	}
	auto cs = dict.getKey("/ColorSpace");
	if (cs.isName()) {
		std::string s = cs.getName();
		return (!s.empty() && s[0] == '/') ? s.substr(1) : s;
	}
	if (cs.isArray() && cs.getArrayNItems() >= 1) {
		auto first = cs.getArrayItem(0);
		if (first.isName()) {
			std::string s = first.getName();
			return (!s.empty() && s[0] == '/') ? s.substr(1) : s;
		}
	}
	return std::string();
}

int DictIntOrDefault(QPDFObjectHandle dict, const char *key, int def) {
	if (!dict.isDictionary()) {
		return def;
	}
	auto v = dict.getKey(key);
	if (v.isInteger()) {
		return static_cast<int>(v.getIntValue());
	}
	return def;
}

bool IsGrayColorSpace(const std::string &cs) {
	return cs == "DeviceGray" || cs == "CalGray" || cs == "G";
}

bool IsRgbColorSpace(const std::string &cs) {
	return cs == "DeviceRGB" || cs == "CalRGB" || cs == "RGB";
}

// The end of a decoding pipeline: counts the bytes, and keeps them when `out` is given.
class ImageSink : public Pipeline {
public:
	explicit ImageSink(std::string *out) : Pipeline("image", nullptr), out(out) {
	}
	void write(unsigned char const *data, size_t length) override {
		pdf_interrupt::Check();
		size += length;
		if (size > UINT32_MAX) {
			throw std::length_error("a value in DuckDB holds at most 4 GB");
		}
		if (out) {
			out->append(reinterpret_cast<const char *>(data), length);
		}
	}
	void finish() override {
	}

	uint64_t size = 0;

private:
	std::string *out;
};

bool IsPassedThrough(const std::string &filter) {
	return filter == "DCTDecode" || filter == "JPXDecode" || filter == "CCITTFaxDecode";
}

// Sets `format`, and `data` when it is wanted. Throws when the stream cannot be decoded.
void ReadData(QPDFObjectHandle stream, bool is_mask, bool want_data, EmbeddedImage &image) {
	const auto filters = StreamFilterNames(stream.getDict());
	const std::string terminal = filters.empty() ? std::string() : filters.back();
	ImageSink sink(want_data ? &image.data : nullptr);
	bool is_decoded = false;
	if (IsPassedThrough(terminal)) {
		// At the specialized level qpdf undoes the filters around these three, and not them.
		const auto level = filters.size() <= 1 ? qpdf_dl_none : qpdf_dl_specialized;
		const bool is_read = stream.pipeStreamData(&sink, &is_decoded, 0, level, true, false);
		if (level == qpdf_dl_none && !is_read) {
			throw std::runtime_error("unreadable image stream");
		}
		image.format = terminal == "DCTDecode" ? "jpeg" : terminal == "JPXDecode" ? "jp2" : "ccitt";
		return;
	}
	stream.pipeStreamData(&sink, &is_decoded, 0, qpdf_dl_all, true, false);
	if (!is_decoded && sink.size > MAX_UNPACKED - (1 << 20)) {
		// qpdf stopped at its limit. The picture is there, and only its data cannot be had.
		if (want_data) {
			throw DocumentError(DocumentError::Reason::IMAGE_TOO_LARGE, "");
		}
		image.format = "raw";
		return;
	}
	if (!is_decoded) {
		throw std::runtime_error("image stream with an unknown filter");
	}
	image.format = "raw";
	const int bits = image.bits_per_component;
	const bool is_gray = IsGrayColorSpace(image.colorspace) && (bits == 1 || bits == 8);
	const bool is_rgb = IsRgbColorSpace(image.colorspace) && bits == 8;
	if (is_mask || (!is_gray && !is_rgb) || image.width <= 0 || image.height <= 0) {
		return;
	}
	const size_t row_bytes = (static_cast<size_t>(image.width) * (is_rgb ? 3 : 1) * bits + 7) / 8;
	if (sink.size / row_bytes < static_cast<size_t>(image.height)) {
		return; // shorter than the size the image claims
	}
	image.format = "png";
	if (want_data) {
		pdf_png::Pixels pixels;
		pixels.data = image.data.data();
		pixels.width = image.width;
		pixels.height = image.height;
		pixels.bytes_per_row = row_bytes;
		pixels.format = is_rgb ? pdf_png::Format::RGB : bits == 1 ? pdf_png::Format::GRAY_1 : pdf_png::Format::GRAY_8;
		image.data = pdf_png::Encode(pixels);
	}
}

} // namespace

struct ImageReader::State {
	QPDF doc;
	std::vector<QPDFPageObjectHelper> pages;
	size_t next_page = 0;
	// The images of the page before `next_page`, in the order of their names, which keeps
	// image_index stable.
	std::map<std::string, QPDFObjectHandle> images;
	std::map<std::string, QPDFObjectHandle>::iterator image = images.end();
	int image_index = 0;
};

ImageReader::ImageReader(const std::string &pdf_bytes, const std::string &password) : state(std::make_unique<State>()) {
	OpenQpdfBytes(state->doc, pdf_bytes, password);
	state->pages = QPDFPageDocumentHelper(state->doc).getAllPages();
}

ImageReader::~ImageReader() = default;

bool ImageReader::Next(EmbeddedImage &image, bool want_data) {
	while (true) {
		pdf_interrupt::Check();
		if (state->image == state->images.end()) {
			if (state->next_page >= state->pages.size()) {
				return false;
			}
			state->images = state->pages[state->next_page++].getImages();
			state->image = state->images.begin();
			state->image_index = 0;
			continue;
		}
		const std::string name = state->image->first;
		auto stream = state->image->second;
		++state->image;
		if (!stream.isStream()) {
			continue;
		}
		auto dict = stream.getDict();
		image = EmbeddedImage();
		image.page = static_cast<int>(state->next_page);
		image.image_index = ++state->image_index;
		image.name = !name.empty() && name[0] == '/' ? name.substr(1) : name;
		image.width = DictIntOrDefault(dict, "/Width", 0);
		image.height = DictIntOrDefault(dict, "/Height", 0);
		const auto mask = dict.getKey("/ImageMask");
		const bool is_mask = mask.isBool() && mask.getBoolValue();
		image.bits_per_component = DictIntOrDefault(dict, "/BitsPerComponent", is_mask ? 1 : 8);
		image.colorspace = ColorSpaceName(dict);
		try {
			ReadData(stream, is_mask, want_data, image);
			return true;
		} catch (const DocumentError &) {
			throw;
		} catch (...) {
			// Left out, as an image with a filter qpdf does not know. When the query was
			// cancelled, the check at the start of the loop says so.
		}
	}
}

} // namespace pdf_qpdf
