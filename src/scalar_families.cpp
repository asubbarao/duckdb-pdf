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

enum class OptionType { TEXT, NUMBER, BOOLEAN, MAP };

// The fields that the options STRUCT of a function takes. The one with `choices`, format or
// mode, selects what the function does; `only_for` names the choices that a field is for.
struct ScalarOption {
	const char *function;
	const char *name;
	OptionType type;
	const char *choices;
	const char *only_for;
};

static const ScalarOption SCALAR_OPTIONS[] = {
    {"pdf_text", "format", OptionType::TEXT, "text,markdown,html,xml,json", nullptr},
    {"pdf_text", "layout", OptionType::TEXT, nullptr, "text"},
    {"pdf_text", "first_page", OptionType::NUMBER, nullptr, "text,markdown,html,xml"},
    {"pdf_text", "last_page", OptionType::NUMBER, nullptr, "text,markdown,html,xml"},
    {"pdf_text", "auto_ocr", OptionType::BOOLEAN, nullptr, "markdown"},
    {"pdf_text", "password", OptionType::TEXT, nullptr, nullptr},
    {"pdf_render", "format", OptionType::TEXT, "png,svg", nullptr},
    {"pdf_render", "dpi", OptionType::NUMBER, nullptr, nullptr},
    {"pdf_render", "password", OptionType::TEXT, nullptr, nullptr},
    {"pdf_merge", "password", OptionType::TEXT, nullptr, nullptr},
    {"pdf_pages", "rotate", OptionType::NUMBER, nullptr, nullptr},
    {"pdf_pages", "rotate_pages", OptionType::TEXT, nullptr, nullptr},
    {"pdf_pages", "password", OptionType::TEXT, nullptr, nullptr},
    {"pdf_stamp", "mode", OptionType::TEXT, "watermark,bates", nullptr},
    {"pdf_stamp", "text", OptionType::TEXT, nullptr, "watermark"},
    {"pdf_stamp", "opacity", OptionType::NUMBER, nullptr, "watermark"},
    {"pdf_stamp", "prefix", OptionType::TEXT, nullptr, "bates"},
    {"pdf_stamp", "start", OptionType::NUMBER, nullptr, "bates"},
    {"pdf_stamp", "password", OptionType::TEXT, nullptr, nullptr},
    {"pdf_fill_form", "flatten", OptionType::BOOLEAN, nullptr, nullptr},
    {"pdf_fill_form", "password", OptionType::TEXT, nullptr, nullptr},
    {"pdf_rewrite", "mode", OptionType::TEXT, "compress,repair,encrypt,decrypt", nullptr},
    {"pdf_rewrite", "password", OptionType::TEXT, nullptr, nullptr},
    {"pdf_rewrite", "owner_password", OptionType::TEXT, nullptr, "encrypt"},
    {"ocr_image", "language", OptionType::TEXT, nullptr, nullptr},
    {"ocr_image", "format", OptionType::TEXT, nullptr, nullptr},
    {"ocr_image", "psm", OptionType::NUMBER, nullptr, nullptr},
    {"ocr_image", "oem", OptionType::NUMBER, nullptr, nullptr},
    {"ocr_image", "dpi", OptionType::NUMBER, nullptr, nullptr},
    {"ocr_image", "preprocess", OptionType::BOOLEAN, nullptr, nullptr},
    {"ocr_image", "smooth", OptionType::NUMBER, nullptr, nullptr},
    {"ocr_image", "tessdata_dir", OptionType::TEXT, nullptr, nullptr},
    {"ocr_image", "vars", OptionType::MAP, nullptr, nullptr},
    {"ocr_image", "config", OptionType::TEXT, nullptr, nullptr},
    {"ocr_image", "backend", OptionType::TEXT, nullptr, nullptr},
    {"image_barcodes", "symbologies", OptionType::TEXT, nullptr, nullptr},
};

