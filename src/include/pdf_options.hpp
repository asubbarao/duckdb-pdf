// Named parameters shared by the readers.
#pragma once

#include "pdf_common.hpp"

namespace duckdb {
namespace pdf {

// Common options bag (shared by read_pdf / read_pdf_words)
//===--------------------------------------------------------------------===//
// 0.5 was selected to reject a layer that shares fewer than half its meaningful
// tokens with OCR, while tolerating ordinary OCR tokenization differences.
static constexpr double DEFAULT_OCR_LAYER_AGREEMENT = 0.5;

struct PdfOptions {
	string function = "read_pdf"; // the name the user called, for errors
	bool force_ocr = false;
	bool auto_ocr = true;
	string ocr_language = "eng";
	int32_t ocr_dpi = 300;
	vector<int32_t> ocr_dpis;
	bool ocr_dpi_was_list = false;
	bool ocr_verify_layer = false;
	double ocr_layer_agreement = DEFAULT_OCR_LAYER_AGREEMENT;
	double ocr_smooth = 0.0;    // tenths of a pixel at 300 DPI; 0 disables descreening
	int32_t ocr_psm = 3;        // PSM_AUTO
	int32_t ocr_oem = 3;        // OEM_DEFAULT
	bool ocr_preprocess = true; // leptonica grayscale/deskew/binarize/despeckle before OCR
	bool ocr_retry = true;      // re-render low-confidence sub-400dpi pages at 2x and keep the better result
	string tessdata_dir;        // optional: directory containing <lang>.traineddata
	// Tess SetVariable map (post-Init) + optional ReadConfigFile path — shared by
	// read_pdf* and ocr_image (see ocr_ops Options::vars / ::config).
	vector<pair<string, string>> ocr_vars;
	string ocr_config;
	string layout = "auto"; // geometry engine; see ValidateLayout for the alternatives
	bool parse_tables = false;
	bool force_tables = false;
	string password;
	int32_t first_page = 1;
	int32_t last_page = -1; // -1 => through end
	// Folder-scan fault isolation: when a glob matches many files, skip the ones
	// that cannot be opened (corrupt / not-a-PDF / encrypted-without-password /
	// truncated) instead of aborting the whole query on the first bad file.
	// Default false preserves the strict "one bad file throws" contract. Skipped
	// files are recoverable in SQL: glob(pattern) EXCEPT SELECT DISTINCT filename.
	bool ignore_errors = false;
	// OCR backend: "tesseract" (linked default) or "external" (plugin C ABI or
	// SQL pdf_render → llm pipeline). See ocr_ops.hpp.
	string ocr_backend = "tesseract";
	string ocr_plugin;   // path to shared lib for external backend
	string ocr_endpoint; // reserved; documented handoff only (no shell/HTTP here)
};

// pdf_ocr::Options::vars uses std::string pairs (isolation TU); duckdb::string
// is not always the same reference type — copy through std::string.
void ParseStringMapValueStd(const Value &v, std::vector<std::pair<std::string, std::string>> &out,
                            const char *param_name);

void PdfCheckOcrPaths(ClientContext &context, const PdfOptions &opt);

void ValidatePageRange(const PdfOptions &o);

void ParseNamed(const TableFunctionBindInput &input, PdfOptions &o);

// Optional named parameters are a typed "**kwargs" schema on the signature: a call that
// omits one leaves it out of input.named_parameters, as before.
void AddNamedParameter(TableFunction &fn, const char *name, const LogicalType &type);

void AddOcrNamedParams(TableFunction &fn);

void AddCommonNamedParams(TableFunction &fn);

} // namespace pdf
} // namespace duckdb
