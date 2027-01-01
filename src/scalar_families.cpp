// Scalar functions with an options STRUCT.
#include "barcode_content.hpp"
#include "document_ops.hpp"
#include "inspect_document.hpp"
#include "registry.hpp"
#include "export_markdown.hpp"
#include "export_text.hpp"
#include "ocr_image.hpp"
#include "pdf_input.hpp"
#include "pdf_options.hpp"
#include "pdf_output.hpp"
#include "render_pages.hpp"
#include "vision_ocr.hpp"

#include <fstream>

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
    {"pdf_rewrite", "mode", OptionType::TEXT, "compress,repair,encrypt,decrypt,revision", nullptr},
    {"pdf_rewrite", "password", OptionType::TEXT, nullptr, nullptr},
    {"pdf_rewrite", "owner_password", OptionType::TEXT, nullptr, "encrypt"},
    {"pdf_rewrite", "revision", OptionType::NUMBER, nullptr, "revision"},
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
    {"ocr_image", "endpoint", OptionType::TEXT, nullptr, nullptr},
    {"image_barcodes", "symbologies", OptionType::TEXT, nullptr, nullptr},
    {"image_objects", "kind", OptionType::TEXT, "labels,faces,people,animals,rectangles", nullptr},
    {"image_document", "language", OptionType::TEXT, nullptr, nullptr},
    {"image_document", "custom_words", OptionType::TEXT, nullptr, nullptr},
    {"pdf_page_count", "password", OptionType::TEXT, nullptr, nullptr},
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
		string endpoint;
		for (auto &option : opt.values) {
			SetOcrImageOption(o, endpoint, option.first, option.second);
		}
		FinishOcrImageOptions(context, o, endpoint);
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
	                            {"y1", LogicalType::DOUBLE},
	                            {"kind", LogicalType::VARCHAR},
	                            {"fields", LogicalType::MAP(LogicalType::VARCHAR, LogicalType::VARCHAR)}});
}

static vector<string> SplitWords(const string &list) {
	vector<string> words;
	for (auto &word : StringUtil::Split(list, ',')) {
		StringUtil::Trim(word);
		if (!word.empty()) {
			words.push_back(word);
		}
	}
	return words;
}

static void PdfFamilyImageBarcodes(DataChunk &args, ExpressionState &state, Vector &result) {
	result.SetVectorType(VectorType::FLAT_VECTOR);
	auto &context = state.GetContext();
	auto barcode_type = ImageBarcodeType();
	const int this_year = Date::ExtractYear(Timestamp::GetDate(Timestamp::GetCurrentTimestamp()));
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
			symbologies = SplitWords(opt.Text("symbologies"));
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
			const auto content = pdf_ocr::ReadBarcodeContent(b.payload, b.symbology, b.gs1, this_year);
			vector<Value> names, values;
			for (auto &field : content.fields) {
				names.emplace_back(field.first);
				values.emplace_back(field.second);
			}
			barcodes.push_back(Value::STRUCT(
			    barcode_type,
			    {Value(b.symbology), b.has_payload ? Value(b.payload) : Value(LogicalType::VARCHAR),
			     b.has_payload_bytes ? Value::BLOB(const_data_ptr_cast(b.payload_bytes.data()), b.payload_bytes.size())
			                         : Value(LogicalType::BLOB),
			     b.has_supplemental ? Value(b.supplemental) : Value(LogicalType::VARCHAR), Value::BOOLEAN(b.gs1),
			     Value::BOOLEAN(b.color_inverted), Value::DOUBLE(b.confidence), Value::DOUBLE(b.x0),
			     Value::DOUBLE(b.y0), Value::DOUBLE(b.x1), Value::DOUBLE(b.y1),
			     b.has_payload ? Value(content.kind) : Value(LogicalType::VARCHAR),
			     Value::MAP(LogicalType::VARCHAR, LogicalType::VARCHAR, std::move(names), std::move(values))}));
		}
		result.SetValue(row, Value::LIST(barcode_type, std::move(barcodes)));
	}
}

