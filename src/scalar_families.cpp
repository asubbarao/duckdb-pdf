// Scalar functions with an options STRUCT.
#include "document_ops.hpp"
#include "registry.hpp"
#include "export_markdown.hpp"
#include "export_text.hpp"
#include "ocr_image.hpp"
#include "pdf_input.hpp"
#include "pdf_options.hpp"
#include "pdf_output.hpp"
#include "render_pages.hpp"

namespace duckdb {
namespace pdf {

// The fields argument of pdf_fill_form: a STRUCT, or a MAP with text keys, of plain values.
static void PdfFillFormResolveFields(ResolveScalarFunctionTypesInput &input) {
	auto &type = input.GetArgumentType(2);
	if (type.id() == LogicalTypeId::UNKNOWN)
		throw ParameterNotResolvedException();
	auto check_value = [](const string &name, const LogicalType &value) {
		if (value.IsNested())
			throw BinderException("pdf_fill_form: the value of %s must be text, a number, a date or a BOOLEAN, not %s",
			                      name, value.ToString());
	};
	if (type.id() == LogicalTypeId::MAP && MapType::KeyType(type).id() == LogicalTypeId::VARCHAR) {
		check_value("a field", MapType::ValueType(type));
	} else if (type.id() == LogicalTypeId::STRUCT && !StructType::IsUnnamed(type)) {
		for (auto &field : StructType::GetChildTypes(type))
			check_value("field '" + field.first.GetIdentifierName() + "'", field.second);
	} else if (type.id() != LogicalTypeId::SQLNULL) {
		throw BinderException("pdf_fill_form: fields must be a STRUCT or a MAP from field name to value");
	}
	input.GetBoundFunction().GetArguments()[2] = type;
}

static void PdfFamilyResolveOptions(ResolveScalarFunctionTypesInput &input) {
	auto &function = input.GetBoundFunction();
	auto index = input.GetArgumentCount() - 1;
	auto &type = input.GetArgumentType(index);
	if (type.id() == LogicalTypeId::UNKNOWN)
		throw ParameterNotResolvedException();
	if (type.id() == LogicalTypeId::SQLNULL)
		return;
	if (type.id() != LogicalTypeId::STRUCT)
		throw BinderException("%s: options must be a STRUCT", function.GetName());
	auto name = function.GetName().GetIdentifierName();
	for (auto &field : StructType::GetChildTypes(type)) {
		auto key = StringUtil::Lower(field.first.GetIdentifierName());
		bool allowed =
		    (name == "pdf_text" && (key == "format" || key == "layout" || key == "password" || key == "first_page" ||
		                            key == "last_page" || key == "auto_ocr")) ||
		    (name == "pdf_render" && (key == "format" || key == "dpi" || key == "password")) ||
		    (name == "pdf_merge" && key == "password") ||
		    (name == "pdf_pages" && (key == "rotate" || key == "rotate_pages" || key == "password")) ||
		    (name == "pdf_stamp" && (key == "mode" || key == "text" || key == "opacity" || key == "prefix" ||
		                             key == "start" || key == "password")) ||
		    (name == "pdf_fill_form" && (key == "flatten" || key == "password")) ||
		    (name == "pdf_rewrite" && (key == "mode" || key == "password" || key == "owner_password")) ||
		    (name == "ocr_image" && (key == "language" || key == "psm" || key == "oem" || key == "tessdata_dir" ||
		                             key == "preprocess" || key == "vars" || key == "config" || key == "dpi" ||
		                             key == "format" || key == "backend" || key == "ocr_smooth")) ||
		    (name == "image_barcodes" && key == "symbologies");
		if (!allowed)
			throw BinderException("%s: unknown option '%s'", name, key);
		bool numeric = key == "dpi" || key == "rotate" || key == "opacity" || key == "start" || key == "psm" ||
		               key == "oem" || key == "ocr_smooth" || key == "first_page" || key == "last_page";
		bool boolean = key == "preprocess" || key == "flatten" || key == "auto_ocr", map = key == "vars";
		if (field.second.id() != LogicalTypeId::SQLNULL && (numeric   ? !field.second.IsNumeric()
		                                                    : boolean ? field.second.id() != LogicalTypeId::BOOLEAN
		                                                    : map     ? field.second.id() != LogicalTypeId::MAP
		                                                              : field.second.id() != LogicalTypeId::VARCHAR)) {
			throw BinderException("%s: option '%s' must be %s", name, key,
			                      numeric   ? "numeric"
			                      : boolean ? "BOOLEAN"
			                      : map     ? "MAP"
			                                : "VARCHAR");
		}
	}
	function.GetArguments()[index] = type;
}

struct PdfFamilyOptions {
	unordered_map<string, Value> values;
	PdfFamilyOptions(const Value &options, const char *function) {
		if (options.IsNull() || options.type().id() != LogicalTypeId::STRUCT) {
			throw InvalidInputException("%s: options must be a non-NULL STRUCT", function);
		}
		auto &types = StructType::GetChildTypes(options.type());
		auto &children = StructValue::GetChildren(options);
		for (idx_t i = 0; i < types.size(); i++) {
			auto key = StringUtil::Lower(types[i].first.GetIdentifierName());
			values.emplace(key, children[i]);
		}
	}
	PdfFamilyOptions() = default;
	bool Has(const string &key) const {
		return values.find(key) != values.end();
	}
	bool HasNull() const {
		for (auto &item : values)
			if (item.second.IsNull())
				return true;
		return false;
	}
	string Text(const string &key, const string &fallback = "") const {
		auto it = values.find(key);
		return it == values.end() ? fallback : StringValue::Get(it->second.DefaultCastAs(LogicalType::VARCHAR));
	}
	int32_t Int(const string &key, int32_t fallback) const {
		auto it = values.find(key);
		return it == values.end() ? fallback : IntegerValue::Get(it->second.DefaultCastAs(LogicalType::INTEGER));
	}
	int64_t BigInt(const string &key, int64_t fallback) const {
		auto it = values.find(key);
		return it == values.end() ? fallback : BigIntValue::Get(it->second.DefaultCastAs(LogicalType::BIGINT));
	}
	double Double(const string &key, double fallback) const {
		auto it = values.find(key);
		return it == values.end() ? fallback : DoubleValue::Get(it->second.DefaultCastAs(LogicalType::DOUBLE));
	}
	bool Bool(const string &key, bool fallback) const {
		auto it = values.find(key);
		return it == values.end() ? fallback : BooleanValue::Get(it->second);
	}
	void Validate(const char *function, const std::initializer_list<const char *> &allowed) const {
		for (auto &item : values) {
			bool found = false;
			for (auto key : allowed)
				if (item.first == key)
					found = true;
			if (!found)
				throw InvalidInputException("%s: unknown or inapplicable option '%s'", function, item.first);
		}
	}
};

static void PdfFamilyOcrImage(DataChunk &args, ExpressionState &state, Vector &result) {
	result.SetVectorType(VectorType::FLAT_VECTOR);
	auto &context = state.GetContext();
	for (idx_t row = 0; row < args.size(); row++) {
		context.BlockingInterruptCheck();
		auto image = args.GetValue(0, row);
		if (image.IsNull() || (args.ColumnCount() > 1 && args.GetValue(1, row).IsNull())) {
			FlatVector::SetNull(result, row, true);
			continue;
		}
		PdfFamilyOptions opt =
		    args.ColumnCount() > 1 ? PdfFamilyOptions(args.GetValue(1, row), "ocr_image") : PdfFamilyOptions();
		opt.Validate("ocr_image", {"language", "psm", "oem", "tessdata_dir", "preprocess", "vars", "config", "dpi",
		                           "format", "backend", "ocr_smooth"});
		// Optional OCR arguments historically treat NULL as an omitted setting.
		for (auto setting = opt.values.begin(); setting != opt.values.end();) {
			if (setting->second.IsNull())
				setting = opt.values.erase(setting);
			else
				++setting;
		}
		pdf_ocr::Options o;
		o.language = opt.Text("language", "eng");
		if (o.language.empty())
			o.language = "eng";
		o.psm = opt.Int("psm", 3);
		o.oem = opt.Int("oem", 3);
		o.dpi = opt.Int("dpi", 300);
		o.smooth = opt.Double("ocr_smooth", 0.0);
		o.tessdata_dir = opt.Text("tessdata_dir");
		o.config = opt.Text("config");
		if (opt.Has("preprocess"))
			o.preprocess = opt.Bool("preprocess", true);
		if (opt.Has("vars"))
			ParseStringMapValueStd(opt.values.at("vars"), o.vars, "ocr_image: vars");
		if (o.psm < 0 || o.psm > 13)
			throw InvalidInputException("ocr_image: psm must be between 0 and 13");
		if (o.oem < 0 || o.oem > 3)
			throw InvalidInputException("ocr_image: oem must be between 0 and 3");
		if (o.dpi < 1 || o.dpi > 2400)
			throw InvalidInputException("ocr_image: dpi must be between 1 and 2400");
		if (o.smooth < 0.0 || o.smooth > 50.0)
			throw InvalidInputException("ocr_smooth must be between 0 and 50");
		if (!o.tessdata_dir.empty())
			PdfCheckAccess(context, o.tessdata_dir, FileType::FILE_TYPE_DIR);
		if (!o.config.empty())
			PdfCheckAccess(context, o.config);
		try {
			o.backend = pdf_ocr::BackendFromString(opt.Text("backend", "tesseract"), "ocr_image");
			o.format = pdf_ocr::NormalizeOutputFormat(opt.Text("format", "text"));
			string_t bytes = StringValue::Get(image);
			auto recognized = pdf_ocr::RecognizeImageBlob(
			    reinterpret_cast<const unsigned char *>(bytes.GetDataUnsafe()), bytes.GetSize(), o);
			result.SetValue(row, Value(recognized.text));
		} catch (const std::exception &e) {
			RethrowOcrImageError(e);
		}
	}
}

// image_barcodes(image_blob [, {symbologies: 'EAN13,UPCE'}]) -> LIST(STRUCT)
// through Apple Vision; see vision_ocr.hpp for names, boxes and confidence.
static LogicalType ImageBarcodeType() {
	return LogicalType::STRUCT({{"symbology", LogicalType::VARCHAR},
	                            {"payload", LogicalType::VARCHAR},
	                            {"raw_payload", LogicalType::BLOB},
	                            {"supplemental_payload", LogicalType::VARCHAR},
	                            {"is_gs1", LogicalType::BOOLEAN},
	                            {"color_inverted", LogicalType::BOOLEAN},
	                            {"confidence", LogicalType::DOUBLE},
	                            {"x0", LogicalType::DOUBLE},
	                            {"y0", LogicalType::DOUBLE},
	                            {"x1", LogicalType::DOUBLE},
	                            {"y1", LogicalType::DOUBLE}});
}

static void PdfFamilyImageBarcodes(DataChunk &args, ExpressionState &state, Vector &result) {
	result.SetVectorType(VectorType::FLAT_VECTOR);
	auto &context = state.GetContext();
	auto barcode_type = ImageBarcodeType();
	for (idx_t row = 0; row < args.size(); row++) {
		context.BlockingInterruptCheck();
		auto image = args.GetValue(0, row);
		if (image.IsNull() || (args.ColumnCount() > 1 && args.GetValue(1, row).IsNull())) {
			FlatVector::SetNull(result, row, true);
			continue;
		}
		PdfFamilyOptions opt =
		    args.ColumnCount() > 1 ? PdfFamilyOptions(args.GetValue(1, row), "image_barcodes") : PdfFamilyOptions();
		opt.Validate("image_barcodes", {"symbologies"});
		std::vector<std::string> symbologies;
		if (opt.Has("symbologies") && !opt.values.at("symbologies").IsNull()) {
			for (auto &name : StringUtil::Split(opt.Text("symbologies"), ',')) {
				StringUtil::Trim(name);
				if (!name.empty())
					symbologies.push_back(name);
			}
		}
		string_t bytes = StringValue::Get(image);
		std::vector<pdf_ocr::Barcode> found;
		try {
			found = pdf_ocr::DetectVisionBarcodes(reinterpret_cast<const unsigned char *>(bytes.GetDataUnsafe()),
			                                      bytes.GetSize(), symbologies);
		} catch (const std::exception &e) {
			throw IOException("image_barcodes: %s", string(e.what()));
		}
		vector<Value> barcodes;
		for (auto &b : found) {
			barcodes.push_back(Value::STRUCT(
			    barcode_type,
			    {Value(b.symbology), b.has_payload ? Value(b.payload) : Value(LogicalType::VARCHAR),
			     b.has_payload_bytes ? Value::BLOB(const_data_ptr_cast(b.payload_bytes.data()), b.payload_bytes.size())
			                         : Value(LogicalType::BLOB),
			     b.has_supplemental ? Value(b.supplemental) : Value(LogicalType::VARCHAR), Value::BOOLEAN(b.gs1),
			     Value::BOOLEAN(b.color_inverted), Value::DOUBLE(b.confidence), Value::DOUBLE(b.x0),
			     Value::DOUBLE(b.y0), Value::DOUBLE(b.x1), Value::DOUBLE(b.y1)}));
		}
		result.SetValue(row, Value::LIST(barcode_type, std::move(barcodes)));
	}
}

static PdfOptions MarkdownOptions(const PdfFamilyOptions &opt) {
	PdfOptions options;
	options.function = "pdf_text";
	options.password = opt.Text("password");
	options.auto_ocr = opt.Bool("auto_ocr", true);
	options.first_page = opt.Int("first_page", 1);
	options.last_page = opt.Int("last_page", -1);
	ValidatePageRange(options);
	return options;
}

static void PdfFamilyText(DataChunk &args, ExpressionState &state, Vector &result) {
	result.SetVectorType(VectorType::FLAT_VECTOR);
	auto &context = state.GetContext();
	bool blob = args.data[0].GetType().id() == LogicalTypeId::BLOB;
	for (idx_t row = 0; row < args.size(); row++) {
		context.BlockingInterruptCheck();
		auto input = args.GetValue(0, row);
		if (input.IsNull() || (args.ColumnCount() > 1 && args.GetValue(1, row).IsNull())) {
			FlatVector::SetNull(result, row, true);
			continue;
		}
		PdfFamilyOptions opt =
		    args.ColumnCount() > 1 ? PdfFamilyOptions(args.GetValue(1, row), "pdf_text") : PdfFamilyOptions();
		if (!opt.Has("format") || !opt.values.at("format").IsNull()) {
			auto f = StringUtil::Lower(opt.Text("format", "text"));
			if (f == "text")
				opt.Validate("pdf_text", {"format", "layout", "password"});
			else if (f == "html" || f == "xml" || f == "json")
				opt.Validate("pdf_text", {"format", "password"});
			else if (f == "markdown")
				opt.Validate("pdf_text", {"format", "password", "first_page", "last_page", "auto_ocr"});
			else
				throw InvalidInputException("pdf_text: unknown format '%s'", f);
		}
		if (opt.HasNull()) {
			FlatVector::SetNull(result, row, true);
			continue;
		}
		auto format = StringUtil::Lower(opt.Text("format", "text"));
		auto value = StringValue::Get(input);
		if (!blob)
			PdfCheckAccess(context, value);
		string bytes;
		if (blob)
			bytes = value;
		else
			ReadAllBytes(context, value, bytes);
		if (format == "json") {
			try {
				result.SetValue(row, Value(pdf_qpdf::WriteJson(bytes, opt.Text("password"), 2)));
			} catch (const std::exception &e) {
				ThrowPdfError("pdf_text", blob ? "<blob>" : value, e);
			}
			continue;
		}
		if (format == "markdown") {
			result.SetValue(row, Value(DocToMarkdown(context, bytes, blob ? "<blob>" : value, MarkdownOptions(opt))));
			continue;
		}
		auto doc = LoadDoc("pdf_text", bytes, opt.Text("password"), blob ? "<blob>" : value);
		string output = format == "text"   ? DocToText(doc, opt.Text("layout", "auto"))
		                : format == "html" ? DocToHtml(doc)
		                                   : DocToXml(doc);
		result.SetValue(row, Value(output));
	}
}

// Preserve pdf_to_text(input[, layout]) while sharing the consolidated executor.
static void PdfLegacyText(DataChunk &args, ExpressionState &state, Vector &result) {
	if (args.ColumnCount() == 1) {
		PdfFamilyText(args, state, result);
		return;
	}
	DataChunk forwarded;
	forwarded.Initialize(Allocator::DefaultAllocator(),
	                     {args.data[0].GetType(), LogicalType::STRUCT({{"layout", LogicalType::VARCHAR}})});
	forwarded.data[0].Reference(args.data[0]);
	for (idx_t row = 0; row < args.size(); ++row)
		forwarded.SetValue(1, row, Value::STRUCT({{"layout", args.GetValue(1, row)}}));
	forwarded.SetCardinality(args.size());
	PdfFamilyText(forwarded, state, result);
}

static void PdfFamilyRender(DataChunk &args, ExpressionState &state, Vector &result) {
	result.SetVectorType(VectorType::FLAT_VECTOR);
	auto &context = state.GetContext();
	bool blob = args.data[0].GetType().id() == LogicalTypeId::BLOB;
	for (idx_t row = 0; row < args.size(); row++) {
		context.BlockingInterruptCheck();
		auto input = args.GetValue(0, row), page = args.GetValue(1, row);
		if (input.IsNull() || page.IsNull() || (args.ColumnCount() > 2 && args.GetValue(2, row).IsNull())) {
			FlatVector::SetNull(result, row, true);
			continue;
		}
		PdfFamilyOptions opt =
		    args.ColumnCount() > 2 ? PdfFamilyOptions(args.GetValue(2, row), "pdf_render") : PdfFamilyOptions();
		opt.Validate("pdf_render", {"format", "dpi", "password"});
		if (opt.HasNull()) {
			FlatVector::SetNull(result, row, true);
			continue;
		}
		auto format = StringUtil::Lower(opt.Text("format", "png"));
		if (format != "png" && format != "svg")
			throw InvalidInputException("pdf_render: unknown format '%s'", format);
		string value = StringValue::Get(input), bytes;
		if (!blob)
			PdfCheckAccess(context, value);
		if (blob)
			bytes = value;
		else
			ReadAllBytes(context, value, bytes);
		auto doc = LoadDoc("pdf_render", bytes, opt.Text("password"), blob ? "<blob>" : value);
		auto page_no = IntegerValue::Get(page), dpi = opt.Int("dpi", 150);
		auto output = format == "png" ? DocToPng(*doc, page_no, dpi) : DocToSvg(*doc, page_no, dpi);
		result.SetValue(row, Value::BLOB(const_data_ptr_cast(output.data()), output.size()));
	}
}

static void PdfFamilyMerge(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &context = state.GetContext();
	result.SetVectorType(VectorType::FLAT_VECTOR);
	for (idx_t row = 0; row < args.size(); row++) {
		context.BlockingInterruptCheck();
		auto input = args.GetValue(0, row), output = args.GetValue(1, row);
		if (input.IsNull() || output.IsNull() || (args.ColumnCount() > 2 && args.GetValue(2, row).IsNull())) {
			FlatVector::SetNull(result, row, true);
			continue;
		}
		PdfFamilyOptions opt =
		    args.ColumnCount() > 2 ? PdfFamilyOptions(args.GetValue(2, row), "pdf_merge") : PdfFamilyOptions();
		if (opt.HasNull()) {
			FlatVector::SetNull(result, row, true);
			continue;
		}
		const auto out = StringValue::Get(output);
		PdfCheckAccess(context, out);
		vector<string> paths;
		for (auto &path : ListValue::GetChildren(input)) {
			if (path.IsNull()) {
				throw InvalidInputException("pdf_merge: input list contains a NULL path");
			}
			paths.push_back(StringValue::Get(path));
			PdfCheckAccess(context, paths.back());
		}
		result.SetValue(row, Value(PdfMergeImpl(paths, out, opt.Text("password"))));
	}
}

static void PdfFamilyPages(DataChunk &args, ExpressionState &state, Vector &result) {
	PdfCheckPairArgs(state.GetContext(), args);
	result.SetVectorType(VectorType::FLAT_VECTOR);
	for (idx_t row = 0; row < args.size(); row++) {
		state.GetContext().BlockingInterruptCheck();
		auto input = args.GetValue(0, row), output = args.GetValue(1, row), ranges = args.GetValue(2, row);
		if (input.IsNull() || output.IsNull() || ranges.IsNull() ||
		    (args.ColumnCount() > 3 && args.GetValue(3, row).IsNull())) {
			FlatVector::SetNull(result, row, true);
			continue;
		}
		if (ranges.type().id() == LogicalTypeId::STRUCT) {
			PdfFamilyOptions opt(ranges, "pdf_pages");
			opt.Validate("pdf_pages", {"rotate", "rotate_pages", "password"});
			if (opt.HasNull()) {
				FlatVector::SetNull(result, row, true);
				continue;
			}
			if (!opt.Has("rotate"))
				throw InvalidInputException("pdf_pages: rotation requires rotate");
			result.SetValue(row,
			                Value(PdfRotateImpl(StringValue::Get(input), StringValue::Get(output), opt.Int("rotate", 0),
			                                    opt.Text("rotate_pages", "all"), opt.Text("password"))));
			continue;
		}
		PdfFamilyOptions opt =
		    args.ColumnCount() > 3 ? PdfFamilyOptions(args.GetValue(3, row), "pdf_pages") : PdfFamilyOptions();
		opt.Validate("pdf_pages", {"rotate", "rotate_pages", "password"});
		if (opt.HasNull()) {
			FlatVector::SetNull(result, row, true);
			continue;
		}
		if (opt.Has("rotate_pages") && !opt.Has("rotate"))
			throw InvalidInputException("pdf_pages: rotate_pages requires rotate");
		string in = StringValue::Get(input), out = StringValue::Get(output), range = StringValue::Get(ranges);
		if (!opt.Has("rotate")) {
			result.SetValue(row, Value(PdfPagesImpl(in, out, range, opt.Text("password"))));
			continue;
		}
		auto degrees = opt.Int("rotate", 0);
		if (degrees % 90 != 0)
			throw InvalidInputException("pdf_pages: rotate must be a multiple of 90");
		PdfOpsCheckInOut("pdf_pages", in, out);
		try {
			AtomicPdfOutput intermediate(out), staged(out);
			const auto password = opt.Text("password");
			pdf_qpdf::Pages(in, intermediate.TempPath(), range, password);
			auto pages = opt.Text("rotate_pages", "all");
			pdf_qpdf::Rotate(intermediate.TempPath(), staged.TempPath(), degrees, StringUtil::Lower(pages) == "all",
			                 pages, password);
			staged.Commit();
		} catch (const std::exception &e) {
			ThrowPdfError("pdf_pages", in, e);
		}
		result.SetValue(row, Value(out));
	}
}

static void PdfFamilyStamp(DataChunk &args, ExpressionState &state, Vector &result) {
	PdfCheckPairArgs(state.GetContext(), args);
	result.SetVectorType(VectorType::FLAT_VECTOR);
	for (idx_t row = 0; row < args.size(); row++) {
		state.GetContext().BlockingInterruptCheck();
		auto input = args.GetValue(0, row), output = args.GetValue(1, row), options = args.GetValue(2, row);
		if (input.IsNull() || output.IsNull() || options.IsNull()) {
			FlatVector::SetNull(result, row, true);
			continue;
		}
		PdfFamilyOptions opt(options, "pdf_stamp");
		if (opt.Has("mode") && !opt.values.at("mode").IsNull()) {
			auto m = StringUtil::Lower(opt.Text("mode"));
			if (m == "watermark")
				opt.Validate("pdf_stamp", {"mode", "text", "opacity", "password"});
			else if (m == "bates")
				opt.Validate("pdf_stamp", {"mode", "prefix", "start", "password"});
			else
				throw InvalidInputException("pdf_stamp: mode must be watermark or bates");
		}
		if (opt.HasNull()) {
			FlatVector::SetNull(result, row, true);
			continue;
		}
		auto mode = StringUtil::Lower(opt.Text("mode"));
		string in = StringValue::Get(input), out = StringValue::Get(output);
		if (mode == "watermark") {
			if (!opt.Has("text"))
				throw InvalidInputException("pdf_stamp: watermark requires text");
			result.SetValue(row, Value(PdfWatermarkImpl(in, out, opt.Text("text"), opt.Double("opacity", 0.30),
			                                            opt.Text("password"))));
		} else if (mode == "bates") {
			if (!opt.Has("prefix") || !opt.Has("start"))
				throw InvalidInputException("pdf_stamp: bates requires prefix and start");
			result.SetValue(
			    row, Value(PdfBatesImpl(in, out, opt.Text("prefix"), opt.BigInt("start", 0), opt.Text("password"))));
		} else
			throw InvalidInputException("pdf_stamp: mode must be watermark or bates");
	}
}

static void PdfFamilyRewrite(DataChunk &args, ExpressionState &state, Vector &result) {
	PdfCheckPairArgs(state.GetContext(), args);
	result.SetVectorType(VectorType::FLAT_VECTOR);
	for (idx_t row = 0; row < args.size(); row++) {
		state.GetContext().BlockingInterruptCheck();
		auto input = args.GetValue(0, row), output = args.GetValue(1, row), options = args.GetValue(2, row);
		if (input.IsNull() || output.IsNull() || options.IsNull()) {
			FlatVector::SetNull(result, row, true);
			continue;
		}
		PdfFamilyOptions opt(options, "pdf_rewrite");
		if (opt.Has("mode") && !opt.values.at("mode").IsNull()) {
			auto m = StringUtil::Lower(opt.Text("mode"));
			if (m == "encrypt")
				opt.Validate("pdf_rewrite", {"mode", "password", "owner_password"});
			else if (m == "compress" || m == "decrypt" || m == "repair")
				opt.Validate("pdf_rewrite", {"mode", "password"});
			else
				throw InvalidInputException("pdf_rewrite: mode must be compress, repair, encrypt or decrypt");
		}
		if (opt.HasNull()) {
			FlatVector::SetNull(result, row, true);
			continue;
		}
		auto mode = StringUtil::Lower(opt.Text("mode"));
		string in = StringValue::Get(input), out = StringValue::Get(output);
		if (mode == "compress") {
			result.SetValue(row, Value(PdfCompressImpl(in, out, opt.Text("password"))));
		} else if (mode == "encrypt") {
			if (!opt.Has("password"))
				throw InvalidInputException("pdf_rewrite: encrypt requires password");
			result.SetValue(row, Value(PdfEncryptImpl(in, out, opt.Text("password"), opt.Text("owner_password"))));
		} else if (mode == "decrypt") {
			if (!opt.Has("password"))
				throw InvalidInputException("pdf_rewrite: decrypt requires password");
			result.SetValue(row, Value(PdfDecryptImpl(in, out, opt.Text("password"))));
		} else if (mode == "repair") {
			result.SetValue(row, Value(PdfStagedOperation("pdf_rewrite", in, out, [&](const string &path) {
				                pdf_qpdf::Repair(in, path, opt.Text("password"));
			                })));
		} else
			throw InvalidInputException("pdf_rewrite: mode must be compress, repair, encrypt or decrypt");
	}
}

// Field names and values as text; NULL is empty, which clears the field.
static std::vector<pdf_qpdf::FormValue> PdfFormValues(const Value &fields) {
	std::vector<pdf_qpdf::FormValue> result;
	auto add = [&](const string &name, const Value &value) {
		result.push_back(
		    {name, value.IsNull() ? string() : StringValue::Get(value.DefaultCastAs(LogicalType::VARCHAR))});
	};
	if (fields.type().id() == LogicalTypeId::MAP) {
		for (auto &entry : MapValue::GetChildren(fields)) {
			auto &pair = StructValue::GetChildren(entry);
			add(StringValue::Get(pair[0]), pair[1]);
		}
		return result;
	}
	auto &types = StructType::GetChildTypes(fields.type());
	auto &values = StructValue::GetChildren(fields);
	for (idx_t i = 0; i < types.size(); i++)
		add(types[i].first.GetIdentifierName(), values[i]);
	return result;
}

static void PdfFamilyFillForm(DataChunk &args, ExpressionState &state, Vector &result) {
	PdfCheckPairArgs(state.GetContext(), args);
	result.SetVectorType(VectorType::FLAT_VECTOR);
	for (idx_t row = 0; row < args.size(); row++) {
		state.GetContext().BlockingInterruptCheck();
		auto input = args.GetValue(0, row), output = args.GetValue(1, row), fields = args.GetValue(2, row);
		if (input.IsNull() || output.IsNull() || fields.IsNull() ||
		    (args.ColumnCount() > 3 && args.GetValue(3, row).IsNull())) {
			FlatVector::SetNull(result, row, true);
			continue;
		}
		PdfFamilyOptions opt =
		    args.ColumnCount() > 3 ? PdfFamilyOptions(args.GetValue(3, row), "pdf_fill_form") : PdfFamilyOptions();
		if (opt.HasNull()) {
			FlatVector::SetNull(result, row, true);
			continue;
		}
		string in = StringValue::Get(input), out = StringValue::Get(output);
		auto flatten = opt.Has("flatten") && BooleanValue::Get(opt.values.at("flatten"));
		result.SetValue(row, Value(PdfStagedOperation("pdf_fill_form", in, out, [&](const string &path) {
			                pdf_qpdf::FillForm(in, path, PdfFormValues(fields), flatten, opt.Text("password"));
		                })));
	}
}

void RegisterScalarFamilies(PdfRegistry &registry) {
	ScalarFunctionSet image_ocr("ocr_image");
	image_ocr.AddFunction(ScalarFunction({LogicalType::BLOB}, LogicalType::VARCHAR, PdfFamilyOcrImage));
	ScalarFunction image_ocr_options({LogicalType::BLOB, LogicalType::ANY}, LogicalType::VARCHAR, PdfFamilyOcrImage);
	image_ocr_options.SetResolveTypesCallback(PdfFamilyResolveOptions);
	image_ocr.AddFunction(std::move(image_ocr_options));
	registry.RegisterFunction(std::move(image_ocr));
	ScalarFunctionSet image_barcodes("image_barcodes");
	image_barcodes.AddFunction(
	    ScalarFunction({LogicalType::BLOB}, LogicalType::LIST(ImageBarcodeType()), PdfFamilyImageBarcodes));
	ScalarFunction image_barcodes_options({LogicalType::BLOB, LogicalType::ANY}, LogicalType::LIST(ImageBarcodeType()),
	                                      PdfFamilyImageBarcodes);
	image_barcodes_options.SetResolveTypesCallback(PdfFamilyResolveOptions);
	image_barcodes.AddFunction(std::move(image_barcodes_options));
	registry.RegisterFunction(std::move(image_barcodes));
	ScalarFunctionSet text_set("pdf_text"), render_set("pdf_render");
	for (auto input : {LogicalType::VARCHAR, LogicalType::BLOB}) {
		text_set.AddFunction(ScalarFunction({input}, LogicalType::VARCHAR, PdfFamilyText));
		text_set.AddFunction(ScalarFunction({input, LogicalType::ANY}, LogicalType::VARCHAR, PdfFamilyText));
		render_set.AddFunction(ScalarFunction({input, LogicalType::INTEGER}, LogicalType::BLOB, PdfFamilyRender));
		render_set.AddFunction(
		    ScalarFunction({input, LogicalType::INTEGER, LogicalType::ANY}, LogicalType::BLOB, PdfFamilyRender));
	}
	text_set.ApplyToFunctions([](ScalarFunction &f) {
		f.SetStability(FunctionStability::CONSISTENT_WITHIN_QUERY);
		if (f.GetSignature().GetParameterCount() == 2)
			f.SetResolveTypesCallback(PdfFamilyResolveOptions);
	});
	render_set.ApplyToFunctions([](ScalarFunction &f) {
		f.SetStability(FunctionStability::CONSISTENT_WITHIN_QUERY);
		if (f.GetSignature().GetParameterCount() == 3)
			f.SetResolveTypesCallback(PdfFamilyResolveOptions);
	});
	registry.RegisterFunction(std::move(text_set));
	ScalarFunctionSet legacy_text("pdf_to_text");
	for (auto input : {LogicalType::VARCHAR, LogicalType::BLOB}) {
		legacy_text.AddFunction(ScalarFunction({input}, LogicalType::VARCHAR, PdfLegacyText));
		legacy_text.AddFunction(ScalarFunction({input, LogicalType::VARCHAR}, LogicalType::VARCHAR, PdfLegacyText));
	}
	legacy_text.ApplyToFunctions([](ScalarFunction &f) { f.SetStability(FunctionStability::CONSISTENT_WITHIN_QUERY); });
	registry.RegisterFunction(std::move(legacy_text));
	registry.RegisterFunction(std::move(render_set));
	ScalarFunctionSet merge("pdf_merge");
	const auto paths = LogicalType::LIST(LogicalType::VARCHAR);
	merge.AddFunction(ScalarFunction({paths, LogicalType::VARCHAR}, LogicalType::VARCHAR, PdfFamilyMerge));
	ScalarFunction merge_options({paths, LogicalType::VARCHAR, LogicalType::ANY}, LogicalType::VARCHAR, PdfFamilyMerge);
	merge_options.SetResolveTypesCallback(PdfFamilyResolveOptions);
	merge.AddFunction(std::move(merge_options));
	registry.RegisterVolatile(std::move(merge));
	ScalarFunctionSet pages("pdf_pages");
	pages.AddFunction(ScalarFunction({LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR},
	                                 LogicalType::VARCHAR, PdfFamilyPages));
	ScalarFunction rotate({LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::ANY}, LogicalType::VARCHAR,
	                      PdfFamilyPages);
	rotate.SetResolveTypesCallback(PdfFamilyResolveOptions);
	pages.AddFunction(std::move(rotate));
	pages.AddFunction(
	    ScalarFunction({LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::ANY},
	                   LogicalType::VARCHAR, PdfFamilyPages));
	pages.ApplyToFunctions([](ScalarFunction &f) {
		f.SetVolatile();
		if (f.GetSignature().GetParameterCount() == 4)
			f.SetResolveTypesCallback(PdfFamilyResolveOptions);
	});
	registry.RegisterFunction(std::move(pages));
	ScalarFunction stamp("pdf_stamp", {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::ANY},
	                     LogicalType::VARCHAR, PdfFamilyStamp);
	stamp.SetVolatile();
	stamp.SetResolveTypesCallback(PdfFamilyResolveOptions);
	registry.RegisterFunction(std::move(stamp));
	ScalarFunctionSet fill_form("pdf_fill_form");
	ScalarFunction fill({LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::ANY}, LogicalType::VARCHAR,
	                    PdfFamilyFillForm);
	fill.SetResolveTypesCallback(PdfFillFormResolveFields);
	fill_form.AddFunction(std::move(fill));
	ScalarFunction fill_options({LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::ANY, LogicalType::ANY},
	                            LogicalType::VARCHAR, PdfFamilyFillForm);
	fill_options.SetResolveTypesCallback([](ResolveScalarFunctionTypesInput &input) {
		PdfFillFormResolveFields(input);
		PdfFamilyResolveOptions(input);
	});
	fill_form.AddFunction(std::move(fill_options));
	registry.RegisterVolatile(std::move(fill_form));
	ScalarFunction rewrite("pdf_rewrite", {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::ANY},
	                       LogicalType::VARCHAR, PdfFamilyRewrite);
	rewrite.SetVolatile();
	rewrite.SetResolveTypesCallback(PdfFamilyResolveOptions);
	registry.RegisterFunction(std::move(rewrite));
}

} // namespace pdf
} // namespace duckdb
