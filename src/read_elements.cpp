// read_pdf(grain := 'element')
#include "page_scan.hpp"
#include "pdf_elements.hpp"
#include "registry.hpp"

namespace duckdb {
namespace pdf {

using ReadPdfElementsLane = PdfWholeFileLane<PdfElementRow>;

static unique_ptr<FunctionData> ReadPdfElementsBind(ClientContext &context, TableFunctionBindInput &input,
                                                    vector<LogicalType> &return_types, vector<Identifier> &names) {
	auto result = make_uniq<PdfReadBindData>();
	result->Parse(context, input);
	return_types = {LogicalType::VARCHAR, LogicalType::INTEGER, LogicalType::INTEGER, LogicalType::VARCHAR,
	                LogicalType::VARCHAR, LogicalType::DOUBLE,  LogicalType::DOUBLE,  LogicalType::DOUBLE,
	                LogicalType::DOUBLE,  LogicalType::DOUBLE,  LogicalType::VARCHAR};
	names = {"file",    "page_number", "element_idx", "element_type", "text",     "font_size",
	         "bbox_x0", "bbox_y0",     "bbox_x1",     "bbox_y1",      "font_name"};
	return std::move(result);
}

static void ReadPdfElementsScan(ClientContext &context, TableFunctionInput &data_p, DataChunk &output) {
	auto &bind = data_p.bind_data->Cast<PdfReadBindData>();
	auto &g = data_p.global_state->Cast<PdfElementScan>();
	auto &lane = data_p.local_state->Cast<ReadPdfElementsLane>();
	if (!lane.started) {
		lane.started = true;
		ReadElementPages(context, g, bind.opt);
		if (lane.lane == 0) {
			lane.rows = ClassifyElements(g.WaitForPages());
		}
	}
	lane.Emit(output, [&](const PdfElementRow &row, idx_t i) {
		OutString(output.data[0], i, g.Path());
		OutInt32(output.data[1], i, row.page_number);
		OutInt32(output.data[2], i, row.element_idx);
		OutString(output.data[3], i, row.element_type);
		OutString(output.data[4], i, row.text);
		row.has_font ? OutDouble(output.data[5], i, row.font_size) : OutDoubleNull(output.data[5], i);
		OutDouble(output.data[6], i, row.x0);
		OutDouble(output.data[7], i, row.y0);
		OutDouble(output.data[8], i, row.x1);
		OutDouble(output.data[9], i, row.y1);
		row.has_font_name ? OutString(output.data[10], i, row.font_name) : OutStringNull(output.data[10], i);
	});
}

void RegisterReadElements(PdfRegistry &registry) {
	// read_pdf(grain := 'element') uses the same OCR/native word source and options as
	// read_pdf_words; layout-specific knobs are intentionally not advertised.
	TableFunction read_pdf_elements("read_pdf_elements", {LogicalType::VARCHAR}, ReadPdfElementsScan,
	                                ReadPdfElementsBind, OpenPdfScan<PdfElementScan>);
	AddOcrNamedParams(read_pdf_elements);
	AddNamedParameter(read_pdf_elements, "ignore_errors", LogicalType::BOOLEAN);
	registry.readers.AddReader("element", NativePdfReader<PdfReadBindData, ReadPdfElementsLane>(read_pdf_elements));
	// Deprecated spelling retained for downstream readers during migration.
	// Both registrations use the same native binder, scan and scheduling callbacks.
	registry.RegisterReader(NativePdfReader<PdfReadBindData, ReadPdfElementsLane>(read_pdf_elements));
}

} // namespace pdf
} // namespace duckdb