//===--------------------------------------------------------------------===//
// image_objects, image_document, image_embedding, image_straighten: see vision_ocr.hpp
//===--------------------------------------------------------------------===//
static child_list_t<LogicalType> WithBox(child_list_t<LogicalType> fields) {
	for (auto corner : {"x0", "y0", "x1", "y1"}) {
		fields.emplace_back(corner, LogicalType::DOUBLE);
	}
	return fields;
}

static void AddBox(vector<Value> &fields, const pdf_ocr::PixelBox &box, bool known = true) {
	for (const double corner : {box.x0, box.y0, box.x1, box.y1}) {
		fields.push_back(known ? Value::DOUBLE(corner) : Value(LogicalType::DOUBLE));
	}
}

static Value TextOrNull(const string &text) {
	return text.empty() ? Value(LogicalType::VARCHAR) : Value(text);
}

static LogicalType ImageObjectType() {
	return LogicalType::STRUCT(WithBox({{"label", LogicalType::VARCHAR}, {"confidence", LogicalType::DOUBLE}}));
}

static LogicalType ImageParagraphType() {
	return LogicalType::STRUCT(WithBox({{"text", LogicalType::VARCHAR}}));
}

static LogicalType ImageTableType() {
	return LogicalType::STRUCT(WithBox({{"cells", LogicalType::LIST(LogicalType::LIST(LogicalType::VARCHAR))}}));
}

static LogicalType ImageListItemType() {
	return LogicalType::STRUCT({{"marker", LogicalType::VARCHAR}, {"text", LogicalType::VARCHAR}});
}

static LogicalType ImageListType() {
	return LogicalType::STRUCT(WithBox({{"items", LogicalType::LIST(ImageListItemType())}}));
}

static LogicalType ImageDataType() {
	return LogicalType::STRUCT(WithBox({{"kind", LogicalType::VARCHAR},
	                                    {"text", LogicalType::VARCHAR},
	                                    {"value", LogicalType::VARCHAR},
	                                    {"unit", LogicalType::VARCHAR}}));
}

static LogicalType ImageDocumentType() {
	return LogicalType::STRUCT({{"title", LogicalType::VARCHAR},
	                            {"text", LogicalType::VARCHAR},
	                            {"paragraphs", LogicalType::LIST(ImageParagraphType())},
	                            {"tables", LogicalType::LIST(ImageTableType())},
	                            {"lists", LogicalType::LIST(ImageListType())},
	                            {"data", LogicalType::LIST(ImageDataType())}});
}

static Value ImageDocumentValue(const pdf_ocr::VisionDocument &document) {
	vector<Value> paragraphs, tables, lists, data;
	for (auto &paragraph : document.paragraphs) {
		vector<Value> fields {Value(paragraph.text)};
		AddBox(fields, paragraph.box);
		paragraphs.push_back(Value::STRUCT(ImageParagraphType(), std::move(fields)));
	}
	for (auto &table : document.tables) {
		vector<Value> rows;
		for (auto &row : table.rows) {
			rows.push_back(Value::LIST(LogicalType::VARCHAR, vector<Value>(row.begin(), row.end())));
		}
		vector<Value> fields {Value::LIST(LogicalType::LIST(LogicalType::VARCHAR), std::move(rows))};
		AddBox(fields, table.box);
		tables.push_back(Value::STRUCT(ImageTableType(), std::move(fields)));
	}
	for (auto &list : document.lists) {
		vector<Value> items;
		for (auto &item : list.rows) {
			items.push_back(Value::STRUCT(ImageListItemType(), {TextOrNull(item[0]), Value(item[1])}));
		}
		vector<Value> fields {Value::LIST(ImageListItemType(), std::move(items))};
		AddBox(fields, list.box);
		lists.push_back(Value::STRUCT(ImageListType(), std::move(fields)));
	}
	for (auto &entry : document.data) {
		vector<Value> fields {Value(entry.kind), TextOrNull(entry.text), Value(entry.value), TextOrNull(entry.unit)};
		AddBox(fields, entry.box);
		data.push_back(Value::STRUCT(ImageDataType(), std::move(fields)));
	}
	return Value::STRUCT(ImageDocumentType(), {TextOrNull(document.title), Value(document.text),
	                                           Value::LIST(ImageParagraphType(), std::move(paragraphs)),
	                                           Value::LIST(ImageTableType(), std::move(tables)),
	                                           Value::LIST(ImageListType(), std::move(lists)),
	                                           Value::LIST(ImageDataType(), std::move(data))});
}

