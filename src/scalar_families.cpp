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
// Without a format or kind the first choice counts, but a mode has to be given.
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
	string selected; // the format, mode or kind in lower case, see Select
	// `options` is a STRUCT: PdfFamilyResolveOptions lets nothing else through.
	PdfFamilyOptions(const Value &options, const char *function) {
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
	// Reads the option with choices, if the function has one. Throws when it is not one of them, or
	// when an option is given that is for another one. NULL is left to HasNull.
	void Select(const string &function) {
		const ScalarOption *selector = nullptr;
		for (auto &option : SCALAR_OPTIONS) {
			if (function == option.function && option.choices) {
				selector = &option;
			}
		}
		if (!selector) {
			return;
		}
		const string name = selector->name;
		const auto choices = StringUtil::Split(selector->choices, ',');
		auto given = values.find(name);
		if (given == values.end() && name == "mode") {
			throw InvalidInputException("%s: option '%s' is required: %s", function, name, QuotedList(choices));
		}
		if (given != values.end() && given->second.IsNull()) {
			return;
		}
		selected = StringUtil::Lower(Text(name, choices[0]));
		if (std::find(choices.begin(), choices.end(), selected) == choices.end()) {
			throw InvalidInputException("%s: unknown %s '%s'; it must be one of %s", function, name, selected,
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
				                            item.first, name, QuotedList(users), selected);
			}
		}
	}
};

// Sets each row of the result to what `answer` returns for the arguments of that row and its options.
// The options are argument number `options_at`, counted from 0, which a call can leave out. A NULL
// argument gives NULL; a NULL among the options is left to `answer`.
template <class ANSWER>
static void AnswerRowsWithNullOptions(const char *function, idx_t options_at, DataChunk &args, ExpressionState &state,
                                      Vector &result, ANSWER answer) {
	result.SetVectorType(VectorType::FLAT_VECTOR);
	for (idx_t row = 0; row < args.size(); row++) {
		state.GetContext().BlockingInterruptCheck();
		vector<Value> arguments;
		bool has_null = false;
		for (idx_t i = 0; i < args.ColumnCount(); i++) {
			arguments.push_back(args.GetValue(i, row));
			has_null = has_null || arguments.back().IsNull();
		}
		Value value;
		if (!has_null) {
			value = answer(arguments, arguments.size() > options_at ? PdfFamilyOptions(arguments[options_at], function)
			                                                        : PdfFamilyOptions());
		}
		if (value.IsNull()) {
			FlatVector::SetNull(result, row, true);
		} else {
			result.SetValue(row, value);
		}
	}
}

// The same, where a NULL option gives NULL too.
template <class ANSWER>
static void AnswerRows(const char *function, idx_t options_at, DataChunk &args, ExpressionState &state, Vector &result,
                       ANSWER answer) {
	AnswerRowsWithNullOptions(function, options_at, args, state, result,
	                          [&](const vector<Value> &arguments, PdfFamilyOptions opt) {
		                          opt.Select(function);
		                          return opt.HasNull() ? Value() : answer(arguments, opt);
	                          });
}

