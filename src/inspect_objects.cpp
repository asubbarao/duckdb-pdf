// The pdf_objects kinds qpdf answers: form fields, annotations, images; and pdf_info(detail := 'qpdf').
#include "inspect_objects.hpp"
#include "native_reader.hpp"
#include "pdf_input.hpp"
#include "pdf_options.hpp"
#include "qpdf_images.hpp"
#include "registry.hpp"

namespace duckdb {
namespace pdf {

//===--------------------------------------------------------------------===//
// qpdf suite: pdf_objects(kind := 'form_fields') / pdf_objects(kind := 'annotations') (table functions)
//
// The files resolve through the same ResolveFiles that read_pdf uses. Rows are made on the first scan call, so
// EXPLAIN reads nothing.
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
	string password;
};

static unique_ptr<PdfQpdfRowsBindData> BindFilesAndPassword(ClientContext &context, TableFunctionBindInput &input) {
	auto result = make_uniq<PdfQpdfRowsBindData>();
	result->files = ResolveFiles(context, input);
	for (auto &kv : input.named_parameters) {
		if (StringUtil::Lower(kv.first.GetIdentifierName()) == "password") {
			result->password = StringValue::Get(kv.second);
		}
	}
	return result;
}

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
	auto result = BindFilesAndPassword(context, input);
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

static void PdfFormFieldsExecute(ClientContext &context, const string &path, const string &password,
                                 std::vector<std::vector<Value>> &rows) {
	string storage;
	const auto &bytes = ReadPdfInput(context, "pdf_objects", path, storage);
	std::vector<pdf_qpdf::FormField> fields;
	try {
		fields = pdf_qpdf::ReadFormFields(bytes, password);
	} catch (const std::exception &e) {
		ThrowPdfError("pdf_objects", path, e);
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
			PdfFormFieldsExecute(context, path, bind.password, st.rows);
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
	auto result = BindFilesAndPassword(context, input);
	return_types = {LogicalType::VARCHAR, LogicalType::INTEGER, LogicalType::VARCHAR,
	                LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::DOUBLE,
	                LogicalType::DOUBLE,  LogicalType::DOUBLE,  LogicalType::DOUBLE};
	names = {"file", "page", "subtype", "contents", "uri", "rect_x0", "rect_y0", "rect_x1", "rect_y1"};
	return std::move(result);
}

static void PdfAnnotationsExecute(ClientContext &context, const string &path, const string &password,
                                  std::vector<std::vector<Value>> &rows) {
	string storage;
	const auto &bytes = ReadPdfInput(context, "pdf_objects", path, storage);
	std::vector<pdf_qpdf::Annotation> annotations;
	try {
		annotations = pdf_qpdf::ReadAnnotations(bytes, password);
	} catch (const std::exception &e) {
		ThrowPdfError("pdf_objects", path, e);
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
			PdfAnnotationsExecute(context, path, bind.password, st.rows);
		}
		st.executed = true;
	}
	PdfQpdfRowsEmit(st, output);
}

//===--------------------------------------------------------------------===//
// pdf_objects(kind := 'images') -> one row per embedded raster image XObject per page.
//
// qpdf_images.cpp walks the pages and decodes; this file makes rows of its images.
//===--------------------------------------------------------------------===//

static unique_ptr<FunctionData> PdfImagesBind(ClientContext &context, TableFunctionBindInput &input,
                                              vector<LogicalType> &return_types, vector<Identifier> &names) {
	auto result = BindFilesAndPassword(context, input);
	// `file` is included for glob parity with the other qpdf-backed table funcs.
	return_types = {LogicalType::VARCHAR, LogicalType::INTEGER, LogicalType::INTEGER, LogicalType::VARCHAR,
	                LogicalType::INTEGER, LogicalType::INTEGER, LogicalType::INTEGER, LogicalType::VARCHAR,
	                LogicalType::VARCHAR, LogicalType::BLOB};
	names = {"file",       "page",   "image_index", "name", "width", "height", "bits_per_component",
	         "colorspace", "format", "data"};
	return std::move(result);
}

struct PdfImagesState : public GlobalTableFunctionState {
	vector<column_t> column_ids;
	idx_t file_idx = 0;
	string storage;
	unique_ptr<pdf_qpdf::ImageReader> reader; // of the file at file_idx
	idx_t MaxThreads() const override {
		return 1;
	}
};

static unique_ptr<GlobalTableFunctionState> PdfImagesInit(ClientContext &, TableFunctionInitInput &input) {
	auto state = make_uniq<PdfImagesState>();
	state->column_ids = input.column_ids;
	return std::move(state);
}

// The next image of all files; false after the last one. st.file_idx is the file it is in.
static bool NextImage(ClientContext &context, const PdfQpdfRowsBindData &bind, PdfImagesState &st, bool want_data,
                      pdf_qpdf::EmbeddedImage &image) {
	for (; st.file_idx < bind.files.size(); st.file_idx++, st.reader.reset()) {
		const auto &path = bind.files[st.file_idx];
		if (!st.reader) {
			const auto &bytes = ReadPdfInput(context, "pdf_objects", path, st.storage);
			try {
				st.reader = make_uniq<pdf_qpdf::ImageReader>(bytes, bind.password);
			} catch (const std::exception &e) {
				ThrowPdfError("pdf_objects", path, e);
			}
		}
		try {
			if (st.reader->Next(image, want_data)) {
				return true;
			}
		} catch (const std::exception &e) {
			ThrowPdfError("pdf_objects", path, e);
		}
	}
	return false;
}

static void PdfImagesScan(ClientContext &context, TableFunctionInput &data_p, DataChunk &output) {
	auto &bind = data_p.bind_data->Cast<PdfQpdfRowsBindData>();
	auto &st = data_p.global_state->Cast<PdfImagesState>();
	const bool want_data = std::find(st.column_ids.begin(), st.column_ids.end(), 9) != st.column_ids.end();
	// Images can be large, so a chunk ends early once it holds a few megabytes of them.
	const idx_t max_bytes = 4 * 1024 * 1024;
	idx_t bytes = 0;
	idx_t count = 0;
	pdf_qpdf::EmbeddedImage image;
	while (count < STANDARD_VECTOR_SIZE && bytes < max_bytes && NextImage(context, bind, st, want_data, image)) {
		for (idx_t col = 0; col < st.column_ids.size(); col++) {
			auto &out = output.data[col];
			switch (st.column_ids[col]) {
			case 0:
				OutString(out, count, bind.files[st.file_idx]);
				break;
			case 1:
				OutInt32(out, count, image.page);
				break;
			case 2:
				OutInt32(out, count, image.image_index);
				break;
			case 3:
				OutString(out, count, image.name);
				break;
			case 4:
				OutInt32(out, count, image.width);
				break;
			case 5:
				OutInt32(out, count, image.height);
				break;
			case 6:
				OutInt32(out, count, image.bits_per_component);
				break;
			case 7:
				OutStringOrNull(out, count, image.colorspace);
				break;
			case 8:
				OutString(out, count, image.format);
				break;
			case 9:
				OutBlob(out, count, image.data);
				break;
			}
		}
		bytes += image.data.size();
		count++;
	}
	output.SetChildCardinality(count);
}

//---- pdf_info(detail := 'qpdf') --------------------------------------------------------
struct PdfQpdfInfoState : public GlobalTableFunctionState {
	idx_t idx = 0;
	idx_t MaxThreads() const override {
		return 1;
	}
};

static unique_ptr<FunctionData> PdfQpdfInfoBind(ClientContext &context, TableFunctionBindInput &input,
                                                vector<LogicalType> &return_types, vector<Identifier> &names) {
	auto result = BindFilesAndPassword(context, input);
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
	auto &bind = data_p.bind_data->Cast<PdfQpdfRowsBindData>();
	auto &st = data_p.global_state->Cast<PdfQpdfInfoState>();
	idx_t count = 0;
	while (count < STANDARD_VECTOR_SIZE && st.idx < bind.files.size()) {
		auto &path = bind.files[st.idx];
		string storage;
		const auto &bytes = ReadPdfInput(context, "pdf_info", path, storage);
		pdf_qpdf::DocumentStats s;
		try {
			s = pdf_qpdf::InspectDocument(bytes, bind.password);
		} catch (const std::exception &e) {
			ThrowPdfError("pdf_info", path, e);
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
	AddNamedParameter(pdf_form_fields, "password", LogicalType::VARCHAR);
	registry.objects.AddReader("form_fields", NativePdfReader<PdfQpdfRowsBindData>(pdf_form_fields));

	TableFunction pdf_annotations("pdf_annotations", {LogicalType::VARCHAR}, PdfAnnotationsScan, PdfAnnotationsBind,
	                              PdfQpdfRowsInit);
	AddNamedParameter(pdf_annotations, "password", LogicalType::VARCHAR);
	registry.objects.AddReader("annotations", NativePdfReader<PdfQpdfRowsBindData>(pdf_annotations));

	// pdf_objects(kind := 'images'): extract embedded raster image XObjects (stored JPEG/bitmap).
	TableFunction pdf_images("pdf_images", {LogicalType::VARCHAR}, PdfImagesScan, PdfImagesBind, PdfImagesInit);
	pdf_images.projection_pushdown = true;
	AddNamedParameter(pdf_images, "password", LogicalType::VARCHAR);
	registry.objects.AddReader("images", NativePdfReader<PdfQpdfRowsBindData>(pdf_images));

	TableFunction pdf_qpdf_info("pdf_qpdf_info", {LogicalType::VARCHAR}, PdfQpdfInfoScan, PdfQpdfInfoBind,
	                            PdfQpdfInfoInit);
	AddNamedParameter(pdf_qpdf_info, "password", LogicalType::VARCHAR);
	registry.census.AddReader("qpdf", NativePdfReader<PdfQpdfRowsBindData>(pdf_qpdf_info));
}

} // namespace pdf
} // namespace duckdb