// Calls `read` with each picture and its options. A NULL picture or option gives NULL.
template <class READ>
static void ReadPictures(const char *function, DataChunk &args, ExpressionState &state, Vector &result, READ read) {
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
		    args.ColumnCount() > 1 ? PdfFamilyOptions(args.GetValue(1, row), function) : PdfFamilyOptions();
		if (opt.HasNull()) {
			FlatVector::SetNull(result, row, true);
			continue;
		}
		string_t bytes = StringValue::Get(image);
		try {
			result.SetValue(row,
			                read(reinterpret_cast<const unsigned char *>(bytes.GetDataUnsafe()), bytes.GetSize(), opt));
		} catch (const InvalidInputException &) {
			throw;
		} catch (const std::exception &e) {
			throw IOException("%s: %s", function, string(e.what()));
		}
	}
}

static void PdfFamilyImageObjects(DataChunk &args, ExpressionState &state, Vector &result) {
	ReadPictures("image_objects", args, state, result,
	             [](const unsigned char *data, size_t size, const PdfFamilyOptions &opt) {
		             vector<Value> objects;
		             const auto kind = opt.Selected("image_objects", "kind", "labels");
		             for (auto &object : pdf_ocr::DetectVisionObjects(data, size, kind)) {
			             vector<Value> fields {object.has_label ? Value(object.label) : Value(LogicalType::VARCHAR),
			                                   Value::DOUBLE(object.confidence)};
			             AddBox(fields, object.box, object.has_box);
			             objects.push_back(Value::STRUCT(ImageObjectType(), std::move(fields)));
		             }
		             return Value::LIST(ImageObjectType(), std::move(objects));
	             });
}

static void PdfFamilyImageDocument(DataChunk &args, ExpressionState &state, Vector &result) {
	ReadPictures("image_document", args, state, result,
	             [](const unsigned char *data, size_t size, const PdfFamilyOptions &opt) {
		             return ImageDocumentValue(pdf_ocr::ReadVisionDocument(data, size, opt.Text("language", "eng"),
		                                                                   SplitWords(opt.Text("custom_words"))));
	             });
}

static LogicalType ImageQualityType() {
	return LogicalType::STRUCT({{"width", LogicalType::INTEGER},
	                            {"height", LogicalType::INTEGER},
	                            {"sharpness", LogicalType::DOUBLE},
	                            {"tilt", LogicalType::DOUBLE}});
}

static void PdfFamilyImageQuality(DataChunk &args, ExpressionState &state, Vector &result) {
	ReadPictures(
	    "image_quality", args, state, result, [](const unsigned char *data, size_t size, const PdfFamilyOptions &) {
		    const auto quality = pdf_ocr::MeasureImage(data, size);
		    return Value::STRUCT(ImageQualityType(),
		                         {Value::INTEGER(quality.width), Value::INTEGER(quality.height),
		                          quality.sharpness < 0 ? Value(LogicalType::DOUBLE) : Value::DOUBLE(quality.sharpness),
		                          Value::DOUBLE(quality.tilt)});
	    });
}

static void PdfFamilyImageEmbedding(DataChunk &args, ExpressionState &state, Vector &result) {
	ReadPictures("image_embedding", args, state, result,
	             [](const unsigned char *data, size_t size, const PdfFamilyOptions &) {
		             vector<Value> numbers;
		             for (const float number : pdf_ocr::VisionEmbedding(data, size)) {
			             numbers.push_back(Value::FLOAT(number));
		             }
		             return Value::LIST(LogicalType::FLOAT, std::move(numbers));
	             });
}

