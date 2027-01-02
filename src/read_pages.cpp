// read_pdf(grain := 'page')
#include "page_scan.hpp"
#include "pdf_layout.hpp"
#include "pdf_page_ocr.hpp"
#include "registry.hpp"

namespace duckdb {
namespace pdf {

//===--------------------------------------------------------------------===//
// read_pdf  -> (file, page, page_count, text)
//===--------------------------------------------------------------------===//
struct ReadPdfGlobalState : public PdfPageScan {
	using PdfPageScan::PdfPageScan;

	vector<column_t> column_ids;
	bool needs_page = false;
	bool needs_native_text = false;
	bool needs_ocr = false;
	bool needs_unread = false;
	bool needs_label = false;
};

static unique_ptr<FunctionData> ReadPdfBind(ClientContext &context, TableFunctionBindInput &input,
                                            vector<LogicalType> &return_types, vector<Identifier> &names) {
	auto result = make_uniq<PdfReadBindData>();
	result->Parse(context, input);

	// has_text_layer: true when the native embedded text layer is non-blank.
	// used_ocr: true when OCR produced (or replaced) the returned text.
	// ocr_confidence: Tess MeanTextConf 0..100 when used_ocr, else NULL.
	// Together they make image-only vs embedded-text detection first-class without
	// a second pass over the file.
	return_types = {LogicalType::VARCHAR, LogicalType::INTEGER, LogicalType::INTEGER, LogicalType::VARCHAR,
	                LogicalType::DOUBLE,  LogicalType::DOUBLE,  LogicalType::BOOLEAN, LogicalType::BOOLEAN,
	                LogicalType::DOUBLE,  LogicalType::VARCHAR, LogicalType::INTEGER, LogicalType::DOUBLE,
	                LogicalType::VARCHAR, LogicalType::DOUBLE,  LogicalType::VARCHAR, LogicalType::DOUBLE};
	names = {"filename",       "page",       "page_count",           "text",      "width",        "height",
	         "has_text_layer", "used_ocr",   "ocr_confidence",       "label",     "ocr_dpi_used", "layer_agreement",
	         "ocr_engine",     "ocr_unread", "ocr_missing_language", "ocr_unsure"};
	return std::move(result);
}

static unique_ptr<GlobalTableFunctionState> ReadPdfInitGlobal(ClientContext &context, TableFunctionInitInput &input) {
	auto &bind = input.bind_data->Cast<PdfReadBindData>();
	auto g = make_uniq<ReadPdfGlobalState>(context, bind.files[0], bind.opt);
	g->column_ids = input.column_ids;
	for (auto column_id : g->column_ids) {
		g->needs_ocr =
		    g->needs_ocr || column_id == 3 || column_id == 7 || column_id == 8 || (column_id >= 10 && column_id <= 15);
		g->needs_unread = g->needs_unread || column_id == 13;
		g->needs_native_text = g->needs_native_text || column_id == 6;
		g->needs_page = g->needs_page || column_id == 4 || column_id == 5;
		g->needs_label = g->needs_label || column_id == 9;
	}
	g->needs_native_text = g->needs_native_text || g->needs_ocr;
	g->needs_page = g->needs_page || g->needs_native_text;
	return std::move(g);
}

static void ReadPdfScan(ClientContext &context, TableFunctionInput &data_p, DataChunk &output) {
	auto &bind = data_p.bind_data->Cast<PdfReadBindData>();
	auto &g = data_p.global_state->Cast<ReadPdfGlobalState>();
	auto &lane = data_p.local_state->Cast<PdfPageLane>();
	const bool auto_layout = !bind.opt.parse_tables && LayoutIsAuto(bind.opt.layout);
	auto layout = LayoutFromString(bind.opt.layout, bind.opt.parse_tables, bind.opt.function);

	idx_t count = 0;
	while (count < (g.needs_ocr ? 1 : STANDARD_VECTOR_SIZE)) {
		context.BlockingInterruptCheck();
		if (!lane.NextPage(g)) {
			break;
		}

		string text;
		double width = 0.0;
		double height = 0.0;
		string page_label;
		bool has_text_layer = false;
		bool used_ocr = false;
		double ocr_confidence = 0.0;
		int32_t ocr_dpi_used = 0;
		bool has_ocr_dpi_used = false;
		double layer_agreement = 0.0;
		bool has_layer_agreement = false;
		string ocr_engine; // that read the text
		double ocr_unread = 0.0;
		string ocr_missing_language;
		double ocr_unsure = 0.0;
		auto &page = lane.page;
		bool want_ocr = false;
		bool compare_layer = false; // check the text layer against OCR
		{
			// page_rect / text: lock-free on POSIX (private doc);
			// fully serialized on Windows via PopplerDocGuard. Keep OCR outside
			// this scope so tesseract is not held under PopplerMutex on Win —
			// RenderPageForOcr re-acquires the lock for rasterization only.
			// TessBaseAPI is reused per worker (thread_local Init in ocr_ops).
			PopplerDocGuard poppler_guard;
			if (g.needs_label) {
				page_label = PdfPageLabel(g, page);
			}
			if (page && g.needs_page) {
				auto dimensions = PageDisplayDimensions(*page);
				width = dimensions.first;
				height = dimensions.second;
				// Probe the native text layer even under force_ocr so the
				// has_text_layer flag always reflects the PDF itself, not the
				// extraction path chosen by the caller.
				if (g.needs_native_text) {
					string native = LayoutAwarePageText(page, auto_layout, layout, width, height);
					has_text_layer = pdf_ocr::HasGlyphs(native);
					text = native;
					compare_layer = g.needs_ocr && bind.opt.ocr_verify_layer && AlphanumericTokens(native).size() >= 10;
					want_ocr = g.needs_ocr && (bind.opt.force_ocr || bind.opt.auto_ocr || compare_layer);
				}
			}
		}
		// Outside the document guard: the stamp probe renders the page.
		if (page && want_ocr && !bind.opt.force_ocr && !compare_layer) {
			want_ocr = AutoOcrWantsPageText(page, text);
		}
		if (page && want_ocr) {
			// best_effort under force_ocr too when the page has a native layer:
			// a blank raster (missing display fonts on a text PDF) must not
			// discard readable embedded text. Image-only pages still get the
			// loud missing-model error under force_ocr.
			const bool best_effort = !bind.opt.force_ocr || has_text_layer;
			auto ocr = OcrPageResult(page, bind.opt, best_effort, &ocr_dpi_used);
			has_ocr_dpi_used = true;
			ocr_unread = ocr.unread;
			ocr_missing_language = ocr.missing_language;
			ocr_unsure = ocr.unsure;
			if (compare_layer) {
				layer_agreement = LayerAgreement(text, ocr.text);
				has_layer_agreement = true;
			}
			// Over a stamp, OCR wins only when it read more than the stamp itself.
			const bool ocr_adds = bind.opt.force_ocr || (compare_layer ? layer_agreement < bind.opt.ocr_layer_agreement
			                                                           : OcrReadMore(ocr.text, text));
			if (ocr_adds && pdf_ocr::HasGlyphs(ocr.text)) {
				text = std::move(ocr.text);
				used_ocr = true;
				ocr_engine = pdf_ocr::BackendName(ocr.backend_used);
				ocr_confidence = static_cast<double>(ocr.confidence);
			}
			// else: keep native (possibly empty on image-only pages)
		} else if (page && g.needs_unread) {
			ocr_unread = DrawnBesideText(page);
		}
		if (page) {
			text = TrimPdfPageText(std::move(text));
		}

		for (idx_t col = 0; col < g.column_ids.size(); col++) {
			auto &out = output.data[col];
			switch (g.column_ids[col]) {
			case 0:
				OutString(out, count, g.Path());
				break;
			case 1:
				OutInt32(out, count, lane.page_idx + 1);
				break;
			case 2:
				OutInt32(out, count, g.PageCount());
				break;
			case 3:
				OutString(out, count, text);
				break;
			case 4:
				OutDouble(out, count, width);
				break;
			case 5:
				OutDouble(out, count, height);
				break;
			case 6:
				OutBool(out, count, has_text_layer);
				break;
			case 7:
				OutBool(out, count, used_ocr);
				break;
			case 8:
				used_ocr ? OutDouble(out, count, ocr_confidence) : OutDoubleNull(out, count);
				break;
			case 9:
				OutStringOrNull(out, count, page_label);
				break;
			case 10:
				has_ocr_dpi_used ? OutInt32(out, count, ocr_dpi_used) : OutInt32Null(out, count);
				break;
			case 11:
				has_layer_agreement ? OutDouble(out, count, layer_agreement) : OutDoubleNull(out, count);
				break;
			case 12:
				OutStringOrNull(out, count, ocr_engine);
				break;
			case 13:
				has_ocr_dpi_used || ocr_unread > 0 ? OutDouble(out, count, ocr_unread) : OutDoubleNull(out, count);
				break;
			case 14:
				OutStringOrNull(out, count, ocr_missing_language);
				break;
			case 15:
				if (has_ocr_dpi_used)
					OutDouble(out, count, ocr_unsure);
				else
					OutDoubleNull(out, count);
				break;
			default:
				// DuckDB requests a row-id placeholder for cardinality-only scans.
				D_ASSERT(g.column_ids[col] == COLUMN_IDENTIFIER_ROW_ID);
				out.SetValue(count, Value::BIGINT(lane.page_idx));
				break;
			}
		}
		count++;
	}
	output.SetChildCardinality(count);
}

void RegisterReadPages(PdfRegistry &registry) {
	TableFunction read_pdf("read_pdf", {LogicalType::VARCHAR}, ReadPdfScan, ReadPdfBind, ReadPdfInitGlobal);
	read_pdf.projection_pushdown = true;
	AddOcrNamedParams(read_pdf);
	AddNamedParameter(read_pdf, "layout", LogicalType::VARCHAR);
	AddNamedParameter(read_pdf, "ignore_errors", LogicalType::BOOLEAN);
	// Only this grain compares the text layer with OCR.
	AddNamedParameter(read_pdf, "ocr_verify_layer", LogicalType::BOOLEAN);
	AddNamedParameter(read_pdf, "ocr_layer_agreement", LogicalType::DOUBLE);
	registry.readers.AddReader("page", NativePdfReader<PdfReadBindData, PdfPageLane>(read_pdf));
}

} // namespace pdf
} // namespace duckdb
