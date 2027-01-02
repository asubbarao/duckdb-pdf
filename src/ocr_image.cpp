// ocr_image, poppler_version and pdf_licenses
#include "ocr_image.hpp"
#include "ocr_endpoint.hpp"
#include "pdf_input.hpp"
#include "pdf_options.hpp"
#include "registry.hpp"
#include "pdf_platform.hpp"

#include "duckdb/common/error_data.hpp"

extern const char PDF_LICENSES[];
extern const size_t PDF_LICENSES_SIZE;

namespace duckdb {
namespace pdf {

static void PdfLicensesFun(DataChunk &args, ExpressionState &state, Vector &result) {
	(void)state;
	result.Reference(Value(string(PDF_LICENSES, PDF_LICENSES_SIZE)), count_t(args.size()));
}

static void PopplerVersionFun(DataChunk &args, ExpressionState &state, Vector &result) {
	(void)args;
	(void)state;
	// Runtime linked version from poppler-cpp; POPPLER_VERSION is the compile-time
	// header macro (same string when headers match the dylib).
	result.Reference(Value(poppler::version_string()), count_t(args.size()));
}

void RethrowOcrImageError(const std::exception &e) {
	pdf_interrupt::Check();                       // a cancelled query looks like a failure
	const string msg = ErrorData(e).RawMessage(); // DuckDB's exceptions are JSON
	if (StringUtil::StartsWith(msg, "ocr_image:")) {
		throw IOException("%s", msg);
	}
	throw IOException("ocr_image: %s", msg);
}

string OcrImageOptionName(const string &name) {
	if (name == "lang") {
		return "language";
	}
	return StringUtil::StartsWith(name, "ocr_") ? name.substr(4) : name;
}

void SetOcrImageOption(pdf_ocr::Options &options, string &endpoint, const string &name, const Value &value) {
	if (value.IsNull()) {
		return;
	}
	auto text = [&]() {
		return StringValue::Get(value.DefaultCastAs(LogicalType::VARCHAR));
	};
	auto number = [&]() {
		return IntegerValue::Get(value.DefaultCastAs(LogicalType::INTEGER));
	};
	if (name == "language") {
		options.language = text().empty() ? "eng" : text();
		options.any_language = text().empty();
	} else if (name == "psm") {
		options.psm = number();
	} else if (name == "oem") {
		options.oem = number();
	} else if (name == "dpi") {
		options.dpi = number();
	} else if (name == "tessdata_dir") {
		options.tessdata_dir = text();
	} else if (name == "preprocess") {
		options.preprocess = BooleanValue::Get(value);
	} else if (name == "smooth") {
		options.smooth = DoubleValue::Get(value.DefaultCastAs(LogicalType::DOUBLE));
	} else if (name == "vars") {
		ParseStringMapValueStd(value, options.vars, "ocr_image: vars");
	} else if (name == "config") {
		options.config = text();
	} else if (name == "endpoint") {
		endpoint = text();
	} else {
		try {
			if (name == "backend") {
				options.backend = pdf_ocr::BackendFromString(text(), "ocr_image");
			} else {
				options.format = pdf_ocr::NormalizeOutputFormat(text());
			}
		} catch (const std::exception &e) {
			const string message = e.what();
			throw InvalidInputException("%s%s",
			                            StringUtil::StartsWith(message, "ocr_image:") ? "" : "ocr_image: ", message);
		}
	}
}

void FinishOcrImageOptions(ClientContext &context, pdf_ocr::Options &options, const string &endpoint) {
	const bool is_external = options.backend == pdf_ocr::Backend::External;
	if (!endpoint.empty() && !is_external) {
		throw InvalidInputException("ocr_image: endpoint needs backend: 'external'");
	}
	if (is_external && options.format != "text") {
		throw InvalidInputException("ocr_image: backend 'external' gives text only, so format must be 'text'");
	}
	if (!endpoint.empty()) {
		PdfOptions request;
		request.function = "ocr_image";
		request.ocr_backend = "external";
		request.ocr_endpoint = endpoint;
		request.ocr_vars.assign(options.vars.begin(), options.vars.end());
		options.read_png = OcrThroughEndpoint(context, request);
	}
	if (options.smooth < 0.0 || options.smooth > 50.0) {
		throw InvalidInputException("ocr_image: ocr_smooth must be between 0 and 50 (tenths of a pixel at 300 DPI)");
	}
	if (options.psm < 0 || options.psm > 13) {
		throw InvalidInputException("ocr_image: psm must be between 0 and 13 (got %d)", options.psm);
	}
	if (options.oem < 0 || options.oem > 3) {
		throw InvalidInputException("ocr_image: oem must be between 0 and 3 (got %d)", options.oem);
	}
	if (options.dpi < 1 || options.dpi > 2400) {
		throw InvalidInputException("ocr_image: dpi must be between 1 and 2400 (got %d)", options.dpi);
	}
	if (!options.tessdata_dir.empty())
		PdfCheckAccess(context, options.tessdata_dir, FileType::FILE_TYPE_DIR);
	if (!options.config.empty())
		PdfCheckAccess(context, options.config);
}

// ocr_image(blob, ...) as a table function returns one row: text, confidence, format.
struct OcrImageBindData : public TableFunctionData {
	string image_blob; // copy of input BLOB bytes
	pdf_ocr::Options opt;
};

static unique_ptr<FunctionData> OcrImageBind(ClientContext &context, TableFunctionBindInput &input,
                                             vector<LogicalType> &return_types, vector<Identifier> &names) {
	auto result = make_uniq<OcrImageBindData>();
	auto blob_v = input.inputs[0];
	if (blob_v.IsNull()) {
		throw InvalidInputException("ocr_image: image BLOB must not be NULL");
	}
	string_t blob = StringValue::Get(blob_v);
	result->image_blob.assign(blob.GetDataUnsafe(), blob.GetSize());

	string endpoint;
	for (auto &option : input.named_parameters) {
		SetOcrImageOption(result->opt, endpoint,
		                  OcrImageOptionName(StringUtil::Lower(option.first.GetIdentifierName())), option.second);
	}
	FinishOcrImageOptions(context, result->opt, endpoint);
	return_types = {LogicalType::VARCHAR, LogicalType::DOUBLE, LogicalType::VARCHAR};
	names = {"text", "confidence", "format"};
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
	InterruptScope interrupt(context);
	try {
		r = pdf_ocr::RecognizeImageBlob(reinterpret_cast<const unsigned char *>(bind.image_blob.data()),
		                                bind.image_blob.size(), bind.opt);
	} catch (const std::exception &e) {
		RethrowOcrImageError(e);
	}
	OutString(output.data[0], 0, r.text);
	OutDouble(output.data[1], 0, static_cast<double>(r.confidence));
	OutString(output.data[2], 0, r.format.empty() ? bind.opt.format : r.format);
	output.SetChildCardinality(1);
}

void RegisterOcrImage(PdfRegistry &registry) {
	registry.RegisterFunction(ScalarFunction("poppler_version", {}, LogicalType::VARCHAR, PopplerVersionFun));
	registry.RegisterFunction(ScalarFunction("pdf_licenses", {}, LogicalType::VARCHAR, PdfLicensesFun));
	const auto map_vv = LogicalType::MAP(LogicalType::VARCHAR, LogicalType::VARCHAR);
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
	AddNamedParameter(ocr_image, "smooth", LogicalType::DOUBLE);
	AddNamedParameter(ocr_image, "ocr_smooth", LogicalType::DOUBLE);
	AddNamedParameter(ocr_image, "vars", map_vv);
	AddNamedParameter(ocr_image, "ocr_vars", map_vv);
	AddNamedParameter(ocr_image, "config", LogicalType::VARCHAR);
	AddNamedParameter(ocr_image, "ocr_config", LogicalType::VARCHAR);
	AddNamedParameter(ocr_image, "format", LogicalType::VARCHAR);
	AddNamedParameter(ocr_image, "backend", LogicalType::VARCHAR);
	AddNamedParameter(ocr_image, "ocr_backend", LogicalType::VARCHAR);
	AddNamedParameter(ocr_image, "endpoint", LogicalType::VARCHAR);
	AddNamedParameter(ocr_image, "ocr_endpoint", LogicalType::VARCHAR);
	registry.RegisterFunction(ocr_image);
}

} // namespace pdf
} // namespace duckdb
