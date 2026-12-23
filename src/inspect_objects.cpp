// The pdf_objects kinds qpdf answers: form fields, annotations, images; and pdf_info(detail := 'qpdf').
#include "inspect_objects.hpp"
#include "native_reader.hpp"
#include "pdf_input.hpp"
#include "pdf_options.hpp"
#include "registry.hpp"

namespace duckdb {
namespace pdf {

//===--------------------------------------------------------------------===//
// qpdf suite: pdf_objects(kind := 'form_fields') / pdf_objects(kind := 'annotations') (table functions)
//
// One VARCHAR path/glob argument resolved through the same ResolveFiles used
// by read_pdf. Rows are materialized on the first scan call (side effects and
// file reads at scan time, not bind — EXPLAIN touches nothing), serially,
// under QpdfMutex (in qpdf_ops.cpp).
//===--------------------------------------------------------------------===//

// Strip the leading '/' from a PDF name ('/Link' -> 'Link'); empty stays empty.
static string PdfNameToText(const string &name) {
	if (!name.empty() && name[0] == '/') {
		return name.substr(1);
	}
	return name;
}

struct PdfQpdfRowsBindData : public TableFunctionData {
	vector<string> files;
};

unique_ptr<GlobalTableFunctionState> PdfQpdfRowsInit(ClientContext &, TableFunctionInitInput &) {
	return make_uniq<PdfQpdfRowsState>();
}

void PdfQpdfRowsEmit(PdfQpdfRowsState &st, DataChunk &output) {
	idx_t count = 0;
	while (count < STANDARD_VECTOR_SIZE && st.emit_idx < st.rows.size()) {
		auto &row = st.rows[st.emit_idx];
		for (idx_t col = 0; col < row.size(); col++) {
			output.SetValue(col, count, row[col]);
		}
		st.emit_idx++;
		count++;
	}
	output.SetChildCardinality(count);
}

// pdf_objects(kind := 'form_fields') -> one row per AcroForm field. page is NULL when the
// field has no widget annotation on any page; value is NULL when /V is unset.
static unique_ptr<FunctionData> PdfFormFieldsBind(ClientContext &context, TableFunctionBindInput &input,
                                                  vector<LogicalType> &return_types, vector<Identifier> &names) {
	auto result = make_uniq<PdfQpdfRowsBindData>();
	result->files = ResolveFiles(context, StringValue::Get(input.inputs[0]));
	return_types = {LogicalType::VARCHAR, LogicalType::INTEGER, LogicalType::VARCHAR,
	                LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::BOOLEAN};
	names = {"file", "page", "field_name", "field_type", "value", "is_required"};
	return std::move(result);
}

static string PdfFormFieldTypeText(const string &raw_type) {
	if (raw_type == "/Tx") {
		return "text";
	}
	if (raw_type == "/Btn") {
		return "button";
	}
	if (raw_type == "/Ch") {
		return "choice";
	}
	if (raw_type == "/Sig") {
		return "signature";
	}
	return raw_type; // unknown: pass qpdf's raw name through untouched
}

static void PdfFormFieldsExecute(ClientContext &context, const string &path, std::vector<std::vector<Value>> &rows) {
	string bytes;
	ReadPdfInput(context, "pdf_objects", path, bytes);
	std::vector<pdf_qpdf::FormField> fields;
	try {
		fields = pdf_qpdf::ReadFormFields(bytes);
	} catch (const std::exception &e) {
		throw InvalidInputException("pdf_objects: %s", string(e.what()));
	}
	for (auto &field : fields) {
		// A field with no widget annotation on any page keeps page NULL.
		Value page_val = field.has_page ? Value::INTEGER(field.page) : Value(LogicalType::INTEGER);
		Value value_val = field.has_value ? Value(field.value) : Value(LogicalType::VARCHAR);
		rows.push_back({Value(path), page_val, Value(field.name), Value(PdfFormFieldTypeText(field.type)), value_val,
		                Value::BOOLEAN(field.is_required)});
	}
}

static void PdfFormFieldsScan(ClientContext &context, TableFunctionInput &data_p, DataChunk &output) {
	auto &bind = data_p.bind_data->Cast<PdfQpdfRowsBindData>();
	auto &st = data_p.global_state->Cast<PdfQpdfRowsState>();
	if (!st.executed) {
		for (auto &path : bind.files) {
			PdfFormFieldsExecute(context, path, st.rows);
		}
		st.executed = true;
	}
	PdfQpdfRowsEmit(st, output);
}

// pdf_objects(kind := 'annotations') -> one row per page annotation. uri is populated for
// Link annotations with an /A /URI action; contents is NULL when absent. This
// one function covers both "extract comments/highlights" and "extract
// hyperlinks" (WHERE subtype = 'Link').
static unique_ptr<FunctionData> PdfAnnotationsBind(ClientContext &context, TableFunctionBindInput &input,
                                                   vector<LogicalType> &return_types, vector<Identifier> &names) {
	auto result = make_uniq<PdfQpdfRowsBindData>();
	result->files = ResolveFiles(context, StringValue::Get(input.inputs[0]));
	return_types = {LogicalType::VARCHAR, LogicalType::INTEGER, LogicalType::VARCHAR,
	                LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::DOUBLE,
	                LogicalType::DOUBLE,  LogicalType::DOUBLE,  LogicalType::DOUBLE};
	names = {"file", "page", "subtype", "contents", "uri", "rect_x0", "rect_y0", "rect_x1", "rect_y1"};
	return std::move(result);
}

static void PdfAnnotationsExecute(ClientContext &context, const string &path, std::vector<std::vector<Value>> &rows) {
	string bytes;
	ReadPdfInput(context, "pdf_objects", path, bytes);
	std::vector<pdf_qpdf::Annotation> annotations;
	try {
		annotations = pdf_qpdf::ReadAnnotations(bytes);
	} catch (const std::exception &e) {
		throw InvalidInputException("pdf_objects: %s", string(e.what()));
	}
	for (auto &annot : annotations) {
		Value contents_val = annot.has_contents ? Value(annot.contents) : Value(LogicalType::VARCHAR);
		Value uri_val = annot.has_uri ? Value(annot.uri) : Value(LogicalType::VARCHAR);
		rows.push_back({Value(path), Value::INTEGER(annot.page), Value(PdfNameToText(annot.subtype)), contents_val,
		                uri_val, Value::DOUBLE(annot.rect_x0), Value::DOUBLE(annot.rect_y0),
		                Value::DOUBLE(annot.rect_x1), Value::DOUBLE(annot.rect_y1)});
	}
}

static void PdfAnnotationsScan(ClientContext &context, TableFunctionInput &data_p, DataChunk &output) {
	auto &bind = data_p.bind_data->Cast<PdfQpdfRowsBindData>();
	auto &st = data_p.global_state->Cast<PdfQpdfRowsState>();
	if (!st.executed) {
		for (auto &path : bind.files) {
			PdfAnnotationsExecute(context, path, st.rows);
		}
		st.executed = true;
	}
	PdfQpdfRowsEmit(st, output);
}

//===--------------------------------------------------------------------===//
// pdf_objects(kind := 'images') -> one row per embedded raster image XObject per page.
//
// The page walk, filter-chain inspection, encoded-bytes passthrough, and PNG
// re-wrapping all live in qpdf_ops.cpp (the C++17 qpdf TU). This file resolves
// the file glob, parses the `password` named param, and shapes the plain
// EmbeddedImage structs into rows (emitting `data` as a BLOB).
//===--------------------------------------------------------------------===//

struct PdfImagesBindData : public TableFunctionData {
	vector<string> files;
	string password;
};

static unique_ptr<FunctionData> PdfImagesBind(ClientContext &context, TableFunctionBindInput &input,
                                              vector<LogicalType> &return_types, vector<Identifier> &names) {
	auto result = make_uniq<PdfImagesBindData>();
	result->files = ResolveFiles(context, StringValue::Get(input.inputs[0]));
	for (auto &kv : input.named_parameters) {
		auto key = StringUtil::Lower(kv.first.GetIdentifierName());
		if (key == "password") {
			result->password = StringValue::Get(kv.second);
		}
	}
	// `file` is included for glob parity with the other qpdf-backed table funcs.
	return_types = {LogicalType::VARCHAR, LogicalType::INTEGER, LogicalType::INTEGER, LogicalType::VARCHAR,
	                LogicalType::INTEGER, LogicalType::INTEGER, LogicalType::INTEGER, LogicalType::VARCHAR,
	                LogicalType::VARCHAR, LogicalType::BLOB};
	names = {"file",       "page",   "image_index", "name", "width", "height", "bits_per_component",
	         "colorspace", "format", "data"};
	return std::move(result);
}

static void PdfImagesExecute(ClientContext &context, const string &path, const string &password,
                             std::vector<std::vector<Value>> &rows) {
	string bytes;
	ReadPdfInput(context, "pdf_objects", path, bytes);
	std::vector<pdf_qpdf::EmbeddedImage> imgs;
	try {
		imgs = pdf_qpdf::ReadImages(bytes, password);
	} catch (const std::exception &e) {
		throw InvalidInputException("pdf_objects: %s", string(e.what()));
	}
	for (auto &img : imgs) {
		Value colorspace = img.colorspace.empty() ? Value(LogicalType::VARCHAR) : Value(img.colorspace);
		Value data = Value::BLOB(const_data_ptr_cast(img.data.data()), img.data.size());
		rows.push_back({Value(path), Value::INTEGER(img.page), Value::INTEGER(img.image_index), Value(img.name),
		                Value::INTEGER(img.width), Value::INTEGER(img.height), Value::INTEGER(img.bits_per_component),
		                colorspace, Value(img.format), data});
	}
}

static void PdfImagesScan(ClientContext &context, TableFunctionInput &data_p, DataChunk &output) {
	auto &bind = data_p.bind_data->Cast<PdfImagesBindData>();
	auto &st = data_p.global_state->Cast<PdfQpdfRowsState>();
	if (!st.executed) {
		for (auto &path : bind.files) {
			PdfImagesExecute(context, path, bind.password, st.rows);
		}
		st.executed = true;
	}
	PdfQpdfRowsEmit(st, output);
}

//---- pdf_info(detail := 'qpdf') --------------------------------------------------------
struct PdfQpdfInfoBindData : public TableFunctionData {
	vector<string> files;
	string password;
};

struct PdfQpdfInfoState : public GlobalTableFunctionState {
	idx_t idx = 0;
	idx_t MaxThreads() const override {
		return 1;
	}
};

static unique_ptr<FunctionData> PdfQpdfInfoBind(ClientContext &context, TableFunctionBindInput &input,
                                                vector<LogicalType> &return_types, vector<Identifier> &names) {
	auto result = make_uniq<PdfQpdfInfoBindData>();
	result->files = ResolveFiles(context, StringValue::Get(input.inputs[0]));
	for (auto &kv : input.named_parameters) {
		if (StringUtil::Lower(kv.first.GetIdentifierName()) == "password") {
			result->password = StringValue::Get(kv.second);
		}
	}
	return_types = {LogicalType::VARCHAR, LogicalType::BOOLEAN, LogicalType::BOOLEAN, LogicalType::INTEGER,
	                LogicalType::BIGINT,  LogicalType::BIGINT,  LogicalType::BIGINT,  LogicalType::BIGINT,
	                LogicalType::BIGINT,  LogicalType::BOOLEAN, LogicalType::INTEGER, LogicalType::INTEGER,
	                LogicalType::INTEGER, LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR,
	                LogicalType::BOOLEAN, LogicalType::BOOLEAN, LogicalType::BOOLEAN, LogicalType::BOOLEAN,
	                LogicalType::BOOLEAN, LogicalType::BOOLEAN, LogicalType::BOOLEAN, LogicalType::BOOLEAN,
	                LogicalType::BOOLEAN, LogicalType::BOOLEAN, LogicalType::BOOLEAN, LogicalType::BIGINT};
	names = {"file",
	         "is_linearized",
	         "linearized_ok",
	         "page_count",
	         "object_count",
	         "xref_total",
	         "xref_free",
	         "xref_uncompressed",
	         "xref_compressed",
	         "is_encrypted",
	         "enc_R",
	         "enc_P",
	         "enc_V",
	         "stream_method",
	         "string_method",
	         "file_method",
	         "owner_password_matched",
	         "user_password_matched",
	         "allow_accessibility",
	         "allow_extract",
	         "allow_print_low",
	         "allow_print_high",
	         "allow_modify_assembly",
	         "allow_modify_form",
	         "allow_modify_annotation",
	         "allow_modify_other",
	         "allow_modify_all",
	         "warning_count"};
	return std::move(result);
}

static unique_ptr<GlobalTableFunctionState> PdfQpdfInfoInit(ClientContext &, TableFunctionInitInput &) {
	return make_uniq<PdfQpdfInfoState>();
}

static void PdfQpdfInfoScan(ClientContext &context, TableFunctionInput &data_p, DataChunk &output) {
	auto &bind = data_p.bind_data->Cast<PdfQpdfInfoBindData>();
	auto &st = data_p.global_state->Cast<PdfQpdfInfoState>();
	idx_t count = 0;
	while (count < STANDARD_VECTOR_SIZE && st.idx < bind.files.size()) {
		auto &path = bind.files[st.idx];
		string bytes;
		ReadPdfInput(context, "pdf_info", path, bytes);
		pdf_qpdf::DocumentStats s;
		try {
			s = pdf_qpdf::InspectDocument(bytes, bind.password);
		} catch (const std::exception &e) {
			throw IOException("pdf_info: %s", string(e.what()));
		}
		int c = 0;
		OutString(output.data[c++], count, path);
		OutBool(output.data[c++], count, s.is_linearized);
		OutBool(output.data[c++], count, s.linearized_ok);
		OutInt32(output.data[c++], count, s.page_count);
		OutInt64(output.data[c++], count, s.object_count);
		OutInt64(output.data[c++], count, s.xref_total);
		OutInt64(output.data[c++], count, s.xref_free);
		OutInt64(output.data[c++], count, s.xref_uncompressed);
		OutInt64(output.data[c++], count, s.xref_compressed);
		OutBool(output.data[c++], count, s.is_encrypted);
		OutInt32(output.data[c++], count, s.enc_R);
		OutInt32(output.data[c++], count, s.enc_P);
		OutInt32(output.data[c++], count, s.enc_V);
		OutString(output.data[c++], count, s.stream_method);
		OutString(output.data[c++], count, s.string_method);
		OutString(output.data[c++], count, s.file_method);
		OutBool(output.data[c++], count, s.owner_password_matched);
		OutBool(output.data[c++], count, s.user_password_matched);
		OutBool(output.data[c++], count, s.allow_accessibility);
		OutBool(output.data[c++], count, s.allow_extract);
		OutBool(output.data[c++], count, s.allow_print_low);
		OutBool(output.data[c++], count, s.allow_print_high);
		OutBool(output.data[c++], count, s.allow_modify_assembly);
		OutBool(output.data[c++], count, s.allow_modify_form);
		OutBool(output.data[c++], count, s.allow_modify_annotation);
		OutBool(output.data[c++], count, s.allow_modify_other);
		OutBool(output.data[c++], count, s.allow_modify_all);
		OutInt64(output.data[c++], count, s.warning_count);
		st.idx++;
		count++;
	}
	output.SetChildCardinality(count);
}

void RegisterInspectObjects(PdfRegistry &registry) {
	TableFunction pdf_form_fields("pdf_form_fields", {LogicalType::VARCHAR}, PdfFormFieldsScan, PdfFormFieldsBind,
	                              PdfQpdfRowsInit);
	registry.objects.Add("form_fields", NativePdfReader<PdfQpdfRowsBindData>(pdf_form_fields));

	TableFunction pdf_annotations("pdf_annotations", {LogicalType::VARCHAR}, PdfAnnotationsScan, PdfAnnotationsBind,
	                              PdfQpdfRowsInit);
	registry.objects.Add("annotations", NativePdfReader<PdfQpdfRowsBindData>(pdf_annotations));

	// pdf_objects(kind := 'images'): extract embedded raster image XObjects (stored JPEG/bitmap).
	TableFunction pdf_images("pdf_images", {LogicalType::VARCHAR}, PdfImagesScan, PdfImagesBind, PdfQpdfRowsInit);
	AddNamedParameter(pdf_images, "password", LogicalType::VARCHAR);
	registry.objects.Add("images", NativePdfReader<PdfImagesBindData>(pdf_images));

	TableFunction pdf_qpdf_info("pdf_qpdf_info", {LogicalType::VARCHAR}, PdfQpdfInfoScan, PdfQpdfInfoBind,
	                            PdfQpdfInfoInit);
	AddNamedParameter(pdf_qpdf_info, "password", LogicalType::VARCHAR);
	registry.census.Add("qpdf", NativePdfReader<PdfQpdfInfoBindData>(pdf_qpdf_info));
}

} // namespace pdf
} // namespace duckdb
