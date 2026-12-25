// The pdf_objects kinds qpdf answers: form fields, annotations, images; and pdf_info(detail := 'qpdf').
#include "inspect_objects.hpp"
#include "inspect_document.hpp"
#include "registry.hpp"

namespace duckdb {
namespace pdf {

// Strip the leading '/' from a PDF name ('/Link' -> 'Link'); empty stays empty.
static string PdfNameToText(const string &name) {
	if (!name.empty() && name[0] == '/') {
		return name.substr(1);
	}
	return name;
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
	return_types = {LogicalType::VARCHAR, LogicalType::INTEGER, LogicalType::VARCHAR,
	                LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::BOOLEAN};
	names = {"file", "page", "field_name", "field_type", "value", "is_required"};
	return PdfInspectBindCommon(context, input);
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

static void WriteFormField(DataChunk &output, idx_t i, const string &path, const pdf_qpdf::FormField &row) {
	// A field with no widget annotation on any page keeps page NULL.
	Value page_val = row.has_page ? Value::INTEGER(row.page) : Value(LogicalType::INTEGER);
	Value value_val = row.has_value ? Value(row.value) : Value(LogicalType::VARCHAR);
	output.SetValue(0, i, Value(path));
	output.SetValue(1, i, page_val);
	output.SetValue(2, i, Value(row.name));
	output.SetValue(3, i, Value(PdfFormFieldTypeText(row.type)));
	output.SetValue(4, i, value_val);
	output.SetValue(5, i, Value::BOOLEAN(row.is_required));
}

// pdf_objects(kind := 'annotations') -> one row per page annotation. uri is populated for
// Link annotations with an /A /URI action; contents is NULL when absent. This
// one function covers both "extract comments/highlights" and "extract
// hyperlinks" (WHERE subtype = 'Link').
static unique_ptr<FunctionData> PdfAnnotationsBind(ClientContext &context, TableFunctionBindInput &input,
                                                   vector<LogicalType> &return_types, vector<Identifier> &names) {
	return_types = {LogicalType::VARCHAR, LogicalType::INTEGER, LogicalType::VARCHAR,
	                LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::DOUBLE,
	                LogicalType::DOUBLE,  LogicalType::DOUBLE,  LogicalType::DOUBLE};
	names = {"file", "page", "subtype", "contents", "uri", "rect_x0", "rect_y0", "rect_x1", "rect_y1"};
	return PdfInspectBindCommon(context, input);
}

static void WriteAnnotation(DataChunk &output, idx_t i, const string &path, const pdf_qpdf::Annotation &row) {
	Value contents_val = row.has_contents ? Value(row.contents) : Value(LogicalType::VARCHAR);
	Value uri_val = row.has_uri ? Value(row.uri) : Value(LogicalType::VARCHAR);
	output.SetValue(0, i, Value(path));
	output.SetValue(1, i, Value::INTEGER(row.page));
	output.SetValue(2, i, Value(PdfNameToText(row.subtype)));
	output.SetValue(3, i, contents_val);
	output.SetValue(4, i, uri_val);
	output.SetValue(5, i, Value::DOUBLE(row.rect_x0));
	output.SetValue(6, i, Value::DOUBLE(row.rect_y0));
	output.SetValue(7, i, Value::DOUBLE(row.rect_x1));
	output.SetValue(8, i, Value::DOUBLE(row.rect_y1));
}

// pdf_objects(kind := 'images') -> one row per embedded raster image XObject per page.
static unique_ptr<FunctionData> PdfImagesBind(ClientContext &context, TableFunctionBindInput &input,
                                              vector<LogicalType> &return_types, vector<Identifier> &names) {
	return_types = {LogicalType::VARCHAR, LogicalType::INTEGER, LogicalType::INTEGER, LogicalType::VARCHAR,
	                LogicalType::INTEGER, LogicalType::INTEGER, LogicalType::INTEGER, LogicalType::VARCHAR,
	                LogicalType::VARCHAR, LogicalType::BLOB};
	names = {"file",       "page",   "image_index", "name", "width", "height", "bits_per_component",
	         "colorspace", "format", "data"};
	return PdfInspectBindCommon(context, input);
}

static void WriteImage(DataChunk &output, idx_t i, const string &path, const pdf_qpdf::EmbeddedImage &row) {
	Value colorspace = row.colorspace.empty() ? Value(LogicalType::VARCHAR) : Value(row.colorspace);
	Value data = Value::BLOB(const_data_ptr_cast(row.data.data()), row.data.size());
	output.SetValue(0, i, Value(path));
	output.SetValue(1, i, Value::INTEGER(row.page));
	output.SetValue(2, i, Value::INTEGER(row.image_index));
	output.SetValue(3, i, Value(row.name));
	output.SetValue(4, i, Value::INTEGER(row.width));
	output.SetValue(5, i, Value::INTEGER(row.height));
	output.SetValue(6, i, Value::INTEGER(row.bits_per_component));
	output.SetValue(7, i, colorspace);
	output.SetValue(8, i, Value(row.format));
	output.SetValue(9, i, data);
}

//---- pdf_info(detail := 'qpdf') --------------------------------------------------------
static unique_ptr<FunctionData> PdfQpdfInfoBind(ClientContext &context, TableFunctionBindInput &input,
                                                vector<LogicalType> &return_types, vector<Identifier> &names) {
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
	return PdfInspectBindCommon(context, input);
}

static std::vector<pdf_qpdf::DocumentStats> ReadStats(const std::string &bytes, const std::string &password) {
	return {pdf_qpdf::InspectDocument(bytes, password)};
}

static void WriteStats(DataChunk &output, idx_t i, const string &path, const pdf_qpdf::DocumentStats &row) {
	OutString(output.data[0], i, path);
	OutBool(output.data[1], i, row.is_linearized);
	OutBool(output.data[2], i, row.linearized_ok);
	OutInt32(output.data[3], i, row.page_count);
	OutInt64(output.data[4], i, row.object_count);
	OutInt64(output.data[5], i, row.xref_total);
	OutInt64(output.data[6], i, row.xref_free);
	OutInt64(output.data[7], i, row.xref_uncompressed);
	OutInt64(output.data[8], i, row.xref_compressed);
	OutBool(output.data[9], i, row.is_encrypted);
	OutInt32(output.data[10], i, row.enc_R);
	OutInt32(output.data[11], i, row.enc_P);
	OutInt32(output.data[12], i, row.enc_V);
	OutString(output.data[13], i, row.stream_method);
	OutString(output.data[14], i, row.string_method);
	OutString(output.data[15], i, row.file_method);
	OutBool(output.data[16], i, row.owner_password_matched);
	OutBool(output.data[17], i, row.user_password_matched);
	OutBool(output.data[18], i, row.allow_accessibility);
	OutBool(output.data[19], i, row.allow_extract);
	OutBool(output.data[20], i, row.allow_print_low);
	OutBool(output.data[21], i, row.allow_print_high);
	OutBool(output.data[22], i, row.allow_modify_assembly);
	OutBool(output.data[23], i, row.allow_modify_form);
	OutBool(output.data[24], i, row.allow_modify_annotation);
	OutBool(output.data[25], i, row.allow_modify_other);
	OutBool(output.data[26], i, row.allow_modify_all);
	OutInt64(output.data[27], i, row.warning_count);
}

void RegisterInspectObjects(PdfRegistry &registry) {
	registry.objects.AddReader(
	    "form_fields",
	    PdfRowsReader<pdf_qpdf::FormField, ReadQpdfRows<pdf_qpdf::FormField, pdf_qpdf::ReadFormFields>, WriteFormField>(
	        "pdf_form_fields", PdfFormFieldsBind));
	registry.objects.AddReader(
	    "annotations",
	    PdfRowsReader<pdf_qpdf::Annotation, ReadQpdfRows<pdf_qpdf::Annotation, pdf_qpdf::ReadAnnotations>,
	                  WriteAnnotation>("pdf_annotations", PdfAnnotationsBind));
	registry.objects.AddReader(
	    "images",
	    PdfRowsReader<pdf_qpdf::EmbeddedImage, ReadQpdfRows<pdf_qpdf::EmbeddedImage, pdf_qpdf::ReadImages>, WriteImage>(
	        "pdf_images", PdfImagesBind));
	registry.census.AddReader(
	    "qpdf", PdfRowsReader<pdf_qpdf::DocumentStats, ReadQpdfRows<pdf_qpdf::DocumentStats, ReadStats>, WriteStats>(
	                "pdf_qpdf_info", PdfQpdfInfoBind));
}

} // namespace pdf
} // namespace duckdb
