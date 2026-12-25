// The pictures stored in a PDF, one at a time.
//
// Standard library only; see qpdf_ops.hpp for why.
#pragma once

#include <memory>
#include <string>

namespace pdf_qpdf {

// One entry per embedded image XObject per page (the actual stored raster, not a
// page render). `image_index` is 1-based within its page; `name` is the resource
// name ('Im0'). `colorspace` is the raw PDF colorspace name ('DeviceRGB',
// 'ICCBased', 'Indexed', ...). `format` and `data` are paired:
//   'jpeg' — /DCTDecode terminal filter; `data` is the raw JPEG (JFIF) bytes,
//            passthrough (any earlier generalized filter such as /FlateDecode is
//            undone first, the DCT layer is preserved).
//   'jp2'  — /JPXDecode terminal filter; `data` is the raw JPEG-2000 codestream.
//   'ccitt'— /CCITTFaxDecode terminal filter (qpdf cannot decode it); `data` is
//            the raw fax-encoded bytes.
//   'png'  — everything else (Flate/RunLength/LZW/none) fully decoded to raw
//            samples and re-wrapped as a PNG so `data` is directly usable. Only
//            DeviceGray/CalGray 1- or 8-bit and DeviceRGB/CalRGB 8-bit are
//            wrapped as PNG.
//   'raw'  — decoded samples that we do not know how to wrap losslessly as PNG
//            (DeviceCMYK, Indexed, ICCBased, DeviceN, image masks, exotic
//            bit depths, ...); `data` is the decoded sample bytes as-is.
struct EmbeddedImage {
	int page = 0;        // 1-based
	int image_index = 0; // 1-based within page
	std::string name;    // resource name ('Im0')
	int width = 0;
	int height = 0;
	int bits_per_component = 0;
	std::string colorspace; // raw PDF colorspace name
	std::string format;     // 'jpeg' | 'jp2' | 'ccitt' | 'png' | 'raw'
	std::string data;       // encoded/wrapped bytes per `format`
};

// Walks the images of a document in page order and holds one image at a time.
class ImageReader {
public:
	// `pdf_bytes` must outlive this. `password` may be empty. Throws DocumentError.
	ImageReader(const std::string &pdf_bytes, const std::string &password);
	~ImageReader();
	ImageReader(const ImageReader &) = delete;
	ImageReader &operator=(const ImageReader &) = delete;

	// False after the last image. An image whose data cannot be decoded is left out, not an
	// error. That needs decoding, so it is done also without `want_data`, but nothing is kept
	// or encoded then, and `data` stays empty.
	bool Next(EmbeddedImage &image, bool want_data);

private:
	struct State;
	std::unique_ptr<State> state;
};

} // namespace pdf_qpdf