static void PdfFamilyImageStraighten(DataChunk &args, ExpressionState &state, Vector &result) {
	ReadPictures(
	    "image_straighten", args, state, result, [](const unsigned char *data, size_t size, const PdfFamilyOptions &) {
		    const auto page = pdf_ocr::StraightenVisionPage(data, size);
		    return page.empty() ? Value(LogicalType::BLOB) : Value::BLOB(const_data_ptr_cast(page.data()), page.size());
	    });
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

// The document of the row before stays open: a query that draws or reads every page of a file
// names the file once for each page, and it can be far away or large.
class LastDocument {
public:
	LastDocument(ClientContext &context, const char *function, bool is_blob)
	    : context(context), function(function), is_blob(is_blob) {
	}
	// `input` is a path, or the file itself.
	PdfDocument &Open(const string &input, const string &password) {
		if (!is_blob) {
			PdfCheckAccess(context, input);
		}
		if (is_open && input == last_input && password == last_password) {
			return document;
		}
		is_open = false;
		document.Close(); // it borrows the bytes
		last_input = input;
		last_password = password;
		const auto &bytes = is_blob ? last_input : BorrowAllBytes(context, last_input, storage);
		document = LoadDoc(function, bytes, last_password, is_blob ? "<blob>" : last_input);
		is_open = true;
		return document;
	}

private:
	ClientContext &context;
	const char *function;
	const bool is_blob;
	string last_input, last_password;
	FileBytes storage;
	PdfDocument document;
	bool is_open = false;
};

static void PdfFamilyText(DataChunk &args, ExpressionState &state, Vector &result) {
	result.SetVectorType(VectorType::FLAT_VECTOR);
	auto &context = state.GetContext();
	bool blob = args.data[0].GetType().id() == LogicalTypeId::BLOB;
	LastDocument last(context, "pdf_text", blob);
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
		if (format != "json" && format != "markdown") {
			auto &doc = last.Open(value, options.password);
			result.SetValue(row, Value(format == "text"   ? DocToText(doc, options)
			                           : format == "html" ? DocToHtml(doc, options)
			                                              : DocToXml(doc, options)));
			continue;
		}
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
		result.SetValue(row, Value(DocToMarkdown(context, bytes, blob ? "<blob>" : value, options)));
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
	LastDocument last(context, "pdf_render", blob);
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
		auto &doc = last.Open(StringValue::Get(input), opt.Text("password"));
		auto output = RenderPage(context, doc, IntegerValue::Get(page), opt.Int("dpi", 150), format);
		result.SetValue(row, Value::BLOB(const_data_ptr_cast(output.data()), output.size()));
	}
}

