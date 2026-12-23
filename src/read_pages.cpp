// read_pdf(grain := 'page')
#include "native_reader.hpp"
#include "pdf_input.hpp"
#include "pdf_layout.hpp"
#include "pdf_options.hpp"
#include "pdf_page_ocr.hpp"
#include "registry.hpp"

namespace duckdb {
namespace pdf {

//===--------------------------------------------------------------------===//
// read_pdf  -> (file, page, page_count, text)
//===--------------------------------------------------------------------===//
struct ReadPdfBindData : public TableFunctionData {
	vector<string> files;
	PdfOptions opt;
};

// One file's shared scan state. Bytes are loaded once (under load_mutex), then
// immutable; each worker opens its OWN poppler::document from those bytes and
// claims pages via next_page (intra-PDF parallelism).
struct ReadPdfFileSlot {
	string path;
	string bytes;                        // fallback ownership when there is no native input buffer
	const string *input_bytes = nullptr; // native reader owns its buffer for this scan's lifetime
	int page_count = 0;
	int first_page_0 = 0; // inclusive
	int last_page_0 = 0;  // exclusive
	bool has_page_labels = false;
	std::atomic<int> next_page {0}; // next 0-based page to claim
	std::atomic<bool> load_done {false};
	std::atomic<bool> load_failed {false};
	std::mutex load_mutex;
};

// Parallel scan: work unit = one page. Threads may process different pages of
// the same multi-page PDF (each with a private document). Multi-file scans
// still fan out across files as pages are claimed.
struct ReadPdfGlobalState : public GlobalTableFunctionState {
	explicit ReadPdfGlobalState(idx_t max_threads_p) : max_threads(max_threads_p) {
	}
	vector<unique_ptr<ReadPdfFileSlot>> slots;
	vector<column_t> column_ids;
	bool needs_page = false;
	bool needs_native_text = false;
	bool needs_ocr = false;
	const idx_t max_threads;
	idx_t MaxThreads() const override {
		return max_threads;
	}
};

struct ReadPdfLocalState : public LocalTableFunctionState {
	idx_t file_idx = NumericLimits<idx_t>::Maximum();
	int page_idx = 0; // 0-based, claimed page
	int page_count = 0;
	unique_ptr<poppler::document> doc; // owned by THIS thread only
	string current_file;
};

static unique_ptr<FunctionData> ReadPdfBind(ClientContext &context, TableFunctionBindInput &input,
                                            vector<LogicalType> &return_types, vector<Identifier> &names) {
	auto result = make_uniq<ReadPdfBindData>();
	result->files = ResolveFiles(context, StringValue::Get(input.inputs[0]));
	ParseNamed(input.named_parameters, result->opt);
	PdfCheckOcrPaths(context, result->opt);

	// has_text_layer: true when the native embedded text layer is non-blank.
	// used_ocr: true when OCR produced (or replaced) the returned text.
	// ocr_confidence: Tess MeanTextConf 0..100 when used_ocr, else NULL.
	// Together they make image-only vs embedded-text detection first-class without
	// a second pass over the file.
	return_types = {LogicalType::VARCHAR, LogicalType::INTEGER, LogicalType::INTEGER, LogicalType::VARCHAR,
	                LogicalType::DOUBLE,  LogicalType::DOUBLE,  LogicalType::BOOLEAN, LogicalType::BOOLEAN,
	                LogicalType::DOUBLE,  LogicalType::VARCHAR, LogicalType::INTEGER, LogicalType::DOUBLE};
	names = {"filename",       "page",     "page_count",     "text",  "width",        "height",
	         "has_text_layer", "used_ocr", "ocr_confidence", "label", "ocr_dpi_used", "layer_agreement"};
	return std::move(result);
}

// Load file bytes + page bounds once. Returns false if the file should be
// skipped (load_failed + ignore_errors). Throws when ignore_errors is false.
static bool EnsureFileSlotLoaded(ClientContext &context, const ReadPdfBindData &bind, ReadPdfFileSlot &slot) {
	if (slot.load_done.load(std::memory_order_acquire)) {
		return !slot.load_failed.load(std::memory_order_relaxed);
	}
	std::lock_guard<std::mutex> guard(slot.load_mutex);
	if (slot.load_done.load(std::memory_order_relaxed)) {
		return !slot.load_failed.load(std::memory_order_relaxed);
	}
	try {
		if (native_pdf_input && native_pdf_input->context == &context && native_pdf_input->path == slot.path) {
			if (native_pdf_input->error)
				std::rethrow_exception(native_pdf_input->error);
			slot.input_bytes = &native_pdf_input->bytes;
		} else {
			ReadAllBytes(context, slot.path, slot.bytes);
			slot.input_bytes = &slot.bytes;
		}
		// The native reader outlives its decode state and every local worker.
		auto probe = LoadDoc(*slot.input_bytes, bind.opt.password, slot.path);
		slot.page_count = probe->pages();
		slot.has_page_labels = pdf_qpdf::HasPageLabels(*slot.input_bytes, bind.opt.password);
		slot.first_page_0 = bind.opt.first_page > 0 ? bind.opt.first_page - 1 : 0;
		slot.last_page_0 =
		    bind.opt.last_page < 0 ? slot.page_count : MinValue<int>(bind.opt.last_page, slot.page_count);
		if (slot.first_page_0 < 0) {
			slot.first_page_0 = 0;
		}
		if (slot.first_page_0 > slot.last_page_0) {
			slot.first_page_0 = slot.last_page_0;
		}
		slot.next_page.store(slot.first_page_0, std::memory_order_relaxed);
		slot.load_failed.store(false, std::memory_order_relaxed);
	} catch (const std::exception &) {
		slot.load_failed.store(true, std::memory_order_relaxed);
		slot.load_done.store(true, std::memory_order_release);
		if (!bind.opt.ignore_errors) {
			throw;
		}
		return false;
	}
	slot.load_done.store(true, std::memory_order_release);
	return true;
}

// Claim the next page across all files. On success, local state holds a
// thread-private document positioned at page_idx. Multiple threads may hold
// independent documents over the same slot.bytes for different pages.
static bool ClaimNextPage(ClientContext &context, const ReadPdfBindData &bind, ReadPdfGlobalState &g,
                          ReadPdfLocalState &l) {
	for (idx_t fi = 0; fi < g.slots.size(); fi++) {
		auto &slot = *g.slots[fi];
		if (!EnsureFileSlotLoaded(context, bind, slot)) {
			continue;
		}
		// Fast-path: if the cursor is already past the end, skip the atomic.
		if (slot.next_page.load(std::memory_order_relaxed) >= slot.last_page_0) {
			continue;
		}
		int page = slot.next_page.fetch_add(1, std::memory_order_relaxed);
		if (page >= slot.last_page_0) {
			continue;
		}
		// Open / re-open private document when the claimed file changes.
		if (l.file_idx != fi || !l.doc) {
			l.file_idx = fi;
			l.current_file = slot.path;
			// The native reader owns the borrowed buffer for the scan lifetime.
			l.doc = LoadDoc(*slot.input_bytes, bind.opt.password, slot.path);
		}
		l.page_idx = page;
		l.page_count = slot.page_count;
		return true;
	}
	l.doc.reset();
	l.file_idx = NumericLimits<idx_t>::Maximum();
	return false;
}

static unique_ptr<GlobalTableFunctionState> ReadPdfInitGlobal(ClientContext &context, TableFunctionInitInput &input) {
	auto &bind = input.bind_data->Cast<ReadPdfBindData>();
	// Cap by scheduler threads, not file count — a single multi-page PDF must
	// still be allowed to use N workers (intra-PDF page parallelism).
	//
	// Workers own private documents. Windows serializes their Poppler calls
	// while I/O and Tesseract can overlap.
	auto scheduler_threads = (idx_t)TaskScheduler::GetScheduler(context).NumberOfThreads();
	idx_t max_threads = MaxValue<idx_t>(1, scheduler_threads);
	auto g = make_uniq<ReadPdfGlobalState>(max_threads);
	g->column_ids = input.column_ids;
	for (auto column_id : g->column_ids) {
		g->needs_ocr =
		    g->needs_ocr || column_id == 3 || column_id == 7 || column_id == 8 || column_id == 10 || column_id == 11;
		g->needs_native_text = g->needs_native_text || column_id == 6;
		g->needs_page = g->needs_page || column_id == 4 || column_id == 5 || column_id == 9;
	}
	g->needs_native_text = g->needs_native_text || g->needs_ocr;
	g->needs_page = g->needs_page || g->needs_native_text;
	g->slots.reserve(bind.files.size());
	for (auto &path : bind.files) {
		auto slot = make_uniq<ReadPdfFileSlot>();
		slot->path = path;
		g->slots.push_back(std::move(slot));
	}
	return std::move(g);
}

static unique_ptr<LocalTableFunctionState> ReadPdfInitLocal(ExecutionContext &context, TableFunctionInitInput &input,
                                                            GlobalTableFunctionState *gstate) {
	return make_uniq<ReadPdfLocalState>();
}

static void ReadPdfScan(ClientContext &context, TableFunctionInput &data_p, DataChunk &output) {
	auto &bind = data_p.bind_data->Cast<ReadPdfBindData>();
	auto &g = data_p.global_state->Cast<ReadPdfGlobalState>();
	auto &l = data_p.local_state->Cast<ReadPdfLocalState>();
	const bool auto_layout = !bind.opt.parse_tables && LayoutIsAuto(bind.opt.layout);
	auto layout = LayoutFromString(bind.opt.layout, bind.opt.parse_tables);

	idx_t count = 0;
	while (count < (g.needs_ocr ? 1 : STANDARD_VECTOR_SIZE)) {
		context.BlockingInterruptCheck();
		if (!ClaimNextPage(context, bind, g, l)) {
			break;
		}

		string text;
		double width = 0.0;
		double height = 0.0;
		string page_label;
		bool has_text_layer = false;
		bool used_ocr = false;
		double ocr_confidence = 0.0;
		bool has_ocr_confidence = false;
		int32_t ocr_dpi_used = 0;
		bool has_ocr_dpi_used = false;
		double layer_agreement = 0.0;
		bool has_layer_agreement = false;
		unique_ptr<poppler::page> page;
		bool want_ocr = false;
		{
			// create_page / page_rect / text: lock-free on POSIX (private doc);
			// fully serialized on Windows via PopplerDocGuard. Keep OCR outside
			// this scope so tesseract is not held under PopplerMutex on Win —
			// RenderPageForOcr re-acquires the lock for rasterization only.
			// TessBaseAPI is reused per worker (thread_local Init in ocr_ops).
			PopplerDocGuard poppler_guard;
			if (g.needs_page) {
				page.reset(l.doc->create_page(l.page_idx));
			}
			if (page) {
				auto poppler_label = UStringToUtf8(page->label());
				auto dimensions = PageDisplayDimensions(*page);
				width = dimensions.first;
				height = dimensions.second;
				if (g.slots[l.file_idx]->has_page_labels) {
					page_label = std::move(poppler_label);
				}
				// Probe the native text layer even under force_ocr so the
				// has_text_layer flag always reflects the PDF itself, not the
				// extraction path chosen by the caller.
				if (g.needs_native_text) {
					string native = LayoutAwarePageText(*page, auto_layout, layout, width, height);
					has_text_layer = pdf_ocr::HasGlyphs(native);
					text = native;
					const bool verify_layer = bind.opt.ocr_verify_layer && AlphanumericTokens(native).size() >= 10;
					want_ocr = g.needs_ocr && (bind.opt.force_ocr || bind.opt.auto_ocr || verify_layer);
				}
			}
		}
		// Outside the document guard: the stamp probe renders the page.
		const bool verify_this_layer = bind.opt.ocr_verify_layer && AlphanumericTokens(text).size() >= 10;
		if (page && want_ocr && !bind.opt.force_ocr && !verify_this_layer) {
			want_ocr = AutoOcrWantsPageText(page.get(), text);
		}
		if (page && want_ocr) {
			// best_effort under force_ocr too when the page has a native layer:
			// a blank raster (missing display fonts on a text PDF) must not
			// discard readable embedded text. Image-only pages still get the
			// loud missing-model error under force_ocr.
			const bool best_effort = !bind.opt.force_ocr || has_text_layer;
			auto ocr = OcrPageResult(page.get(), bind.opt, best_effort, &ocr_dpi_used);
			has_ocr_dpi_used = true;
			const bool compare_layer =
			    bind.opt.ocr_verify_layer && has_text_layer && AlphanumericTokens(text).size() >= 10;
			if (compare_layer) {
				layer_agreement = LayerAgreement(text, ocr.text);
				has_layer_agreement = true;
			}
			// Over a stamp, OCR wins only when it read more than the stamp itself.
			const bool ocr_adds =
			    bind.opt.force_ocr ||
			    (compare_layer ? layer_agreement < bind.opt.ocr_layer_agreement
			                   : (!has_text_layer || GlyphCount(ocr.text) > ReadableGlyphCount(text)));
			if (ocr_adds && pdf_ocr::HasGlyphs(ocr.text)) {
				text = std::move(ocr.text);
				used_ocr = true;
				ocr_confidence = static_cast<double>(ocr.confidence);
				has_ocr_confidence = true;
			}
			// else: keep native (possibly empty on image-only pages)
		}
		if (page) {
			text = TrimPdfPageText(std::move(text));
		}

		for (idx_t col = 0; col < g.column_ids.size(); col++) {
			auto &out = output.data[col];
			switch (g.column_ids[col]) {
			case 0:
				OutString(out, count, l.current_file);
				break;
			case 1:
				OutInt32(out, count, l.page_idx + 1);
				break;
			case 2:
				OutInt32(out, count, l.page_count);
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
				if (has_ocr_confidence) {
					OutDouble(out, count, ocr_confidence);
				} else {
					OutDoubleNull(out, count);
				}
				break;
			case 9:
				OutStringOrNull(out, count, page_label);
				break;
			case 10:
				if (has_ocr_dpi_used)
					OutInt32(out, count, ocr_dpi_used);
				else
					OutInt32Null(out, count);
				break;
			case 11:
				if (has_layer_agreement)
					OutDouble(out, count, layer_agreement);
				else
					OutDoubleNull(out, count);
				break;
			default:
				// DuckDB requests a row-id placeholder for cardinality-only scans.
				D_ASSERT(g.column_ids[col] == COLUMN_IDENTIFIER_ROW_ID);
				out.SetValue(count, Value::BIGINT(l.page_idx));
				break;
			}
		}
		count++;
	}
	output.SetChildCardinality(count);
}

void RegisterReadPages(PdfRegistry &registry) {
	TableFunction read_pdf("read_pdf", {LogicalType::VARCHAR}, ReadPdfScan, ReadPdfBind, ReadPdfInitGlobal,
	                       ReadPdfInitLocal);
	read_pdf.projection_pushdown = true;
	AddCommonNamedParams(read_pdf);
	// layout is registered per function rather than in AddCommonNamedParams, so a
	// reader that works off word geometry does not advertise a knob it ignores
	// (the same reason ignore_errors is registered here and not there).
	AddNamedParameter(read_pdf, "layout", LogicalType::VARCHAR);
	// Registered individually (not in AddCommonNamedParams) so it is only
	// advertised on functions that actually implement the skip behavior.
	AddNamedParameter(read_pdf, "ignore_errors", LogicalType::BOOLEAN);
	registry.readers.Add("page",
	                     NativePdfReader<ReadPdfBindData>(read_pdf, []() -> unique_ptr<LocalTableFunctionState> {
		                     return make_uniq<ReadPdfLocalState>();
	                     }));
}

} // namespace pdf
} // namespace duckdb