static void PdfFamilyOcrImage(DataChunk &args, ExpressionState &state, Vector &result) {
	AnswerRowsWithNullOptions(
	    "ocr_image", 1, args, state, result, [&](const vector<Value> &arguments, const PdfFamilyOptions &opt) {
		    pdf_ocr::Options o;
		    string endpoint;
		    for (auto &option : opt.values) {
			    SetOcrImageOption(o, endpoint, option.first, option.second);
		    }
		    FinishOcrImageOptions(state.GetContext(), o, endpoint);
		    try {
			    auto &image = StringValue::Get(arguments[0]);
			    return Value(
			        pdf_ocr::RecognizeImageBlob(reinterpret_cast<const unsigned char *>(image.data()), image.size(), o)
			            .text);
		    } catch (const std::exception &e) {
			    RethrowOcrImageError(e);
		    }
	    });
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
	auto barcode_type = ImageBarcodeType();
	const int this_year = Date::ExtractYear(Timestamp::GetDate(Timestamp::GetCurrentTimestamp()));
	auto read = [&](const vector<Value> &arguments, const PdfFamilyOptions &opt) {
		std::vector<std::string> symbologies;
		if (!opt.HasNull()) {
			symbologies = SplitWords(opt.Text("symbologies"));
		}
		auto &image = StringValue::Get(arguments[0]);
		std::vector<pdf_ocr::Barcode> found;
		try {
			found = pdf_ocr::DetectVisionBarcodes(reinterpret_cast<const unsigned char *>(image.data()), image.size(),
			                                      symbologies);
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
		return Value::LIST(barcode_type, std::move(barcodes));
	};
	AnswerRowsWithNullOptions("image_barcodes", 1, args, state, result, read);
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
	AnswerRows(function, 1, args, state, result, [&](const vector<Value> &arguments, const PdfFamilyOptions &opt) {
		auto &image = StringValue::Get(arguments[0]);
		try {
			return read(reinterpret_cast<const unsigned char *>(image.data()), image.size(), opt);
		} catch (const InvalidInputException &) {
			throw;
		} catch (const std::exception &e) {
			throw IOException("%s: %s", function, string(e.what()));
		}
	});
}

static void PdfFamilyImageObjects(DataChunk &args, ExpressionState &state, Vector &result) {
	ReadPictures("image_objects", args, state, result,
	             [](const unsigned char *data, size_t size, const PdfFamilyOptions &opt) {
		             vector<Value> objects;
		             for (auto &object : pdf_ocr::DetectVisionObjects(data, size, opt.selected)) {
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
	auto &context = state.GetContext();
	const bool blob = args.data[0].GetType().id() == LogicalTypeId::BLOB;
	LastDocument last(context, "pdf_text", blob);
	AnswerRows("pdf_text", 1, args, state, result, [&](const vector<Value> &arguments, const PdfFamilyOptions &opt) {
		const auto &format = opt.selected;
		const auto options = TextOptions(opt);
		const auto &value = StringValue::Get(arguments[0]);
		if (format != "json" && format != "markdown") {
			auto &doc = last.Open(value, options.password);
			return Value(format == "text"   ? DocToText(doc, options)
			             : format == "html" ? DocToHtml(doc, options)
			                                : DocToXml(doc, options));
		}
		if (!blob)
			PdfCheckAccess(context, value);
		FileBytes storage;
		const auto &bytes = blob ? value : BorrowAllBytes(context, value, storage);
		const string path = blob ? "<blob>" : value;
		if (format == "markdown") {
			return Value(DocToMarkdown(context, bytes, path, options));
		}
		try {
			return Value(pdf_qpdf::WriteJson(bytes, options.password, 2));
		} catch (const std::exception &e) {
			ThrowPdfError("pdf_text", path, e);
		}
	});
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
	auto &context = state.GetContext();
	LastDocument last(context, "pdf_render", args.data[0].GetType().id() == LogicalTypeId::BLOB);
	AnswerRows("pdf_render", 2, args, state, result, [&](const vector<Value> &arguments, const PdfFamilyOptions &opt) {
		auto &doc = last.Open(StringValue::Get(arguments[0]), opt.Text("password"));
		auto output = RenderPage(context, doc, IntegerValue::Get(arguments[1]), opt.Int("dpi", 150), opt.selected);
		return Value::BLOB(const_data_ptr_cast(output.data()), output.size());
	});
}

// pdf_page_count(input [, {password: ...}]): how many pages a file or a BLOB has.
static void PdfFamilyPageCount(DataChunk &args, ExpressionState &state, Vector &result) {
	LastDocument last(state.GetContext(), "pdf_page_count", args.data[0].GetType().id() == LogicalTypeId::BLOB);
	AnswerRows("pdf_page_count", 1, args, state, result,
	           [&](const vector<Value> &arguments, const PdfFamilyOptions &opt) {
		           return Value::INTEGER(last.Open(StringValue::Get(arguments[0]), opt.Text("password"))->pages());
	           });
}

static void PdfFamilyMerge(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &context = state.GetContext();
	AnswerRows("pdf_merge", 2, args, state, result, [&](const vector<Value> &arguments, const PdfFamilyOptions &opt) {
		const auto &out = StringValue::Get(arguments[1]);
		PdfCheckAccess(context, out);
		vector<string> paths;
		for (auto &path : ListValue::GetChildren(arguments[0])) {
			if (path.IsNull()) {
				throw InvalidInputException("pdf_merge: input list contains a NULL path");
			}
			paths.push_back(StringValue::Get(path));
			PdfCheckAccess(context, paths.back());
		}
		return Value(PdfMergeImpl(paths, out, opt.Text("password")));
	});
}

// The third argument is a range of pages, or the options of a call that keeps all pages.
static void PdfFamilyPages(DataChunk &args, ExpressionState &state, Vector &result) {
	PdfCheckPairArgs(state.GetContext(), args);
	const bool all_pages = args.data[2].GetType().id() == LogicalTypeId::STRUCT;
	AnswerRows("pdf_pages", all_pages ? 2 : 3, args, state, result,
	           [&](const vector<Value> &arguments, const PdfFamilyOptions &opt) {
		           auto &in = StringValue::Get(arguments[0]), &out = StringValue::Get(arguments[1]);
		           const string *ranges = all_pages ? nullptr : &StringValue::Get(arguments[2]);
		           if (opt.Has("rotate")) {
			           return Value(PdfRotateImpl(in, out, ranges, opt.Int("rotate", 0),
			                                      opt.Text("rotate_pages", "all"), opt.Text("password")));
		           }
		           if (!ranges)
			           throw InvalidInputException("pdf_pages: without a range of pages, option 'rotate' is required");
		           if (opt.Has("rotate_pages"))
			           throw InvalidInputException("pdf_pages: rotate_pages requires rotate");
		           return Value(PdfPagesImpl(in, out, *ranges, opt.Text("password")));
	           });
}

static void PdfFamilyStamp(DataChunk &args, ExpressionState &state, Vector &result) {
	PdfCheckPairArgs(state.GetContext(), args);
	AnswerRows("pdf_stamp", 2, args, state, result, [&](const vector<Value> &arguments, const PdfFamilyOptions &opt) {
		auto &in = StringValue::Get(arguments[0]), &out = StringValue::Get(arguments[1]);
		if (opt.selected == "watermark") {
			if (!opt.Has("text"))
				throw InvalidInputException("pdf_stamp: watermark requires text");
			return Value(
			    PdfWatermarkImpl(in, out, opt.Text("text"), opt.Double("opacity", 0.30), opt.Text("password")));
		}
		if (!opt.Has("prefix") || !opt.Has("start"))
			throw InvalidInputException("pdf_stamp: bates requires prefix and start");
		return Value(PdfBatesImpl(in, out, opt.Text("prefix"), opt.BigInt("start", 0), opt.Text("password")));
	});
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
	AnswerRows("pdf_rewrite", 2, args, state, result, [&](const vector<Value> &arguments, const PdfFamilyOptions &opt) {
		auto &in = StringValue::Get(arguments[0]), &out = StringValue::Get(arguments[1]);
		const auto &mode = opt.selected;
		const auto password = opt.Text("password");
		if ((mode == "encrypt" || mode == "decrypt") && !opt.Has("password"))
			throw InvalidInputException("pdf_rewrite: %s requires password", mode);
		if (mode == "compress")
			return Value(PdfCompressImpl(in, out, password));
		if (mode == "encrypt")
			return Value(PdfEncryptImpl(in, out, password, opt.Text("owner_password")));
		if (mode == "decrypt")
			return Value(PdfDecryptImpl(in, out, password));
		if (mode == "repair")
			return Value(PdfStagedOperation("pdf_rewrite", in, out,
			                                [&](const string &path) { pdf_qpdf::Repair(in, path, password); }));
		if (!opt.Has("revision"))
			throw InvalidInputException("pdf_rewrite: mode 'revision' requires revision, the revision_index of "
			                            "pdf_objects kind revisions");
		const auto revision = opt.Int("revision", 0);
		return Value(PdfStagedOperation("pdf_rewrite", in, out, [&](const string &path) {
			WriteRevision(state.GetContext(), in, path, revision);
		}));
	});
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
	AnswerRows("pdf_fill_form", 3, args, state, result,
	           [&](const vector<Value> &arguments, const PdfFamilyOptions &opt) {
		           auto &in = StringValue::Get(arguments[0]), &out = StringValue::Get(arguments[1]);
		           return Value(PdfStagedOperation("pdf_fill_form", in, out, [&](const string &path) {
			           pdf_qpdf::FillForm(in, path, PdfFormValues(arguments[2]), opt.Bool("flatten", false),
			                              opt.Text("password"));
		           }));
	           });
}

// An overload with an options STRUCT after the other arguments.
static ScalarFunction WithOptions(vector<LogicalType> arguments, const LogicalType &type, scalar_function_t function) {
	arguments.push_back(LogicalType::ANY);
	ScalarFunction with_options(std::move(arguments), type, std::move(function));
	with_options.SetResolveTypesCallback(PdfFamilyResolveOptions);
	return with_options;
}

static void AddWithAndWithoutOptions(ScalarFunctionSet &functions, const vector<LogicalType> &arguments,
                                     const LogicalType &type, scalar_function_t function) {
	functions.AddFunction(ScalarFunction(arguments, type, function));
	functions.AddFunction(WithOptions(arguments, type, function));
}

void RegisterScalarFamilies(PdfRegistry &registry) {
	const LogicalType varchar = LogicalType::VARCHAR, blob = LogicalType::BLOB, any = LogicalType::ANY;
	auto register_picture_reader = [&](const char *name, const LogicalType &type, scalar_function_t function) {
		ScalarFunctionSet functions(name);
		AddWithAndWithoutOptions(functions, {blob}, type, function);
		registry.RegisterFunction(std::move(functions));
	};
	register_picture_reader("ocr_image", varchar, PdfFamilyOcrImage);
	register_picture_reader("image_barcodes", LogicalType::LIST(ImageBarcodeType()), PdfFamilyImageBarcodes);
	register_picture_reader("image_objects", LogicalType::LIST(ImageObjectType()), PdfFamilyImageObjects);
	register_picture_reader("image_document", ImageDocumentType(), PdfFamilyImageDocument);
	registry.RegisterFunction(ScalarFunction("image_quality", {blob}, ImageQualityType(), PdfFamilyImageQuality));
	registry.RegisterFunction(
	    ScalarFunction("image_embedding", {blob}, LogicalType::LIST(LogicalType::FLOAT), PdfFamilyImageEmbedding));
	registry.RegisterFunction(ScalarFunction("image_straighten", {blob}, blob, PdfFamilyImageStraighten));

	ScalarFunctionSet text("pdf_text"), render("pdf_render"), count("pdf_page_count"), legacy_text("pdf_to_text");
	for (auto &input : {varchar, blob}) {
		AddWithAndWithoutOptions(count, {input}, LogicalType::INTEGER, PdfFamilyPageCount);
		AddWithAndWithoutOptions(text, {input}, varchar, PdfFamilyText);
		AddWithAndWithoutOptions(render, {input, LogicalType::INTEGER}, blob, PdfFamilyRender);
		legacy_text.AddFunction(ScalarFunction({input}, varchar, PdfLegacyText));
		legacy_text.AddFunction(ScalarFunction({input, varchar}, varchar, PdfLegacyText));
	}
	for (auto *reader : {&count, &text, &legacy_text, &render}) {
		reader->ApplyToFunctions([](ScalarFunction &f) { f.SetStability(FunctionStability::CONSISTENT_WITHIN_QUERY); });
		registry.RegisterFunction(std::move(*reader));
	}

	ScalarFunctionSet merge("pdf_merge"), pages("pdf_pages"), stamp("pdf_stamp"), fill_form("pdf_fill_form"),
	    rewrite("pdf_rewrite");
	AddWithAndWithoutOptions(merge, {LogicalType::LIST(varchar), varchar}, varchar, PdfFamilyMerge);
	pages.AddFunction(ScalarFunction({varchar, varchar, varchar}, varchar, PdfFamilyPages));
	pages.AddFunction(WithOptions({varchar, varchar}, varchar, PdfFamilyPages));
	pages.AddFunction(WithOptions({varchar, varchar, varchar}, varchar, PdfFamilyPages));
	stamp.AddFunction(WithOptions({varchar, varchar}, varchar, PdfFamilyStamp));
	ScalarFunction fill({varchar, varchar, any}, varchar, PdfFamilyFillForm);
	fill.SetResolveTypesCallback(PdfFillFormResolveFields);
	fill_form.AddFunction(std::move(fill));
	ScalarFunction fill_options({varchar, varchar, any, any}, varchar, PdfFamilyFillForm);
	fill_options.SetResolveTypesCallback([](ResolveScalarFunctionTypesInput &input) {
		PdfFillFormResolveFields(input);
		PdfFamilyResolveOptions(input);
	});
	fill_form.AddFunction(std::move(fill_options));
	rewrite.AddFunction(WithOptions({varchar, varchar}, varchar, PdfFamilyRewrite));
	for (auto *writer : {&merge, &pages, &stamp, &fill_form, &rewrite}) {
		registry.RegisterVolatile(std::move(*writer));
	}
}

} // namespace pdf
} // namespace duckdb
