// ocr_image and poppler_version
#include "ocr_image.hpp"
#include "pdf_input.hpp"
#include "pdf_options.hpp"
#include "registry.hpp"
#include "pdf_platform.hpp"

namespace duckdb {
namespace pdf {

static void PopplerVersionFun(DataChunk &args, ExpressionState &state, Vector &result) {
	(void)args;
	(void)state;
	// Runtime linked version from poppler-cpp; POPPLER_VERSION is the compile-time
	// header macro (same string when headers match the dylib).
	result.Reference(Value(poppler::version_string()), count_t(args.size()));
}

void RethrowOcrImageError(const std::exception &e) {
	string msg = e.what();
	if (StringUtil::StartsWith(msg, "ocr_image:")) {
		throw IOException("%s", msg);
	}
	throw IOException("ocr_image: %s", msg);
}

//===--------------------------------------------------------------------===//
// ocr_image(blob, named…) — table-function image OCR with named params
// (DuckDB scalars cannot take named maps). One row per call:
//   text, confidence, format
// format := 'text' | 'hocr' | 'tsv'  (in-process Tess GetUTF8/HOCR/TSV).
//===--------------------------------------------------------------------===//

struct OcrImageBindData : public TableFunctionData {
	string image_blob; // copy of input BLOB bytes
	pdf_ocr::Options opt;
	string format = "text";
};

static unique_ptr<FunctionData> OcrImageBind(ClientContext &context, TableFunctionBindInput &input,
                                             vector<LogicalType> &return_types, vector<Identifier> &names) {
	(void)context;
	auto result = make_uniq<OcrImageBindData>();
	auto blob_v = input.inputs[0];
	if (blob_v.IsNull()) {
		throw InvalidInputException("ocr_image: image BLOB must not be NULL");
	}
	string_t blob = StringValue::Get(blob_v);
	result->image_blob.assign(blob.GetDataUnsafe(), blob.GetSize());

	result->opt.language = "eng";
	result->opt.psm = 3;
	result->opt.oem = 3;
	result->opt.preprocess = true;
	result->opt.dpi = 300;
	result->opt.best_effort = false;
	result->opt.backend = pdf_ocr::Backend::Tesseract;

	for (auto &kv : input.named_parameters) {
		// NULL named args keep defaults (same idea as optional SQL kwargs).
		if (kv.second.IsNull()) {
			continue;
		}
		auto key = StringUtil::Lower(kv.first.GetIdentifierName());
		if (key == "language" || key == "lang" || key == "ocr_language") {
			result->opt.language = StringValue::Get(kv.second);
			if (result->opt.language.empty()) {
				result->opt.language = "eng";
			}
		} else if (key == "psm" || key == "ocr_psm") {
			result->opt.psm = IntegerValue::Get(kv.second);
		} else if (key == "oem" || key == "ocr_oem") {
			result->opt.oem = IntegerValue::Get(kv.second);
		} else if (key == "tessdata_dir") {
			result->opt.tessdata_dir = StringValue::Get(kv.second);
		} else if (key == "preprocess" || key == "ocr_preprocess") {
			result->opt.preprocess = BooleanValue::Get(kv.second);
		} else if (key == "dpi" || key == "ocr_dpi") {
			result->opt.dpi = IntegerValue::Get(kv.second);
		} else if (key == "ocr_smooth") {
			result->opt.smooth = DoubleValue::Get(kv.second);
		} else if (key == "vars" || key == "ocr_vars") {
			ParseStringMapValueStd(kv.second, result->opt.vars, "ocr_image: vars");
		} else if (key == "config" || key == "ocr_config") {
			result->opt.config = StringValue::Get(kv.second);
		} else if (key == "backend" || key == "ocr_backend") {
			// BackendFromString already names the calling function in its error.
			result->opt.backend = pdf_ocr::BackendFromString(StringValue::Get(kv.second), "ocr_image");
		} else if (key == "format") {
			try {
				result->format = pdf_ocr::NormalizeOutputFormat(StringValue::Get(kv.second));
			} catch (const std::exception &e) {
				throw InvalidInputException("ocr_image: %s", string(e.what()));
			}
		} else {
			throw InvalidInputException("ocr_image: unknown named parameter '%s'", kv.first);
		}
	}
	if (result->opt.smooth < 0.0 || result->opt.smooth > 50.0) {
		throw InvalidInputException(
		    "ocr_smooth must be between 0 and 50 (tenths of a pixel at 300 DPI; maximum 5 pixels)");
	}
	if (result->opt.psm < 0 || result->opt.psm > 13) {
		throw InvalidInputException("ocr_image: psm must be between 0 and 13 (got %d)", result->opt.psm);
	}
	if (result->opt.oem < 0 || result->opt.oem > 3) {
		throw InvalidInputException("ocr_image: oem must be between 0 and 3 (got %d)", result->opt.oem);
	}
	if (result->opt.dpi < 1 || result->opt.dpi > 2400) {
		throw InvalidInputException("ocr_image: dpi must be between 1 and 2400 (got %d)", result->opt.dpi);
	}
	result->opt.format = result->format;

	return_types = {LogicalType::VARCHAR, LogicalType::DOUBLE, LogicalType::VARCHAR};
	names = {"text", "confidence", "format"};
	if (!result->opt.tessdata_dir.empty())
		PdfCheckAccess(context, result->opt.tessdata_dir, FileType::FILE_TYPE_DIR);
	if (!result->opt.config.empty())
		PdfCheckAccess(context, result->opt.config);
	return std::move(result);
}

struct OcrImageState : public GlobalTableFunctionState {
	bool done = false;
	idx_t MaxThreads() const override {
		return 1;
	}
};

static unique_ptr<GlobalTableFunctionState> OcrImageInit(ClientContext &, TableFunctionInitInput &) {
	return make_uniq<OcrImageState>();
}

static void OcrImageScan(ClientContext &context, TableFunctionInput &data_p, DataChunk &output) {
	(void)context;
	auto &bind = data_p.bind_data->Cast<OcrImageBindData>();
	auto &st = data_p.global_state->Cast<OcrImageState>();
	if (st.done) {
		output.SetChildCardinality(0);
		return;
	}
	st.done = true;
	// Empty BLOB is a hard error (not a zero-row success) — same as scalar path.
	if (bind.image_blob.empty()) {
		throw IOException("ocr_image: empty image BLOB");
	}
	pdf_ocr::TextResult r;
	try {
		r = pdf_ocr::RecognizeImageBlob(reinterpret_cast<const unsigned char *>(bind.image_blob.data()),
		                                bind.image_blob.size(), bind.opt);
	} catch (const std::exception &e) {
		RethrowOcrImageError(e);
	}
	OutString(output.data[0], 0, r.text);
	OutDouble(output.data[1], 0, static_cast<double>(r.confidence));
	OutString(output.data[2], 0, r.format.empty() ? bind.format : r.format);
	output.SetChildCardinality(1);
}

void RegisterOcrImage(PdfRegistry &registry) {
	// Low-level engine surfaces (version / single-page PNG / image OCR).
	registry.RegisterFunction(ScalarFunction("poppler_version", {}, LogicalType::VARCHAR, PopplerVersionFun));
	const auto map_vv = LogicalType::MAP(LogicalType::VARCHAR, LogicalType::VARCHAR);
	// Named-param image OCR (scalars cannot take named maps). format=text|hocr|tsv.
	TableFunction ocr_image("ocr_image", {LogicalType::BLOB}, OcrImageScan, OcrImageBind, OcrImageInit);
	AddNamedParameter(ocr_image, "language", LogicalType::VARCHAR);
	AddNamedParameter(ocr_image, "lang", LogicalType::VARCHAR);
	AddNamedParameter(ocr_image, "ocr_language", LogicalType::VARCHAR);
	AddNamedParameter(ocr_image, "psm", LogicalType::INTEGER);
	AddNamedParameter(ocr_image, "ocr_psm", LogicalType::INTEGER);
	AddNamedParameter(ocr_image, "oem", LogicalType::INTEGER);
	AddNamedParameter(ocr_image, "ocr_oem", LogicalType::INTEGER);
	AddNamedParameter(ocr_image, "tessdata_dir", LogicalType::VARCHAR);
	AddNamedParameter(ocr_image, "preprocess", LogicalType::BOOLEAN);
	AddNamedParameter(ocr_image, "ocr_preprocess", LogicalType::BOOLEAN);
	AddNamedParameter(ocr_image, "dpi", LogicalType::INTEGER);
	AddNamedParameter(ocr_image, "ocr_dpi", LogicalType::INTEGER);
	AddNamedParameter(ocr_image, "ocr_smooth", LogicalType::DOUBLE);
	AddNamedParameter(ocr_image, "vars", map_vv);
	AddNamedParameter(ocr_image, "ocr_vars", map_vv);
	AddNamedParameter(ocr_image, "config", LogicalType::VARCHAR);
	AddNamedParameter(ocr_image, "ocr_config", LogicalType::VARCHAR);
	AddNamedParameter(ocr_image, "format", LogicalType::VARCHAR);
	AddNamedParameter(ocr_image, "backend", LogicalType::VARCHAR);
	AddNamedParameter(ocr_image, "ocr_backend", LogicalType::VARCHAR);
	registry.RegisterFunction(ocr_image);
}

} // namespace pdf
} // namespace duckdb
