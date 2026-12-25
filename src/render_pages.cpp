// pdf_render: pages as PNG or SVG, in memory or on disk.
#include "render_pages.hpp"
#include "export_text.hpp"
#include "page_image.hpp"
#include "page_scan.hpp"
#include "page_tasks.hpp"
#include "pdf_options.hpp"
#include "pdf_output.hpp"
#include "png_writer.hpp"
#include "registry.hpp"

namespace duckdb {
namespace pdf {

static string CheckRenderFormat(const string &format) {
	const auto lower = StringUtil::Lower(format);
	if (lower != "png" && lower != "svg") {
		throw InvalidInputException("pdf_render: format must be 'png' or 'svg' (got '%s')", format);
	}
	return lower;
}

static void CheckRenderDpi(int32_t dpi) {
	if (dpi < 1 || dpi > 2400) {
		throw InvalidInputException("pdf_render: dpi must be between 1 and 2400 (got %d)", dpi);
	}
}

// A page as PNG bytes. SVG output embeds the same picture.
struct PagePng {
	string bytes;
	int width = 0;
	int height = 0;
};

static PagePng RenderPageToPng(ClientContext &context, poppler::page &page, int page_no, int dpi) {
	const auto image = RenderPageImage(context, "pdf_render", page, page_no, dpi);
	pdf_interrupt::Check(); // drawing can take seconds
	PagePng png;
	png.width = image.width();
	png.height = image.height();
	pdf_png::Pixels pixels;
	pixels.data = image.const_data();
	pixels.width = image.width();
	pixels.height = image.height();
	pixels.bytes_per_row = static_cast<size_t>(image.bytes_per_row());
	pixels.format = pdf_png::Format::BGRX;
	pixels.dpi = dpi;
	try {
		png.bytes = pdf_png::Encode(pixels);
	} catch (const std::exception &e) {
		throw IOException("pdf_render: page %d: %s", page_no, string(e.what()));
	}
	return png;
}

// An <svg> of the size of the page in points, with the picture inside.
static string PngToSvg(poppler::page &page, const string &png) {
	const auto dimensions = PageDisplayDimensions(page);
	const string width = FmtCoord(dimensions.first);
	const string height = FmtCoord(dimensions.second);
	const string size = "width=\"" + width + "\" height=\"" + height + "\"";
	string out = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n";
	out += "<svg xmlns=\"http://www.w3.org/2000/svg\" xmlns:xlink=\"http://www.w3.org/1999/xlink\" " + size +
	       " viewBox=\"0 0 " + width + " " + height + "\">\n";
	out += "<image " + size + " href=\"data:image/png;base64,";
	out += Blob::ToBase64(string_t(png.data(), static_cast<uint32_t>(png.size())));
	out += "\"/>\n</svg>\n";
	return out;
}

string RenderPage(ClientContext &context, const PdfDocument &doc, int32_t page_no, int32_t dpi, const string &format) {
	const bool svg = CheckRenderFormat(format) == "svg";
	CheckRenderDpi(dpi);
	const int page_count = doc->pages();
	if (page_no < 1 || page_no > page_count) {
		throw IOException("pdf_render: page %d is out of range (document has %d page%s)", page_no, page_count,
		                  page_count == 1 ? "" : "s");
	}
	PopplerDocGuard poppler_guard;
	auto page = doc.Page(page_no - 1);
	if (!page) {
		throw IOException("pdf_render: could not read page %d", page_no);
	}
	auto png = RenderPageToPng(context, *page, page_no, dpi);
	return svg ? PngToSvg(*page, png.bytes) : std::move(png.bytes);
}

struct PdfRenderBindData : public TableFunctionData {
	vector<string> files;
	PdfOptions opt;
	string format = "png";
	int32_t dpi = 150;
	string out_dir; // only for output_dir := ...
	bool ignore_errors = false;
};

static unique_ptr<PdfRenderBindData> BindRender(ClientContext &context, TableFunctionBindInput &input) {
	auto result = make_uniq<PdfRenderBindData>();
	ParseNamed(input, result->opt);
	result->files = ResolveFiles(context, input);
	result->ignore_errors = IgnoresErrors(input);
	for (auto &option : input.named_parameters) {
		if (option.first == Identifier("dpi")) {
			result->dpi = IntegerValue::Get(option.second);
		} else if (option.first == Identifier("format")) {
			result->format = CheckRenderFormat(StringValue::Get(option.second));
		}
	}
	CheckRenderDpi(result->dpi);
	return result;
}

// pdf_render(files): one row per page, rendered only when the picture or its size is selected.
struct PdfPageImagesScan : public PdfPageScan {
	using PdfPageScan::PdfPageScan;

