// pdf_render: pages as PNG or SVG, in memory or on disk.
#include "render_pages.hpp"
#include "export_text.hpp"
#include "native_reader.hpp"
#include "pdf_input.hpp"
#include "pdf_options.hpp"
#include "pdf_output.hpp"
#include "registry.hpp"
#include "pdf_platform.hpp"

namespace duckdb {
namespace pdf {

// One page as PNG bytes, by way of a temporary file: Poppler's PNG writer needs a path.
static string RenderPageToPngBytes(poppler::document &doc, int32_t page_no, int32_t dpi) {
	PopplerDocGuard poppler_guard;
	PreparePopplerForRendering();

	unique_ptr<poppler::page> page(doc.create_page(page_no - 1));
	if (!page) {
		throw IOException("pdf_render: could not read page %d", (int)page_no);
	}

	// Rasterize the page (same render hints as the OCR path).
	poppler::page_renderer renderer;
	renderer.set_render_hint(poppler::page_renderer::antialiasing, true);
	renderer.set_render_hint(poppler::page_renderer::text_antialiasing, true);
	poppler::image img = renderer.render_page(page.get(), dpi, dpi);
	if (!img.is_valid()) {
		throw IOException("pdf_render: failed to render page %d", (int)page_no);
	}

	// Write the raster to a unique temp file as PNG. image::save() needs a real
	// on-disk path; we build one from a portable temp dir plus a random UUID for a
	// thread-safe, cross-platform unique name, and always remove it on scope exit.
#ifdef _WIN32
	const char sep = '\\';
#else
	const char sep = '/';
#endif
	string unique = BaseUUID::ToString(UUID::GenerateRandomUUID());
	string tmp_path = TempDir() + sep + "pdf_render_" + unique + ".png";
	TempFileGuard guard(tmp_path);

	if (!img.save(tmp_path, "png", dpi)) {
		// poppler returns false if it was built without a PNG writer, or on I/O
		// failure. Fail loudly — never silently degrade.
		throw IOException("pdf_render: poppler could not write a PNG for page %d (this poppler build may lack "
		                  "the PNG image writer)",
		                  (int)page_no);
	}

	// Read the PNG bytes back.
	std::ifstream in(tmp_path, std::ios::binary);
	if (!in) {
		throw IOException("pdf_render: could not reopen rendered PNG for page %d", (int)page_no);
	}
	string png((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
	in.close();
	if (png.size() < 8 || static_cast<unsigned char>(png[0]) != 0x89 || png[1] != 'P' || png[2] != 'N' ||
	    png[3] != 'G') {
		throw IOException("pdf_render: rendered output for page %d is not a valid PNG", (int)page_no);
	}
	return png;
}

// An SVG of the size of the displayed page, in points, that holds the PNG of the page.
static string PngToSvg(poppler::document &doc, int32_t page_no, const string &png) {
	PopplerDocGuard poppler_guard;
	string b64 = Blob::ToBase64(string_t(png.data(), static_cast<uint32_t>(png.size())));

	unique_ptr<poppler::page> page(doc.create_page(page_no - 1));
	if (!page) {
		throw IOException("pdf_render: could not read page %d", (int)page_no);
	}
	auto dimensions = PageDisplayDimensions(*page);
	string w = FmtCoord(dimensions.first);
	string h = FmtCoord(dimensions.second);
	string out = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n";
	out += "<svg xmlns=\"http://www.w3.org/2000/svg\" xmlns:xlink=\"http://www.w3.org/1999/xlink\" width=\"" + w +
	       "\" height=\"" + h + "\" viewBox=\"0 0 " + w + " " + h + "\">\n";
	out += "<image width=\"" + w + "\" height=\"" + h + "\" href=\"data:image/png;base64," + b64 + "\"/>\n";
	out += "</svg>\n";
	return out;
}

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

string RenderPage(poppler::document &doc, int32_t page_no, int32_t dpi, const string &format) {
	const bool svg = CheckRenderFormat(format) == "svg";
	CheckRenderDpi(dpi);
	PopplerDocGuard poppler_guard;
	const int n = doc.pages();
	if (page_no < 1 || page_no > n) {
		throw IOException("pdf_render: page %d is out of range (document has %d page%s)", (int)page_no, n,
		                  n == 1 ? "" : "s");
	}
	auto png = RenderPageToPngBytes(doc, page_no, dpi);
	return svg ? PngToSvg(doc, page_no, png) : png;
}

// The size in pixels that a PNG states in its header.
static std::pair<int, int> PngSize(const string &png) {
	auto number = [&](idx_t offset) {
		int value = 0;
		for (idx_t i = offset; i < offset + 4; i++) {
			value = value << 8 | static_cast<unsigned char>(png[i]);
		}
		return value;
	};
	return png.size() < 24 ? std::make_pair(0, 0) : std::make_pair(number(16), number(20));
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
struct PdfPageImagesState : public GlobalTableFunctionState {
	vector<column_t> column_ids;
	bool needs_image = false;
	string file_bytes;
	PdfDocument doc;
	int page_count = 0;
	int next_page = 0;
	int last_page = 0;
	idx_t MaxThreads() const override {
		return 1;
	}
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
	auto state = make_uniq<PdfPageImagesState>();
	state->column_ids = input.column_ids;
	for (auto col : state->column_ids)
		if (col == 4 || col == 5 || col == 6)
			state->needs_image = true;
	ReadAllBytes(context, bind.files[0], state->file_bytes);
	state->doc = LoadDoc(bind.opt.function, state->file_bytes, bind.opt.password, bind.files[0]);
	state->page_count = state->doc->pages();
	state->next_page = bind.opt.first_page;
	state->last_page =
	    bind.opt.last_page < 0 ? state->page_count : MinValue<int>(bind.opt.last_page, state->page_count);
	return std::move(state);
}

// PNG rendering is expensive: return a page promptly rather than filling a vector.
static void PdfPageImagesScan(ClientContext &context, TableFunctionInput &data_p, DataChunk &output) {
	auto &bind = data_p.bind_data->Cast<PdfRenderBindData>();
	auto &st = data_p.global_state->Cast<PdfPageImagesState>();
	if (st.next_page > st.last_page) {
		output.SetChildCardinality(0);
		return;
	}
	context.BlockingInterruptCheck();
	const int page = st.next_page++;
	string png;
	if (st.needs_image)
		png = RenderPageToPngBytes(*st.doc, page, bind.dpi);
	const auto size = PngSize(png);
	string encoded;
	if (st.needs_image && bind.format == "svg")
		encoded = PngToSvg(*st.doc, page, png);
	for (idx_t col = 0; col < st.column_ids.size(); ++col) {
		auto &out = output.data[col];
		switch (st.column_ids[col]) {
		case 0:
			OutString(out, 0, bind.files[0]);
			break;
		case 1:
			OutInt32(out, 0, page);
			break;
		case 2:
			OutInt32(out, 0, st.page_count);
			break;
		case 3:
			OutInt32(out, 0, bind.dpi);
			break;
		case 4:
			OutInt32(out, 0, size.first);
			break;
		case 5:
			OutInt32(out, 0, size.second);
			break;
		case 6:
			if (bind.format == "svg")
				OutString(out, 0, encoded);
			else
				OutBlob(out, 0, png);
			break;
		default:
			out.SetValue(0, Value::BIGINT(page - 1));
			break;
		}
	}
	output.SetChildCardinality(1);
}

// pdf_render(files, output_dir := ...): writes <output_dir>/<stem>/p1.png, p2.png, ... and
// returns one row per file written. Directories are made when missing, files replaced.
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

static void PdfWritePageImagesExecute(ClientContext &context, const PdfRenderBindData &bind,
                                      std::vector<PdfWritePageImagesRow> &rows) {
	PdfCheckAccess(context, bind.out_dir, FileType::FILE_TYPE_DIR);
	for (const auto &file : bind.files)
		PdfCheckAccess(context, file);
	auto fs = FileSystem::CreateLocal();
	auto make_directory = [&](const string &path) {
		try {
			fs->CreateDirectoriesRecursive(path);
		} catch (const std::exception &e) {
			throw IOException("pdf_render: could not create directory '%s': %s", path, ErrorData(e).RawMessage());
		}
	};
	make_directory(bind.out_dir);

	for (auto &path : bind.files) {
		string bytes;
		PdfDocument doc;
		try {
			ReadAllBytes(context, path, bytes);
			doc = LoadDoc(bind.opt.function, bytes, bind.opt.password, path);
		} catch (const std::exception &) {
			context.BlockingInterruptCheck();
			if (!bind.ignore_errors) {
				throw;
			}
			continue;
		}
		const int page_count = doc->pages();
		const int first = bind.opt.first_page;
		const int last = bind.opt.last_page < 0 ? page_count : MinValue<int>(bind.opt.last_page, page_count);
		if (first > page_count) {
			continue;
		}
		const string stem_dir = fs->JoinPath(bind.out_dir, PdfOpsStem(path));
		make_directory(stem_dir);

		for (int p = first; p <= last; p++) {
			context.BlockingInterruptCheck();
			string png = RenderPageToPngBytes(*doc, p, bind.dpi);
			string encoded = bind.format == "svg" ? PngToSvg(*doc, p, png) : png;
			string out_path = fs->JoinPath(stem_dir, "p" + std::to_string(p) + "." + bind.format);
			PdfWriteBytesToFile(out_path, encoded);

			PdfWritePageImagesRow row;
			row.file = path;
			row.page = p;
			row.out_path = out_path;
			row.bytes = static_cast<int64_t>(encoded.size());
			std::tie(row.width, row.height) = PngSize(png);
			rows.push_back(std::move(row));
		}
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
	TableFunction pdf_page_images("pdf_page_images", {LogicalType::VARCHAR}, PdfPageImagesScan, PdfPageImagesBind,
	                              PdfPageImagesInit);
	pdf_page_images.projection_pushdown = true;
	AddRenderParams(pdf_page_images);
	registry.render.AddReader("memory", NativePdfReader<PdfRenderBindData>(pdf_page_images));

	TableFunction pdf_write_page_images("pdf_write_page_images", {LogicalType::VARCHAR, LogicalType::VARCHAR},
	                                    PdfWritePageImagesScan, PdfWritePageImagesBind, PdfWritePageImagesInit);
	AddRenderParams(pdf_write_page_images);
	registry.render.AddReader("write", std::move(pdf_write_page_images));
}

} // namespace pdf
} // namespace duckdb