static const ScalarOption *FindScalarOption(const string &function, const string &name) {
	for (auto &option : SCALAR_OPTIONS) {
		if (function == option.function && name == option.name) {
			return &option;
		}
	}
	return nullptr;
}

static vector<string> ScalarOptionNames(const string &function) {
	vector<string> names;
	for (auto &option : SCALAR_OPTIONS) {
		if (function == option.function) {
			names.push_back(option.name);
		}
	}
	return names;
}

static string ScalarOptionName(const string &function, const Identifier &field) {
	auto name = StringUtil::Lower(field.GetIdentifierName());
	return function == "ocr_image" ? OcrImageOptionName(name) : name;
}

static void PdfFamilyResolveOptions(ResolveScalarFunctionTypesInput &input) {
	auto &function = input.GetBoundFunction();
	auto index = input.GetArgumentCount() - 1;
	auto &type = input.GetArgumentType(index);
	if (type.id() == LogicalTypeId::UNKNOWN)
		throw ParameterNotResolvedException();
	if (type.id() == LogicalTypeId::SQLNULL)
		return;
	auto name = function.GetName().GetIdentifierName();
	const auto names = ScalarOptionNames(name);
	if (type.id() != LogicalTypeId::STRUCT)
		throw BinderException("%s: options must be a STRUCT, such as {%s: ...}, not %s; the options are %s", name,
		                      names[0], type.ToString(), QuotedList(names));
	for (auto &field : StructType::GetChildTypes(type)) {
		auto key = ScalarOptionName(name, field.first);
		auto option = FindScalarOption(name, key);
		if (!option)
			throw BinderException("%s: unknown option '%s'; the options are %s", name, key, QuotedList(names));
		if (field.second.id() == LogicalTypeId::SQLNULL)
			continue;
		const char *expected = nullptr;
		if (option->type == OptionType::NUMBER && !field.second.IsNumeric())
			expected = "numeric";
		else if (option->type == OptionType::BOOLEAN && field.second.id() != LogicalTypeId::BOOLEAN)
			expected = "BOOLEAN";
		else if (option->type == OptionType::MAP && field.second.id() != LogicalTypeId::MAP)
			expected = "MAP";
		else if (option->type == OptionType::TEXT && field.second.id() != LogicalTypeId::VARCHAR)
			expected = "VARCHAR";
		if (expected)
			throw BinderException("%s: option '%s' must be %s, not %s", name, key, expected, field.second.ToString());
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
			values.emplace(ScalarOptionName(function, types[i].first), children[i]);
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
	// The format or mode in lower case. Throws when it is not one of the choices, or when an
	// option is given that is for another one. NULL is left to HasNull.
	string Selected(const char *function, const char *selector, const char *fallback = nullptr) const {
		const auto choices = StringUtil::Split(FindScalarOption(function, selector)->choices, ',');
		auto given = values.find(selector);
		if (given == values.end() && !fallback) {
			throw InvalidInputException("%s: option '%s' is required: %s", function, selector, QuotedList(choices));
		}
		if (given != values.end() && given->second.IsNull()) {
			return "";
		}
		const auto selected = StringUtil::Lower(Text(selector, fallback ? fallback : ""));
		if (std::find(choices.begin(), choices.end(), selected) == choices.end()) {
			throw InvalidInputException("%s: unknown %s '%s'; it must be one of %s", function, selector, selected,
			                            QuotedList(choices));
		}
		for (auto &item : values) {
			auto only_for = FindScalarOption(function, item.first)->only_for;
			if (!only_for) {
				continue;
			}
			const auto users = StringUtil::Split(only_for, ',');
			if (std::find(users.begin(), users.end(), selected) == users.end()) {
				throw InvalidInputException("%s: inapplicable option '%s': it is for %s %s, not '%s'", function,
				                            item.first, selector, QuotedList(users), selected);
			}
		}
		return selected;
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
		pdf_ocr::Options o;
		for (auto &option : opt.values) {
			SetOcrImageOption(o, option.first, option.second);
		}
		CheckOcrImageOptions(context, o);
		try {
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

static PdfOptions TextOptions(const PdfFamilyOptions &opt) {
	PdfOptions options;
	options.function = "pdf_text";
	options.password = opt.Text("password");
	options.layout = opt.Text("layout", "auto");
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
		const auto format = opt.Selected("pdf_text", "format", "text");
		if (opt.HasNull()) {
			FlatVector::SetNull(result, row, true);
			continue;
		}
		const auto options = TextOptions(opt);
		auto value = StringValue::Get(input);
		if (!blob)
			PdfCheckAccess(context, value);
		FileBytes storage;
		const auto &bytes = blob ? value : BorrowAllBytes(context, value, storage);
		if (format == "json") {
			try {
				result.SetValue(row, Value(pdf_qpdf::WriteJson(bytes, options.password, 2)));
			} catch (const std::exception &e) {
				ThrowPdfError("pdf_text", blob ? "<blob>" : value, e);
			}
			continue;
		}
		if (format == "markdown") {
			result.SetValue(row, Value(DocToMarkdown(context, bytes, blob ? "<blob>" : value, options)));
			continue;
		}
		auto doc = LoadDoc("pdf_text", bytes, options.password, blob ? "<blob>" : value);
		string output = format == "text"   ? DocToText(doc, options)
		                : format == "html" ? DocToHtml(doc, options)
		                                   : DocToXml(doc, options);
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
		const auto format = opt.Selected("pdf_render", "format", "png");
		if (opt.HasNull()) {
			FlatVector::SetNull(result, row, true);
			continue;
		}
		const auto value = StringValue::Get(input);
		if (!blob)
			PdfCheckAccess(context, value);
		FileBytes storage;
		const auto &bytes = blob ? value : BorrowAllBytes(context, value, storage);
		auto doc = LoadDoc("pdf_render", bytes, opt.Text("password"), blob ? "<blob>" : value);
		auto output = RenderPage(context, doc, IntegerValue::Get(page), opt.Int("dpi", 150), format);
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
			if (opt.HasNull()) {
				FlatVector::SetNull(result, row, true);
				continue;
			}
			if (!opt.Has("rotate"))
				throw InvalidInputException("pdf_pages: without a range of pages, option 'rotate' is required");
			result.SetValue(row,
			                Value(PdfRotateImpl(StringValue::Get(input), StringValue::Get(output), opt.Int("rotate", 0),
			                                    opt.Text("rotate_pages", "all"), opt.Text("password"))));
			continue;
		}
		PdfFamilyOptions opt =
		    args.ColumnCount() > 3 ? PdfFamilyOptions(args.GetValue(3, row), "pdf_pages") : PdfFamilyOptions();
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
		const auto mode = opt.Selected("pdf_stamp", "mode");
		if (opt.HasNull()) {
			FlatVector::SetNull(result, row, true);
			continue;
		}
		string in = StringValue::Get(input), out = StringValue::Get(output);
		if (mode == "watermark") {
			if (!opt.Has("text"))
				throw InvalidInputException("pdf_stamp: watermark requires text");
			result.SetValue(row, Value(PdfWatermarkImpl(in, out, opt.Text("text"), opt.Double("opacity", 0.30),
			                                            opt.Text("password"))));
		} else {
			if (!opt.Has("prefix") || !opt.Has("start"))
				throw InvalidInputException("pdf_stamp: bates requires prefix and start");
			result.SetValue(
			    row, Value(PdfBatesImpl(in, out, opt.Text("prefix"), opt.BigInt("start", 0), opt.Text("password"))));
		}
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
		const auto mode = opt.Selected("pdf_rewrite", "mode");
		if (opt.HasNull()) {
			FlatVector::SetNull(result, row, true);
			continue;
		}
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
		} else {
			result.SetValue(row, Value(PdfStagedOperation("pdf_rewrite", in, out, [&](const string &path) {
				                pdf_qpdf::Repair(in, path, opt.Text("password"));
			                })));
		}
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
