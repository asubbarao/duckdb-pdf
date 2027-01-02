// pdf_ocr: write the OCR text layer into the document.
#include "page_scan.hpp"
#include "page_tasks.hpp"
#include "pdf_layout.hpp"
#include "pdf_options.hpp"
#include "pdf_output.hpp"
#include "pdf_page_ocr.hpp"
#include "registry.hpp"
#include "pdf_platform.hpp"

namespace duckdb {
namespace pdf {

struct PdfOcrRow {
	int page = 0;
	bool had_text_layer = false;
	bool ocr_applied = false;
	int words = 0;
	bool has_confidence = false;
	double mean_confidence = 0;
	double seconds = 0;
};

struct PdfOcrBindData : public TableFunctionData {
	string input;
	string output;
	PdfOptions opt;
	bool force = false;
};

struct PdfOcrState : public GlobalTableFunctionState {
	bool executed = false;
	idx_t emit_idx = 0;
	std::vector<PdfOcrRow> rows;
	idx_t MaxThreads() const override {
		return 1;
	}
};

static string PdfOcrTempBase(const string &directory, int page, int pass) {
#ifdef _WIN32
	const char sep = '\\';
#else
	const char sep = '/';
#endif
	return directory + sep + "pdf_ocr_" + BaseUUID::ToString(UUID::GenerateRandomUUID()) + "_p" + std::to_string(page) +
	       "_pass" + std::to_string(pass);
}

static pdf_ocr::PdfResult RenderOcrLayer(poppler::page *page, const PdfOptions &po, int dpi, const string &base) {
	auto opt = MakeOcrOptions(po, false);
	opt.dpi = dpi;
	poppler::image image = RenderPageForOcr(page, dpi);
	if (!image.is_valid()) {
		throw IOException("pdf_ocr: failed to render page");
	}
	try {
		return pdf_ocr::RenderSearchablePdf(reinterpret_cast<const unsigned char *>(image.const_data()), image.width(),
		                                    image.height(), image.bytes_per_row(), PopplerFormatToOcr(image.format()),
		                                    base, opt);
	} catch (const std::exception &e) {
		pdf_interrupt::Check(); // a cancelled query looks like a failure
		throw IOException("pdf_ocr: %s", string(e.what()));
	}
}

// What OCR made of one page.
struct PdfOcrPage {
	PdfOcrRow row;
	pdf_qpdf::TextLayer layer;             // no path when the page keeps what it has
	std::vector<TempFileGuard> temp_files; // the layer is one of them
};

static void OcrOnePage(const PdfDocument &doc, int page_idx, const PdfOptions &po, bool force, const string &directory,
                       PdfOcrPage &result) {
	PdfPage page;
	bool had_text_layer = false;
	bool native_not_usable = false;
	bool is_blank = false;
	size_t readable_native_words = 0;
	auto &row = result.row;
	row.page = page_idx + 1;
	{
		PopplerDocGuard poppler_guard;
		page = doc.Page(page_idx);
		if (!page) {
			throw IOException("pdf_ocr: could not read page %d", page_idx + 1);
		}
		const auto rect = page->page_rect();
		auto native_boxes = MergeSpacelessBoxes(page.Words());
		auto layout_words = LayoutWordsFromBoxes(native_boxes);
		for (const auto &word : layout_words) {
			if (pdf_ocr::HasGlyphs(word.text)) {
				row.words++;
			}
		}
		had_text_layer = pdf_ocr::HasGlyphs(LayoutPageText(layout_words, rect.width(), rect.height()));
		// A page stamped with a page number or Bates label over a scan, or
		// one whose text layer is unreadable, reads as text, so the skip
		// below would leave the page un-OCR'd. The read_pdf grains already
		// see through both.
		native_not_usable = had_text_layer && (TextLayerIsUnreadable(TallyBoxes(native_boxes)) ||
		                                       NativeLayerIsAStampOverAScan(page, native_boxes));
		readable_native_words = ReadableWordCount(native_boxes);
		is_blank = native_boxes.empty() && !page.ShowsMoreThanText();
	}
	row.had_text_layer = had_text_layer;
	const bool selected = row.page >= po.first_page && (po.last_page < 0 || row.page <= po.last_page);
	if (!selected || is_blank || (had_text_layer && !force && !native_not_usable)) {
		return;
	}

	const auto started = std::chrono::steady_clock::now();
	int attempt = 0;
	std::vector<std::pair<int32_t, string>> attempt_paths;
	auto render_layer = [&](int32_t dpi) {
		pdf_interrupt::Check();
		const string base = PdfOcrTempBase(directory, row.page, ++attempt);
		const string path = base + ".pdf";
		result.temp_files.emplace_back(path);
		attempt_paths.emplace_back(dpi, path);
		return RenderOcrLayer(page.get(), po, dpi, base);
	};
	auto [chosen, chosen_dpi] = OcrAtCandidateDpis<pdf_ocr::PdfResult>(page, po, render_layer);
	if (!po.ocr_dpi_was_list && po.ocr_retry && chosen.confidence < 55 && po.ocr_dpi < 400) {
		auto second = render_layer(chosen_dpi * 2);
		if (second.confidence > chosen.confidence) {
			chosen_dpi = chosen_dpi * 2;
			chosen = second;
		}
	}
	// OCR wins only when it read more than the native layer's readable
	// words, mirroring the read_pdf grains — otherwise the added layer is
	// OCR noise next to a stamp. force_ocr keeps its unconditional behaviour.
	if (!force && native_not_usable && static_cast<size_t>(chosen.words) <= readable_native_words) {
		return;
	}
	for (const auto &candidate : attempt_paths) {
		if (candidate.first == chosen_dpi) {
			result.layer = {candidate.second, chosen.rotation};
			break;
		}
	}
	row.ocr_applied = true;
	row.words = chosen.words;
	row.mean_confidence = chosen.confidence;
	row.has_confidence = true;
	row.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
}

static void PdfOcrExecute(ClientContext &context, const string &input, const string &output, const PdfOptions &po,
                          bool force, std::vector<PdfOcrRow> &rows) {
	InterruptScope interrupt(context);
	PdfCheckAccess(context, input);
	PdfCheckAccess(context, output);
	PdfOpsCheckInOut("pdf_ocr", input, output);
	FileBytes storage;
	const auto &bytes = BorrowAllBytes(context, input, storage);
	PdfOptions every_page; // pages that are not selected are copied, and have a row too
	every_page.function = "pdf_ocr";
	every_page.password = po.password;
	PdfPageScan scan(context, bytes, input, every_page);
	const auto backend = pdf_ocr::BackendFromString(po.ocr_backend, "pdf_ocr");
	if (backend != pdf_ocr::Backend::Tesseract && backend != pdf_ocr::Backend::Auto) {
		throw InvalidInputException("pdf_ocr: the searchable-PDF renderer requires ocr_backend := 'tesseract'");
	}

	const WorkDirectory directory(context); // outlives the files of `pages`
	std::vector<PdfOcrPage> pages(static_cast<size_t>(scan.PageCount()));
	std::atomic<size_t> next {0};
	RunOnThreads(context, pages.size(), [&]() {
		PdfDocument doc;
		for (size_t i; (i = next++) < pages.size();) {
			if (!doc) {
				doc = scan.BorrowDocument();
			}
			OcrOnePage(doc, static_cast<int>(i), po, force, directory.Path(), pages[i]);
		}
	});
	std::vector<pdf_qpdf::TextLayer> layers;
	for (auto &page : pages) {
		layers.push_back(page.layer);
		rows.push_back(page.row);
	}

	try {
		AtomicPdfOutput staged(output);
		pdf_qpdf::AddTextLayers(input, staged.TempPath(), layers, po.password);
		staged.Commit();
	} catch (const std::exception &e) {
		ThrowPdfError("pdf_ocr", input, e);
	}
}

static unique_ptr<FunctionData> PdfOcrBind(ClientContext &context, TableFunctionBindInput &input,
                                           vector<LogicalType> &return_types, vector<Identifier> &names) {
	CheckNoNullArguments(input);
	auto result = make_uniq<PdfOcrBindData>();
	result->input = StringValue::Get(input.inputs[0]);
	result->output = StringValue::Get(input.inputs[1]);
	ParseNamed(input, result->opt);
	PdfCheckOcrPaths(context, result->opt);
	for (auto &kv : input.named_parameters) {
		if (StringUtil::Lower(kv.first.GetIdentifierName()) == "force") {
			result->force = BooleanValue::Get(kv.second);
		}
	}
	return_types = {LogicalType::INTEGER, LogicalType::BOOLEAN, LogicalType::BOOLEAN, LogicalType::INTEGER,
	                LogicalType::DOUBLE,  LogicalType::DOUBLE,  LogicalType::VARCHAR};
	names = {"page", "had_text_layer", "ocr_applied", "words", "mean_confidence", "seconds", "out_path"};
	return std::move(result);
}

static unique_ptr<GlobalTableFunctionState> PdfOcrInit(ClientContext &, TableFunctionInitInput &) {
	return make_uniq<PdfOcrState>();
}

static void PdfOcrScan(ClientContext &context, TableFunctionInput &data_p, DataChunk &output) {
	auto &bind = data_p.bind_data->Cast<PdfOcrBindData>();
	auto &state = data_p.global_state->Cast<PdfOcrState>();
	if (!state.executed) {
		PdfOcrExecute(context, bind.input, bind.output, bind.opt, bind.force, state.rows);
		state.executed = true;
	}
	idx_t count = 0;
	while (count < STANDARD_VECTOR_SIZE && state.emit_idx < state.rows.size()) {
		auto &row = state.rows[state.emit_idx++];
		OutInt32(output.data[0], count, row.page);
		OutBool(output.data[1], count, row.had_text_layer);
		OutBool(output.data[2], count, row.ocr_applied);
		OutInt32(output.data[3], count, row.words);
		if (row.has_confidence) {
			OutDouble(output.data[4], count, row.mean_confidence);
		} else {
			OutDoubleNull(output.data[4], count);
		}
		OutDouble(output.data[5], count, row.seconds);
		OutString(output.data[6], count, bind.output);
		count++;
	}
	output.SetChildCardinality(count);
}

void RegisterSearchableOcr(PdfRegistry &registry) {
	// pdf_ocr: persist Tesseract's invisible text layer, then splice it into the
	// original document so pages without OCR remain structurally untouched.
	TableFunction pdf_ocr("pdf_ocr", {LogicalType::VARCHAR, LogicalType::VARCHAR}, PdfOcrScan, PdfOcrBind, PdfOcrInit);
	AddOcrNamedParams(pdf_ocr);
	AddNamedParameter(pdf_ocr, "force", LogicalType::BOOLEAN);
	registry.RegisterFunction(pdf_ocr);
}

} // namespace pdf
} // namespace duckdb
