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

//===--------------------------------------------------------------------===//
// pdf_to_svg(path, page[, dpi]) — REAL raster render of ONE 1-based page.
//
// The page is rasterized with poppler::page_renderer (the same render path the
// OCR code uses) and saved to a unique temp file as PNG via image::save(...,
// "png"). poppler's PNG writer uses libpng, which is ALREADY linked through
// poppler — no external process, no new dependency. The PNG bytes are read back,
// base64-encoded, and embedded as a <image href="data:image/png;base64,..."/>
// inside an <svg> sized to the page's POINT dimensions, so the raster scales to
// the page box. The temp file is always removed (RAII guard), even on error.
//===--------------------------------------------------------------------===//

// Shared PNG rasterization + temp-file roundtrip used by BOTH pdf_to_svg (to embed base64 raster)
// and pdf_to_png (to return raw BLOB). Exact same render hints, UUID naming, TempFileGuard,
// image::save + binary read + magic validation as the original pdf_to_svg path.
static string RenderPageToPngBytes(poppler::document &doc, int32_t page_no, int32_t dpi, const string &fn_name) {
	PopplerDocGuard poppler_guard;
	PreparePopplerForRendering();

	unique_ptr<poppler::page> page(doc.create_page(page_no - 1));
	if (!page) {
		throw IOException("%s: could not read page %d", fn_name.c_str(), (int)page_no);
	}

	// Rasterize the page (same render hints as the OCR path and original pdf_to_svg).
	poppler::page_renderer renderer;
	renderer.set_render_hint(poppler::page_renderer::antialiasing, true);
	renderer.set_render_hint(poppler::page_renderer::text_antialiasing, true);
	poppler::image img = renderer.render_page(page.get(), dpi, dpi);
	if (!img.is_valid()) {
		throw IOException("%s: failed to render page %d", fn_name.c_str(), (int)page_no);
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
	string tmp_path = TempDir() + sep + fn_name + "_" + unique + ".png";
	TempFileGuard guard(tmp_path);

	if (!img.save(tmp_path, "png", dpi)) {
		// poppler returns false if it was built without a PNG writer, or on I/O
		// failure. Fail loudly — never silently degrade.
		throw IOException("%s: poppler could not write a PNG for page %d (this poppler build may lack "
		                  "the PNG image writer)",
		                  fn_name.c_str(), (int)page_no);
	}

	// Read the PNG bytes back.
	std::ifstream in(tmp_path, std::ios::binary);
	if (!in) {
		throw IOException("%s: could not reopen rendered PNG for page %d", fn_name.c_str(), (int)page_no);
	}
	string png((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
	in.close();
	if (png.size() < 8 || static_cast<unsigned char>(png[0]) != 0x89 || png[1] != 'P' || png[2] != 'N' ||
	    png[3] != 'G') {
		throw IOException("%s: rendered output for page %d is not a valid PNG", fn_name.c_str(), (int)page_no);
	}
	return png;
}

static string PngToSvg(poppler::document &doc, int32_t page_no, const string &png) {
	PopplerDocGuard poppler_guard;
	// Base64-encode the PNG via DuckDB's blob helper.
	string b64 = Blob::ToBase64(string_t(png.data(), static_cast<uint32_t>(png.size())));

	// We still need a page for the rect; recreate (cheap) or could thread the rect out of helper.
	unique_ptr<poppler::page> page(doc.create_page(page_no - 1));
	if (!page) {
		throw IOException("pdf_to_svg: could not read page %d", (int)page_no);
	}
	auto rect = page->page_rect();
	string w = FmtCoord(rect.width());
	string h = FmtCoord(rect.height());
	string out = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n";
	out += "<svg xmlns=\"http://www.w3.org/2000/svg\" xmlns:xlink=\"http://www.w3.org/1999/xlink\" width=\"" + w +
	       "\" height=\"" + h + "\" viewBox=\"0 0 " + w + " " + h + "\">\n";
	out += "<image width=\"" + w + "\" height=\"" + h + "\" href=\"data:image/png;base64," + b64 + "\"/>\n";
	out += "</svg>\n";
	return out;
}

string DocToSvg(poppler::document &doc, int32_t page_no, int32_t dpi) {
	PopplerDocGuard poppler_guard;
	int n = doc.pages();
	if (page_no < 1 || page_no > n) {
		throw IOException("pdf_to_svg: page %d is out of range (document has %d page%s)", (int)page_no, n,
		                  n == 1 ? "" : "s");
	}
	if (dpi <= 0) {
		throw InvalidInputException("pdf_to_svg: dpi must be positive (got %d)", (int)dpi);
	}
	// Delegate the actual raster + temp PNG + read bytes to the shared helper (no duplication).
	string png = RenderPageToPngBytes(doc, page_no, dpi, "pdf_to_svg");

	return PngToSvg(doc, page_no, png);
}

//===--------------------------------------------------------------------===//
// pdf_to_png(path VARCHAR, page INTEGER[, dpi INTEGER]) -> BLOB
// pdf_to_png(data BLOB, page INTEGER[, dpi INTEGER]) -> BLOB
//
// Real raster render of a single 1-based page to PNG bytes (as BLOB).
// Reuses LoadRenderDoc/LoadBlobDoc, RenderPageToPngBytes (the exact raster+
// TempFileGuard+image::save path from pdf_to_svg), and error text conventions.
// Default dpi matches pdf_to_svg (150). Validation 1..2400 per ocr_dpi style.
//===--------------------------------------------------------------------===//

string DocToPng(poppler::document &doc, int32_t page_no, int32_t dpi) {
	PopplerDocGuard poppler_guard;
	int n = doc.pages();
	if (page_no < 1 || page_no > n) {
		throw IOException("pdf_to_png: page %d is out of range (document has %d page%s)", (int)page_no, n,
		                  n == 1 ? "" : "s");
	}
	if (dpi < 1 || dpi > 2400) {
		throw InvalidInputException("pdf_to_png: dpi must be between 1 and 2400 (got %d)", (int)dpi);
	}
	return RenderPageToPngBytes(doc, page_no, dpi, "pdf_to_png");
}

//---- pdf_page_images — render each page to PNG for SOTA / llm pipelines ----
struct PdfPageImagesBindData : public TableFunctionData {
	string format = "png";
	vector<string> files;
	PdfOptions opt;
	int32_t dpi = 150;
};

struct PdfPageImagesRow {
	int page = 0;
	int width = 0;
	int height = 0;
	string png;
};

struct PdfPageImagesState : public GlobalTableFunctionState {
	vector<column_t> column_ids;
	bool needs_image = false;
	idx_t file_idx = 0;
	string current_file;
	string file_bytes;
	unique_ptr<poppler::document> doc;
	int page_count = 0;
	int next_page = 0;
	int last_page = 0;
	idx_t MaxThreads() const override {
		return 1;
	}
};

static unique_ptr<FunctionData> PdfPageImagesBind(ClientContext &context, TableFunctionBindInput &input,
                                                  vector<LogicalType> &return_types, vector<Identifier> &names) {
	auto result = make_uniq<PdfPageImagesBindData>();
	result->files = ResolveFiles(context, StringValue::Get(input.inputs[0]));
	ParseNamed(input.named_parameters, result->opt);
	PdfCheckOcrPaths(context, result->opt);
	for (auto &kv : input.named_parameters) {
		if (StringUtil::Lower(kv.first.GetIdentifierName()) == "dpi") {
			result->dpi = IntegerValue::Get(kv.second);
		}
	}
	for (auto &kv : input.named_parameters) {
		if (StringUtil::Lower(kv.first.GetIdentifierName()) == "format")
			result->format = StringUtil::Lower(StringValue::Get(kv.second));
	}
	if (result->format != "png" && result->format != "svg")
		throw BinderException("pdf_render: format must be png or svg");
	if (result->dpi < 1 || result->dpi > 2400) {
		throw InvalidInputException("pdf_page_images: dpi must be between 1 and 2400 (got %d)", result->dpi);
	}
	return_types = {LogicalType::VARCHAR, LogicalType::INTEGER, LogicalType::INTEGER, LogicalType::INTEGER,
	                LogicalType::INTEGER, LogicalType::INTEGER, LogicalType::BLOB};
	names = {"file", "page", "page_count", "dpi", "width", "height", Identifier(result->format)};
	if (result->format == "svg")
		return_types[6] = LogicalType::VARCHAR;
	return std::move(result);
}

static unique_ptr<GlobalTableFunctionState> PdfPageImagesInit(ClientContext &, TableFunctionInitInput &input) {
	auto state = make_uniq<PdfPageImagesState>();
	state->column_ids = input.column_ids;
	for (auto col : state->column_ids)
		if (col == 4 || col == 5 || col == 6)
			state->needs_image = true;
	return std::move(state);
}

static void PdfPageImagesScan(ClientContext &context, TableFunctionInput &data_p, DataChunk &output) {
	auto &bind = data_p.bind_data->Cast<PdfPageImagesBindData>();
	auto &st = data_p.global_state->Cast<PdfPageImagesState>();
	// PNG rendering is expensive: return a page promptly rather than filling a vector.
	while (!st.doc || st.next_page > st.last_page) {
		st.doc.reset();
		if (st.file_idx >= bind.files.size()) {
			output.SetChildCardinality(0);
			return;
		}
		st.current_file = bind.files[st.file_idx++];
		ReadAllBytes(context, st.current_file, st.file_bytes);
		st.doc = LoadDoc(st.file_bytes, bind.opt.password, st.current_file);
		st.page_count = st.doc->pages();
		st.next_page = bind.opt.first_page > 0 ? bind.opt.first_page : 1;
		st.last_page = bind.opt.last_page < 0 ? st.page_count : MinValue<int>(bind.opt.last_page, st.page_count);
	}
	context.BlockingInterruptCheck();
	const int page = st.next_page++;
	string png;
	if (st.needs_image)
		png = RenderPageToPngBytes(*st.doc, page, bind.dpi, "pdf_page_images");
	int width = 0, height = 0;
	if (png.size() >= 24) {
		auto u32be = [](const char *b) -> int {
			return (static_cast<unsigned char>(b[0]) << 24) | (static_cast<unsigned char>(b[1]) << 16) |
			       (static_cast<unsigned char>(b[2]) << 8) | static_cast<unsigned char>(b[3]);
		};
		width = u32be(png.data() + 16);
		height = u32be(png.data() + 20);
	}
	string encoded;
	if (st.needs_image && bind.format == "svg")
		encoded = PngToSvg(*st.doc, page, png);
	for (idx_t col = 0; col < st.column_ids.size(); ++col) {
		auto &out = output.data[col];
		switch (st.column_ids[col]) {
		case 0:
			OutString(out, 0, st.current_file);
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
			OutInt32(out, 0, width);
			break;
		case 5:
			OutInt32(out, 0, height);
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

//---- pdf_write_page_images — render each page to on-disk PNG previews --------
//
// Product surface for apps that need preview trees on disk without shelling
// out to pdftoppm. Same raster path as pdf_page_images / pdf_to_png
// (RenderPageToPngBytes + bundled base-14 fonts), but WRITES files:
//
//   <out_dir>/<stem>/p1.png, p2.png, …   (1-based page, no zero-pad)
//
// Top-level out_dir and per-stem subdirs are created if missing. Overwrite
// semantics match other writers (existing PNGs are replaced). Side effects at
// scan time so EXPLAIN writes nothing. MaxThreads=1 (PopplerMutex already
// serializes raster work).
//
// Signature:
//   pdf_write_page_images(path_or_glob, out_dir
//                         [, password, dpi, first_page, last_page])
//   -> TABLE(file, page, out_path, width, height, bytes)
struct PdfWritePageImagesBindData : public TableFunctionData {
	string format = "png";
	vector<string> files;
	string out_dir;
	PdfOptions opt;
	int32_t dpi = 150;
};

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

// Join out_dir + relative path with a portable separator (no trailing slash
// on out_dir assumed; tolerate one if the caller passes it).
static string PdfWriteJoinPath(const string &dir, const string &leaf) {
#ifdef _WIN32
	const char sep = '\\';
#else
	const char sep = '/';
#endif
	if (dir.empty()) {
		return leaf;
	}
	char last = dir.back();
	if (last == '/' || last == '\\') {
		return dir + leaf;
	}
	return dir + sep + leaf;
}

// Output layout is out_dir/<stem>/p{N}.png. Two inputs that share a stem would
// silently overwrite each other. Compare stems case-insensitively so Windows
// (and case-insensitive macOS) cannot collide on Hello.pdf vs hello.pdf.
static void PdfWritePageImagesCheckStemCollisions(const vector<string> &files) {
	std::map<string, string> claimed;
	for (auto &path : files) {
		string stem = PdfOpsStem(path);
		PdfOpsCheckOutputStem("pdf_write_page_images", stem, path);
		string key = StringUtil::Lower(stem);
		auto it = claimed.find(key);
		if (it != claimed.end()) {
			throw InvalidInputException(
			    "pdf_write_page_images: output collision: inputs '%s' and '%s' both map to stem '%s'", it->second, path,
			    key);
		}
		claimed[key] = path;
	}
}

static void PdfWriteBytesToFile(const string &path, const string &bytes, const char *fn_name) {
	AtomicPdfOutput staged(path);
	std::ofstream of(staged.TempPath(), std::ios::binary | std::ios::trunc);
	if (!of) {
		throw IOException("%s: could not open '%s' for writing", fn_name, path);
	}
	of.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
	if (!of) {
		throw IOException("%s: short write to '%s'", fn_name, path);
	}
	of.close();
	if (!of)
		throw IOException("%s: failed closing '%s'", fn_name, path);
	staged.Commit();
}

static unique_ptr<FunctionData> PdfWritePageImagesBind(ClientContext &context, TableFunctionBindInput &input,
                                                       vector<LogicalType> &return_types, vector<Identifier> &names) {
	auto result = make_uniq<PdfWritePageImagesBindData>();
	const auto &src = input.inputs[0];
	if (src.type().id() == LogicalTypeId::LIST) {
		// LIST(VARCHAR) — multi-file constant list (same shape as pdf_merge inputs).
		for (auto &child : ListValue::GetChildren(src)) {
			if (child.IsNull()) {
				throw InvalidInputException("pdf_write_page_images: input list contains a NULL path");
			}
			auto resolved = ResolveFiles(context, StringValue::Get(child));
			result->files.insert(result->files.end(), resolved.begin(), resolved.end());
		}
		if (result->files.empty()) {
			throw InvalidInputException("pdf_write_page_images: input list is empty");
		}
	} else {
		result->files = ResolveFiles(context, StringValue::Get(src));
	}
	result->out_dir = StringValue::Get(input.inputs[1]);
	if (result->out_dir.empty()) {
		throw InvalidInputException("pdf_write_page_images: out_dir must not be empty");
	}
	ParseNamed(input.named_parameters, result->opt);
	PdfCheckOcrPaths(context, result->opt);
	for (auto &kv : input.named_parameters) {
		if (StringUtil::Lower(kv.first.GetIdentifierName()) == "dpi") {
			result->dpi = IntegerValue::Get(kv.second);
		}
	}
	for (auto &kv : input.named_parameters) {
		if (StringUtil::Lower(kv.first.GetIdentifierName()) == "format")
			result->format = StringUtil::Lower(StringValue::Get(kv.second));
	}
	if (result->format != "png" && result->format != "svg")
		throw BinderException("pdf_render: format must be png or svg");
	if (result->dpi < 1 || result->dpi > 2400) {
		throw InvalidInputException("pdf_write_page_images: dpi must be between 1 and 2400 (got %d)", result->dpi);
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

static void PdfWritePageImagesExecute(ClientContext &context, const PdfWritePageImagesBindData &bind,
                                      std::vector<PdfWritePageImagesRow> &rows) {
	PdfCheckAccess(context, bind.out_dir, FileType::FILE_TYPE_DIR);
	for (const auto &file : bind.files)
		PdfCheckAccess(context, file);
	auto fs = FileSystem::CreateLocal();
	// Ensure the top-level preview root exists (create, don't require the caller
	// to mkdir first — this is an export tree, not a surgical in-place write).
	if (!fs->DirectoryExists(bind.out_dir)) {
		try {
			fs->CreateDirectoriesRecursive(bind.out_dir);
		} catch (const std::exception &e) {
			throw IOException("pdf_write_page_images: could not create out_dir '%s': %s", bind.out_dir,
			                  string(e.what()));
		}
	}

	for (auto &path : bind.files) {
		string bytes;
		ReadAllBytes(context, path, bytes);
		auto doc = LoadDoc(bytes, bind.opt.password, path);
		int page_count = doc->pages();
		int first = bind.opt.first_page > 0 ? bind.opt.first_page : 1;
		int last = bind.opt.last_page < 0 ? page_count : MinValue<int>(bind.opt.last_page, page_count);
		if (first > page_count) {
			continue;
		}

		string stem = PdfOpsStem(path);
		string stem_dir = PdfWriteJoinPath(bind.out_dir, stem);
		if (!fs->DirectoryExists(stem_dir)) {
			try {
				fs->CreateDirectory(stem_dir);
			} catch (const std::exception &e) {
				throw IOException("pdf_write_page_images: could not create directory '%s': %s", stem_dir,
				                  string(e.what()));
			}
		}

		for (int p = first; p <= last; p++) {
			string png = RenderPageToPngBytes(*doc, p, bind.dpi, "pdf_write_page_images");
			string encoded = bind.format == "svg" ? PngToSvg(*doc, p, png) : png;
			string out_path = PdfWriteJoinPath(stem_dir, "p" + std::to_string(p) + "." + bind.format);
			PdfWriteBytesToFile(out_path, encoded, "pdf_render");

			PdfWritePageImagesRow row;
			row.file = path;
			row.page = p;
			row.out_path = out_path;
			row.bytes = static_cast<int64_t>(encoded.size());
			if (png.size() >= 24) {
				auto u32be = [](const char *b) -> int {
					return (static_cast<unsigned char>(b[0]) << 24) | (static_cast<unsigned char>(b[1]) << 16) |
					       (static_cast<unsigned char>(b[2]) << 8) | (static_cast<unsigned char>(b[3]));
				};
				row.width = u32be(png.data() + 16);
				row.height = u32be(png.data() + 20);
			}
			rows.push_back(std::move(row));
		}
	}
}

static void PdfWritePageImagesScan(ClientContext &context, TableFunctionInput &data_p, DataChunk &output) {
	auto &bind = data_p.bind_data->Cast<PdfWritePageImagesBindData>();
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

void RegisterRenderPages(PdfRegistry &registry) {
	TableFunction pdf_page_images("pdf_page_images", {LogicalType::VARCHAR}, PdfPageImagesScan, PdfPageImagesBind,
	                              PdfPageImagesInit);
	pdf_page_images.projection_pushdown = true;
	AddNamedParameter(pdf_page_images, "password", LogicalType::VARCHAR);
	AddNamedParameter(pdf_page_images, "dpi", LogicalType::INTEGER);
	AddNamedParameter(pdf_page_images, "first_page", LogicalType::INTEGER);
	AddNamedParameter(pdf_page_images, "last_page", LogicalType::INTEGER);
	AddNamedParameter(pdf_page_images, "format", LogicalType::VARCHAR);
	registry.render.Add("memory", NativePdfReader<PdfPageImagesBindData>(pdf_page_images));

	{
		vector<LogicalType> path_types;
		path_types.emplace_back(LogicalTypeId::VARCHAR);
		path_types.push_back(LogicalType::LIST(LogicalType(LogicalTypeId::VARCHAR)));
		for (auto &path_type : path_types) {
			TableFunction pdf_write_page_images("pdf_write_page_images",
			                                    {path_type, LogicalType(LogicalTypeId::VARCHAR)},
			                                    PdfWritePageImagesScan, PdfWritePageImagesBind, PdfWritePageImagesInit);
			AddNamedParameter(pdf_write_page_images, "password", LogicalType::VARCHAR);
			AddNamedParameter(pdf_write_page_images, "dpi", LogicalType::INTEGER);
			AddNamedParameter(pdf_write_page_images, "first_page", LogicalType::INTEGER);
			AddNamedParameter(pdf_write_page_images, "last_page", LogicalType::INTEGER);
			AddNamedParameter(pdf_write_page_images, "format", LogicalType::VARCHAR);
			registry.render.Add("write", std::move(pdf_write_page_images));
		}
	}
}

} // namespace pdf
} // namespace duckdb
