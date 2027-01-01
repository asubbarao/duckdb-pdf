//===--------------------------------------------------------------------===//
// barcode_content.hpp — what the text of a barcode says, as named fields.
// Plain std types, no Vision: the payload can come from any reader.
//===--------------------------------------------------------------------===//
#pragma once

#include <string>
#include <utility>
#include <vector>

namespace pdf_ocr {

struct BarcodeContent {
	// product, payment, link, contact, wifi, email, phone, sms, location, event or text.
	std::string kind = "text";
	std::vector<std::pair<std::string, std::string>> fields; // in the order of the code
};

// `symbology` is named as by image_barcodes. `gs1` says that the payload is a row of GS1
// application identifiers, closed by a group separator where their length varies. `this_year`
// settles the century of their two-digit years. A payload that breaks the rules of its kind
// comes back as text without fields.
BarcodeContent ReadBarcodeContent(const std::string &payload, const std::string &symbology, bool gs1, int this_year);

} // namespace pdf_ocr
