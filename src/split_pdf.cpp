// pdf_split, by page or at blank pages.
#include "inspect_objects.hpp"
#include "page_image.hpp"
#include "page_scan.hpp"
#include "page_tasks.hpp"
#include "pdf_output.hpp"
#include "registry.hpp"

namespace duckdb {
namespace pdf {

// pdf_split(input, output_dir) -> TABLE(page INTEGER, file VARCHAR).
// Writes one single-page PDF per page as <output_dir>/<input_stem>_p<N>.pdf
// (N zero-padded to the page-count width); one row per emitted file.
struct PdfSplitBindData : public TableFunctionData {
	string input;
	string output_dir;
	string password;
	double blank_threshold = 0.995; // for mode := 'blank'
};

static unique_ptr<PdfSplitBindData> ReadSplitArguments(TableFunctionBindInput &input) {
	auto result = make_uniq<PdfSplitBindData>();
	result->input = StringValue::Get(input.inputs[0]);
	result->output_dir = StringValue::Get(input.inputs[1]);
	for (auto &kv : input.named_parameters) {
		auto key = StringUtil::Lower(kv.first.GetIdentifierName());
		if (key == "password") {
			result->password = StringValue::Get(kv.second);
		} else if (key == "blank_threshold") {
			result->blank_threshold = DoubleValue::Get(kv.second);
		}
	}
	return result;
}

static unique_ptr<FunctionData> PdfSplitBind(ClientContext &context, TableFunctionBindInput &input,
                                             vector<LogicalType> &return_types, vector<Identifier> &names) {
	return_types = {LogicalType::INTEGER, LogicalType::VARCHAR};
	names = {"page", "file"};
	return ReadSplitArguments(input);
}

static void CheckSplitPaths(ClientContext &context, const string &input, const string &output_dir) {
	PdfCheckAccess(context, input);
	PdfCheckAccess(context, output_dir, FileType::FILE_TYPE_DIR);
	PdfOpsCheckInputExists("pdf_split", input);
	if (!FileSystem::CreateLocal()->DirectoryExists(output_dir)) {
		throw InvalidInputException("pdf_split: output directory '%s' does not exist", output_dir);
	}
}

static std::vector<std::vector<Value>> SplitPages(ClientContext &context, const PdfSplitBindData &bind) {
	CheckSplitPaths(context, bind.input, bind.output_dir);
	std::vector<std::vector<Value>> rows;
	try {
		for (auto &file : pdf_qpdf::Split(bind.input, bind.output_dir, PdfOpsStem(bind.input), bind.password)) {
			rows.push_back({Value::INTEGER(static_cast<int32_t>(rows.size()) + 1), Value(file)});
		}
	} catch (const std::exception &e) {
		ThrowPdfError("pdf_split", bind.input, e);
	}
	return rows;
}

template <std::vector<std::vector<Value>> (*SPLIT)(ClientContext &, const PdfSplitBindData &)>
static void PdfSplitScan(ClientContext &context, TableFunctionInput &data_p, DataChunk &output) {
	auto &st = data_p.global_state->Cast<PdfQpdfRowsState>();
	if (!st.executed) {
		// Side effects happen at scan time (not bind), so EXPLAIN writes nothing.
		InterruptScope interrupt(context);
		st.rows = SPLIT(context, data_p.bind_data->Cast<PdfSplitBindData>());
		st.executed = true;
	}
	PdfQpdfRowsEmit(st, output);
}

//===--------------------------------------------------------------------===//
// pdf_split(mode := 'blank') -> TABLE(document
// INTEGER, first_page INTEGER, last_page INTEGER, page_count INTEGER, file
// VARCHAR).
//
// Mailroom batch splitting: an office scanner produces ONE PDF that is really
// N documents separated by blank sheets. A page is a SEPARATOR when it has no
// extractable text AND its raster is (near-)white — text-empty alone would
// false-positive on a full-page-image scan (e.g. a scanned photo with no OCR
// layer). Detection runs here, on the poppler side; the qpdf side
// (pdf_qpdf::SplitRanges, qpdf_assemble.cpp) only extracts the already-computed
// content-page ranges into separate files, exactly like pdf_split /
// pdf_qpdf::Split above but for multi-page ranges instead of one page each.
//===--------------------------------------------------------------------===//

// Renders the page at a low DPI (detection doesn't need print resolution) and
// reports whether the fraction of near-white pixels meets `threshold`.
static bool PageRendersNearWhite(ClientContext &context, poppler::page &page, int page_no, double threshold) {
	// Low resolution is enough to tell blank from content, and less will do for a poster.
	const auto size = PageDisplayDimensions(page);
	const double side = MaxValue(size.first, size.second);
	const int32_t dpi = side > 4000 ? MaxValue(1, static_cast<int32_t>(72 * 4000 / side)) : 72;
	const auto img = RenderPageImage(context, "pdf_split", page, page_no, dpi);
	const int width = img.width();
	const int height = img.height();
	const int stride = img.bytes_per_row();
	const auto *data = reinterpret_cast<const unsigned char *>(img.const_data());
	const unsigned char kNearWhiteChannel = 250; // out of 255, per color channel
	int64_t white_pixels = 0;
	const int64_t total_pixels = static_cast<int64_t>(width) * static_cast<int64_t>(height);
	for (int y = 0; y < height; y++) {
		const unsigned char *row = data + static_cast<size_t>(y) * static_cast<size_t>(stride);
		for (int x = 0; x < width; x++) {
			// poppler renders argb32; alpha is always opaque for a page raster, so
			// checking the first 3 bytes (order-agnostic for a whiteness test —
			// white is 255 on every channel regardless of byte order) is enough.
			const unsigned char *px = row + static_cast<size_t>(x) * 4;
			if (px[0] >= kNearWhiteChannel && px[1] >= kNearWhiteChannel && px[2] >= kNearWhiteChannel) {
				white_pixels++;
			}
		}
	}
	return total_pixels > 0 && (static_cast<double>(white_pixels) / static_cast<double>(total_pixels)) >= threshold;
}

static unique_ptr<FunctionData> PdfSplitBlankBind(ClientContext &context, TableFunctionBindInput &input,
                                                  vector<LogicalType> &return_types, vector<Identifier> &names) {
	auto result = ReadSplitArguments(input);
	if (!(result->blank_threshold > 0.0) || result->blank_threshold > 1.0) {
		throw InvalidInputException("pdf_split: blank_threshold must be in (0, 1] (got %f)", result->blank_threshold);
	}
	return_types = {LogicalType::INTEGER, LogicalType::INTEGER, LogicalType::INTEGER, LogicalType::INTEGER,
	                LogicalType::VARCHAR};
	names = {"document", "first_page", "last_page", "page_count", "file"};
	return std::move(result);
}

// Detects separator pages, then delegates the actual file writing to qpdf.
static std::vector<std::vector<Value>> SplitAtBlankPages(ClientContext &context, const PdfSplitBindData &bind) {
	CheckSplitPaths(context, bind.input, bind.output_dir);

	FileBytes storage;
	const auto &bytes = BorrowAllBytes(context, bind.input, storage);
	PdfOptions opt;
	opt.function = "pdf_split";
	opt.password = bind.password;
	PdfPageScan scan(context, bytes, bind.input, opt);
	const int page_count = scan.PageCount();

	std::vector<char> is_separator(static_cast<size_t>(page_count), 0); // not bool: threads write neighbours
	std::atomic<int> next {0};
	RunOnThreads(context, static_cast<idx_t>(page_count), [&]() {
		PdfDocument doc;
		for (int i; (i = next++) < page_count;) {
			if (!doc) {
				doc = scan.BorrowDocument();
			}
			PopplerDocGuard poppler_guard;
			auto page = doc.Page(i);
			if (!page) {
				continue; // unreadable page: never treat as a separator
			}
			const bool has_text = pdf_ocr::HasGlyphs(PopplerPageText(*page, poppler::page::physical_layout));
			is_separator[i] = !has_text && PageRendersNearWhite(context, *page, i + 1, bind.blank_threshold);
		}
	});

	// Contiguous runs of non-separator pages, 1-based inclusive. Leading /
	// trailing / consecutive separator pages simply never open (or immediately
	// close without opening) a run, so no empty document is ever emitted; an
	// all-blank file leaves `ranges` empty, so zero rows are emitted.
	std::vector<std::pair<int, int>> ranges;
	int range_start = -1;
	for (int i = 0; i < page_count; i++) {
		if (!is_separator[i]) {
			if (range_start == -1) {
				range_start = i;
			}
		} else if (range_start != -1) {
			ranges.emplace_back(range_start + 1, i);
			range_start = -1;
		}
	}
	if (range_start != -1) {
		ranges.emplace_back(range_start + 1, page_count);
	}

	std::vector<std::vector<Value>> rows;
	try {
		for (auto &file :
		     pdf_qpdf::SplitRanges(bind.input, bind.output_dir, PdfOpsStem(bind.input), ranges, bind.password)) {
			const auto &range = ranges[rows.size()];
			rows.push_back({Value::INTEGER(static_cast<int32_t>(rows.size()) + 1), Value::INTEGER(range.first),
			                Value::INTEGER(range.second), Value::INTEGER(range.second - range.first + 1), Value(file)});
		}
	} catch (const std::exception &e) {
		ThrowPdfError("pdf_split", bind.input, e);
	}
	return rows;
}

void RegisterSplitPdf(PdfRegistry &registry) {
	TableFunction pdf_split("pdf_split", {LogicalType::VARCHAR, LogicalType::VARCHAR}, PdfSplitScan<SplitPages>,
	                        PdfSplitBind, PdfQpdfRowsInit);
	AddNamedParameter(pdf_split, "password", LogicalType::VARCHAR);
	registry.split.Add("page", pdf_split);

	TableFunction pdf_split_blank("pdf_split_blank", {LogicalType::VARCHAR, LogicalType::VARCHAR},
	                              PdfSplitScan<SplitAtBlankPages>, PdfSplitBlankBind, PdfQpdfRowsInit);
	AddNamedParameter(pdf_split_blank, "blank_threshold", LogicalType::DOUBLE);
	AddNamedParameter(pdf_split_blank, "password", LogicalType::VARCHAR);
	registry.split.Add("blank", pdf_split_blank);
}

} // namespace pdf
} // namespace duckdb