	vector<column_t> column_ids;
	bool needs_image = false;
};

static unique_ptr<FunctionData> PdfPageImagesBind(ClientContext &context, TableFunctionBindInput &input,
                                                  vector<LogicalType> &return_types, vector<Identifier> &names) {
	auto result = BindRender(context, input);
	return_types = {LogicalType::VARCHAR,
	                LogicalType::INTEGER,
	                LogicalType::INTEGER,
	                LogicalType::INTEGER,
	                LogicalType::INTEGER,
	                LogicalType::INTEGER,
	                result->format == "svg" ? LogicalType::VARCHAR : LogicalType::BLOB};
	names = {"file", "page", "page_count", "dpi", "width", "height", Identifier(result->format)};
	return std::move(result);
}

static unique_ptr<GlobalTableFunctionState> PdfPageImagesInit(ClientContext &context, TableFunctionInitInput &input) {
	auto &bind = input.bind_data->Cast<PdfRenderBindData>();
	auto scan = make_uniq<PdfPageImagesScan>(context, bind.files[0], bind.opt);
	scan->column_ids = input.column_ids;
	for (auto column : scan->column_ids) {
		scan->needs_image = scan->needs_image || column == 4 || column == 5 || column == 6;
	}
	return std::move(scan);
}

static void PdfPageImagesDecode(ClientContext &context, TableFunctionInput &data_p, DataChunk &output) {
	auto &bind = data_p.bind_data->Cast<PdfRenderBindData>();
	auto &scan = data_p.global_state->Cast<PdfPageImagesScan>();
	auto &lane = data_p.local_state->Cast<PdfPageLane>();
	// Rendering is slow and pictures are large, so a page is returned as soon as it is done.
	const idx_t max_rows = scan.needs_image ? 1 : STANDARD_VECTOR_SIZE;
	idx_t count = 0;
	while (count < max_rows && lane.NextPage(scan)) {
		const int page_no = lane.page_idx + 1;
		PagePng png;
		if (scan.needs_image) {
			if (!lane.page) {
				throw IOException("pdf_render: could not read page %d", page_no);
			}
			png = RenderPageToPng(context, *lane.page, page_no, bind.dpi);
		}
		for (idx_t col = 0; col < scan.column_ids.size(); ++col) {
			auto &out = output.data[col];
			switch (scan.column_ids[col]) {
			case 0:
				OutString(out, count, scan.Path());
				break;
			case 1:
				OutInt32(out, count, page_no);
				break;
			case 2:
				OutInt32(out, count, scan.PageCount());
				break;
			case 3:
				OutInt32(out, count, bind.dpi);
				break;
			case 4:
				OutInt32(out, count, png.width);
				break;
			case 5:
				OutInt32(out, count, png.height);
				break;
			case 6:
				if (bind.format == "svg") {
					PopplerDocGuard poppler_guard;
					OutString(out, count, PngToSvg(*lane.page, png.bytes));
				} else {
					OutBlob(out, count, png.bytes);
				}
				break;
			}
		}
		count++;
	}
	output.SetChildCardinality(count);
}

// pdf_render(files, output_dir := ...): writes <output_dir>/<stem>/p1.png, p2.png, ... and
// returns one row per file written. Directories are made when missing, files replaced.
// All pages are written by the first scan call: not by bind, so EXPLAIN writes nothing, and
// not page by page, so a LIMIT on the rows does not leave pages out.
struct PdfWritePageImagesRow {
	string file;
	int page = 0;
	string out_path;
	int width = 0;
	int height = 0;
	int64_t bytes = 0;
};

struct PdfWritePageImagesState : public GlobalTableFunctionState {
	bool executed = false;
	idx_t emit_idx = 0;
	std::vector<PdfWritePageImagesRow> rows;
	idx_t MaxThreads() const override {
		return 1;
	}
};

// Output layout is out_dir/<stem>/p{N}.png. Two inputs that share a stem would
// silently overwrite each other. Compare stems case-insensitively so Windows
// (and case-insensitive macOS) cannot collide on Hello.pdf vs hello.pdf.
static void PdfWritePageImagesCheckStemCollisions(const vector<string> &files) {
	std::map<string, string> claimed;
	for (auto &path : files) {
		string stem = PdfOpsStem(path);
		PdfOpsCheckOutputStem("pdf_render", stem, path);
		string key = StringUtil::Lower(stem);
		auto it = claimed.find(key);
		if (it != claimed.end()) {
			throw InvalidInputException("pdf_render: output collision: inputs '%s' and '%s' both map to stem '%s'",
			                            it->second, path, key);
		}
		claimed[key] = path;
	}
}

static void PdfWriteBytesToFile(const string &path, const string &bytes) {
	AtomicPdfOutput staged(path);
	std::ofstream of(staged.TempPath(), std::ios::binary | std::ios::trunc);
	if (!of) {
		throw IOException("pdf_render: could not open '%s' for writing", path);
	}
	of.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
	if (!of) {
		throw IOException("pdf_render: short write to '%s'", path);
	}
	of.close();
	if (!of)
		throw IOException("pdf_render: failed closing '%s'", path);
	staged.Commit();
}

static unique_ptr<FunctionData> PdfWritePageImagesBind(ClientContext &context, TableFunctionBindInput &input,
                                                       vector<LogicalType> &return_types, vector<Identifier> &names) {
	auto result = BindRender(context, input);
	result->out_dir = StringValue::Get(input.inputs[1]);
	if (result->out_dir.empty()) {
		throw InvalidInputException("pdf_render: output_dir must not be empty");
	}
	PdfWritePageImagesCheckStemCollisions(result->files);
	return_types = {LogicalType::VARCHAR, LogicalType::INTEGER, LogicalType::VARCHAR,
	                LogicalType::INTEGER, LogicalType::INTEGER, LogicalType::BIGINT};
	names = {"file", "page", "out_path", "width", "height", "bytes"};
	return std::move(result);
}

static unique_ptr<GlobalTableFunctionState> PdfWritePageImagesInit(ClientContext &, TableFunctionInitInput &) {
	return make_uniq<PdfWritePageImagesState>();
}

static void CreateOutputDirectory(FileSystem &fs, const string &path) {
	if (fs.DirectoryExists(path)) {
		return;
	}
	try {
		fs.CreateDirectoriesRecursive(path);
	} catch (const std::exception &e) {
		throw IOException("pdf_render: could not create directory '%s': %s", path, ErrorData(e).RawMessage());
	}
}

// Writes the pages of one file, on all threads.
static void WritePageImages(ClientContext &context, const PdfRenderBindData &bind, const string &path, FileSystem &fs,
                            std::vector<PdfWritePageImagesRow> &rows) {
	unique_ptr<PdfPageScan> opened;
	try {
		opened = make_uniq<PdfPageScan>(context, path, bind.opt);
	} catch (const std::exception &) {
		context.BlockingInterruptCheck();
		if (!bind.ignore_errors) {
			throw;
		}
		return;
	}
	auto &scan = *opened;
	const idx_t first_row = rows.size();
	const idx_t pages = static_cast<idx_t>(scan.EndPage() - scan.FirstPage());
	if (pages == 0) {
		return;
	}
	const string stem_dir = fs.JoinPath(bind.out_dir, PdfOpsStem(path));
	CreateOutputDirectory(fs, stem_dir);
	rows.resize(first_row + pages);
	std::atomic<idx_t> next {0};
	RunOnThreads(context, pages, [&]() {
		PdfDocument document;
		for (idx_t i; (i = next++) < pages;) {
			pdf_interrupt::Check();
			if (!document) {
				document = scan.BorrowDocument();
			}
			auto &row = rows[first_row + i];
			row.file = path;
			row.page = scan.FirstPage() + static_cast<int>(i) + 1;
			string encoded;
			{
				PopplerDocGuard poppler_guard;
				auto page = document.Page(row.page - 1);
				if (!page) {
					throw IOException("pdf_render: could not read page %d", row.page);
				}
				auto png = RenderPageToPng(context, *page, row.page, bind.dpi);
				row.width = png.width;
				row.height = png.height;
				encoded = bind.format == "svg" ? PngToSvg(*page, png.bytes) : std::move(png.bytes);
			}
			row.bytes = static_cast<int64_t>(encoded.size());
			row.out_path = fs.JoinPath(stem_dir, "p" + std::to_string(row.page) + "." + bind.format);
			PdfWriteBytesToFile(row.out_path, encoded);
		}
	});
}

static void PdfWritePageImagesExecute(ClientContext &context, const PdfRenderBindData &bind,
                                      std::vector<PdfWritePageImagesRow> &rows) {
	PdfCheckAccess(context, bind.out_dir, FileType::FILE_TYPE_DIR);
	for (const auto &file : bind.files) {
		PdfCheckAccess(context, file);
	}
	auto fs = FileSystem::CreateLocal();
	CreateOutputDirectory(*fs, bind.out_dir);
	for (auto &path : bind.files) {
		WritePageImages(context, bind, path, *fs, rows);
	}
}

static void PdfWritePageImagesScan(ClientContext &context, TableFunctionInput &data_p, DataChunk &output) {
	auto &bind = data_p.bind_data->Cast<PdfRenderBindData>();
	auto &st = data_p.global_state->Cast<PdfWritePageImagesState>();
	if (!st.executed) {
		// Side effects at scan time (not bind), so EXPLAIN writes nothing.
		PdfWritePageImagesExecute(context, bind, st.rows);
		st.executed = true;
	}
	idx_t count = 0;
	while (count < STANDARD_VECTOR_SIZE && st.emit_idx < st.rows.size()) {
		auto &row = st.rows[st.emit_idx];
		OutString(output.data[0], count, row.file);
		OutInt32(output.data[1], count, row.page);
		OutString(output.data[2], count, row.out_path);
		OutInt32(output.data[3], count, row.width);
		OutInt32(output.data[4], count, row.height);
		OutInt64(output.data[5], count, row.bytes);
		st.emit_idx++;
		count++;
	}
	output.SetChildCardinality(count);
}

static void AddRenderParams(TableFunction &function) {
	AddNamedParameter(function, "password", LogicalType::VARCHAR);
	AddNamedParameter(function, "dpi", LogicalType::INTEGER);
	AddNamedParameter(function, "first_page", LogicalType::INTEGER);
	AddNamedParameter(function, "last_page", LogicalType::INTEGER);
	AddNamedParameter(function, "format", LogicalType::VARCHAR);
	AddNamedParameter(function, "ignore_errors", LogicalType::BOOLEAN);
}

void RegisterRenderPages(PdfRegistry &registry) {
	TableFunction pdf_page_images("pdf_page_images", {LogicalType::VARCHAR}, PdfPageImagesDecode, PdfPageImagesBind,
	                              PdfPageImagesInit);
	pdf_page_images.projection_pushdown = true;
	AddRenderParams(pdf_page_images);
	registry.render.AddReader("memory", NativePdfReader<PdfRenderBindData, PdfPageLane>(pdf_page_images));

	TableFunction pdf_write_page_images("pdf_write_page_images", {LogicalType::VARCHAR, LogicalType::VARCHAR},
	                                    PdfWritePageImagesScan, PdfWritePageImagesBind, PdfWritePageImagesInit);
	AddRenderParams(pdf_write_page_images);
	registry.render.AddReader("write", std::move(pdf_write_page_images));
}

} // namespace pdf
} // namespace duckdb