// pdf_page_count(input [, {password: ...}]): how many pages a file or a BLOB has.
static void PdfFamilyPageCount(DataChunk &args, ExpressionState &state, Vector &result) {
	result.SetVectorType(VectorType::FLAT_VECTOR);
	auto &context = state.GetContext();
	LastDocument last(context, "pdf_page_count", args.data[0].GetType().id() == LogicalTypeId::BLOB);
	for (idx_t row = 0; row < args.size(); row++) {
		context.BlockingInterruptCheck();
		auto input = args.GetValue(0, row);
		if (input.IsNull() || (args.ColumnCount() > 1 && args.GetValue(1, row).IsNull())) {
			FlatVector::SetNull(result, row, true);
			continue;
		}
		PdfFamilyOptions opt =
		    args.ColumnCount() > 1 ? PdfFamilyOptions(args.GetValue(1, row), "pdf_page_count") : PdfFamilyOptions();
		if (opt.HasNull()) {
			FlatVector::SetNull(result, row, true);
			continue;
		}
		result.SetValue(row, Value::INTEGER(last.Open(StringValue::Get(input), opt.Text("password"))->pages()));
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
			result.SetValue(
			    row, Value(PdfRotateImpl(StringValue::Get(input), StringValue::Get(output), nullptr,
			                             opt.Int("rotate", 0), opt.Text("rotate_pages", "all"), opt.Text("password"))));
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
		result.SetValue(row, Value(PdfRotateImpl(in, out, &range, opt.Int("rotate", 0), opt.Text("rotate_pages", "all"),
		                                         opt.Text("password"))));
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

// The file as it was after one of its revisions: later ones are only appended, so it is the start of the file.
static void WriteRevision(ClientContext &context, const string &input, const string &output, int64_t revision) {
	FileBytes storage;
	const auto &bytes = BorrowAllBytes(context, input, storage);
	const auto ends = RevisionEnds(bytes);
	if (revision < 0 || revision >= static_cast<int64_t>(ends.size())) {
		throw InvalidInputException("pdf_rewrite: '%s' has %d revisions, counted from 0, and none with number %d",
		                            input, static_cast<int64_t>(ends.size()), revision);
	}
	std::ofstream file(output, std::ios::binary | std::ios::trunc);
	file.write(bytes.data(), static_cast<std::streamsize>(ends[static_cast<size_t>(revision)]));
	file.close();
	if (!file) {
		throw IOException("pdf_rewrite: could not write '%s'", output);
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
		} else if (mode == "revision") {
			if (!opt.Has("revision"))
				throw InvalidInputException("pdf_rewrite: mode 'revision' requires revision, the revision_index of "
				                            "pdf_objects kind revisions");
			const auto revision = opt.Int("revision", 0);
			result.SetValue(row, Value(PdfStagedOperation("pdf_rewrite", in, out, [&](const string &path) {
				                WriteRevision(state.GetContext(), in, path, revision);
			                })));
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
	auto register_picture_reader = [&](const char *name, const LogicalType &type, scalar_function_t function) {
		ScalarFunctionSet functions(name);
		functions.AddFunction(ScalarFunction({LogicalType::BLOB}, type, function));
		ScalarFunction with_options({LogicalType::BLOB, LogicalType::ANY}, type, function);
		with_options.SetResolveTypesCallback(PdfFamilyResolveOptions);
		functions.AddFunction(std::move(with_options));
		registry.RegisterFunction(std::move(functions));
	};
	register_picture_reader("image_objects", LogicalType::LIST(ImageObjectType()), PdfFamilyImageObjects);
	register_picture_reader("image_document", ImageDocumentType(), PdfFamilyImageDocument);
	registry.RegisterFunction(
	    ScalarFunction("image_quality", {LogicalType::BLOB}, ImageQualityType(), PdfFamilyImageQuality));
	registry.RegisterFunction(ScalarFunction("image_embedding", {LogicalType::BLOB},
	                                         LogicalType::LIST(LogicalType::FLOAT), PdfFamilyImageEmbedding));
	registry.RegisterFunction(
	    ScalarFunction("image_straighten", {LogicalType::BLOB}, LogicalType::BLOB, PdfFamilyImageStraighten));
	ScalarFunctionSet text_set("pdf_text"), render_set("pdf_render"), count_set("pdf_page_count");
	for (auto input : {LogicalType::VARCHAR, LogicalType::BLOB}) {
		count_set.AddFunction(ScalarFunction({input}, LogicalType::INTEGER, PdfFamilyPageCount));
		count_set.AddFunction(ScalarFunction({input, LogicalType::ANY}, LogicalType::INTEGER, PdfFamilyPageCount));
		text_set.AddFunction(ScalarFunction({input}, LogicalType::VARCHAR, PdfFamilyText));
		text_set.AddFunction(ScalarFunction({input, LogicalType::ANY}, LogicalType::VARCHAR, PdfFamilyText));
		render_set.AddFunction(ScalarFunction({input, LogicalType::INTEGER}, LogicalType::BLOB, PdfFamilyRender));
		render_set.AddFunction(
		    ScalarFunction({input, LogicalType::INTEGER, LogicalType::ANY}, LogicalType::BLOB, PdfFamilyRender));
	}
	count_set.ApplyToFunctions([](ScalarFunction &f) {
		f.SetStability(FunctionStability::CONSISTENT_WITHIN_QUERY);
		if (f.GetSignature().GetParameterCount() == 2)
			f.SetResolveTypesCallback(PdfFamilyResolveOptions);
	});
	registry.RegisterFunction(std::move(count_set));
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
