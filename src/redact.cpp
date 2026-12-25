// pdf_redact and pdf_redact_lateral
#include "pdf_input.hpp"
#include "pdf_options.hpp"
#include "pdf_output.hpp"
#include "redact_text.hpp"
#include "registry.hpp"

namespace duckdb {
namespace pdf {

//===--------------------------------------------------------------------===//
// pdf_redact(input, output, redactions[, dpi := 200, password := '...', method := 'image'])
//   -> TABLE(page INTEGER, redacted BOOLEAN, boxes_applied INTEGER, method VARCHAR)
//
// The redacted text is removed, not merely hidden behind a drawn rectangle.
// `redactions` is a LIST(STRUCT(page INTEGER, x DOUBLE, y DOUBLE, w DOUBLE,
// h DOUBLE)) in PDF POINTS with the ORIGIN at the page's BOTTOM-LEFT (standard
// PDF user space): (x, y) is the lower-left corner of the box, w/h its
// width/height. `page` is 1-based.
//
// method := 'image' re-renders every page with a box to an RGB raster (poppler,
// the same renderer read_pdf/pdf_render use), paints the boxes solid black in it,
// and rebuilds the page (qpdf side) as that picture. NO text of such a page is
// extractable afterwards.
//
// method := 'text' takes the glyphs under the boxes out of the page's content and
// leaves the rest of the page as it is. The written page is read back: if a glyph is
// still under a box, or another one moved, or if anything but text is under a box, the
// page becomes a picture after all. The `method` column says what was done.
//
// Pages with no boxes are copied through and keep their live text.
//
// Two separately-named entry points (read_lines / read_lines_lateral pattern):
//   - pdf_redact          classic table function; bind-time constant args;
//                         named parameters dpi/password work.
//   - pdf_redact_lateral  pure in-out table function; column-ref args only;
//                         no named parameters (dpi=200, password='').
//
// Side effects (rendering + file write) happen at execute/scan time, not bind,
// so a bare EXPLAIN writes nothing.
//===--------------------------------------------------------------------===//
struct RedactBox {
	int page = 0; // 1-based
	double x = 0, y = 0, w = 0, h = 0;
};

struct PdfRedactBindData : public TableFunctionData {
	string input;
	string output;
	string password;
	int32_t dpi = 200;
	pdf_qpdf::RedactMethod method = pdf_qpdf::RedactMethod::IMAGE;
	vector<RedactBox> boxes;
};

struct PdfRedactState : public GlobalTableFunctionState {
	bool executed = false;
	idx_t emit_idx = 0;
	std::vector<std::vector<Value>> rows;
	idx_t MaxThreads() const override {
		return 1;
	}
};

struct PdfRedactLateralBindData : public TableFunctionData {
	// The arguments are constants instead of columns. DuckDB then offers the same input row
	// again until a call returns no rows.
	bool constant_input = false;
};

// Per-thread local state for pdf_redact_lateral (NOT global state).
struct PdfRedactLateralState : public LocalTableFunctionState {
	bool finished = false;
	idx_t current_row = 0;
	bool row_active = false;
	idx_t emit_idx = 0;
	std::vector<std::vector<Value>> page_rows;
};

// Read a STRUCT field by (case-insensitive) name; throws if absent.
static const Value &RedactStructField(const vector<string> &field_names, const vector<Value> &field_vals,
                                      const char *name) {
	for (idx_t i = 0; i < field_names.size(); i++) {
		if (StringUtil::Lower(field_names[i]) == name) {
			if (field_vals[i].IsNull()) {
				throw InvalidInputException("pdf_redact: redaction field '%s' must not be NULL", name);
			}
			return field_vals[i];
		}
	}
	throw InvalidInputException("pdf_redact: redaction struct is missing required field '%s' "
	                            "(expected STRUCT(page INTEGER, x DOUBLE, y DOUBLE, w DOUBLE, h DOUBLE))",
	                            name);
}

static vector<RedactBox> ParseRedactBoxes(const Value &list_val) {
	vector<RedactBox> boxes;
	if (list_val.IsNull()) {
		return boxes;
	}
	auto &child_type = ListType::GetChildType(list_val.type());
	if (child_type.id() != LogicalTypeId::STRUCT) {
		throw InvalidInputException("pdf_redact: `redactions` must be a LIST of "
		                            "STRUCT(page INTEGER, x DOUBLE, y DOUBLE, w DOUBLE, h DOUBLE)");
	}
	auto &struct_children = StructType::GetChildTypes(child_type);
	vector<string> field_names;
	for (auto &kv : struct_children) {
		field_names.push_back(kv.first.GetIdentifierName());
	}
	for (auto &el : ListValue::GetChildren(list_val)) {
		if (el.IsNull()) {
			throw InvalidInputException("pdf_redact: `redactions` list contains a NULL entry");
		}
		auto &field_vals = StructValue::GetChildren(el);
		RedactBox box;
		box.page =
		    IntegerValue::Get(RedactStructField(field_names, field_vals, "page").DefaultCastAs(LogicalType::INTEGER));
		box.x = DoubleValue::Get(RedactStructField(field_names, field_vals, "x").DefaultCastAs(LogicalType::DOUBLE));
		box.y = DoubleValue::Get(RedactStructField(field_names, field_vals, "y").DefaultCastAs(LogicalType::DOUBLE));
		box.w = DoubleValue::Get(RedactStructField(field_names, field_vals, "w").DefaultCastAs(LogicalType::DOUBLE));
		box.h = DoubleValue::Get(RedactStructField(field_names, field_vals, "h").DefaultCastAs(LogicalType::DOUBLE));
		if (box.page < 1) {
			throw InvalidInputException("pdf_redact: redaction page must be >= 1 (got %d)", box.page);
		}
		// Zero/negative extent is never a true redaction (was accepted but left
		// secrets extractable). Reject so callers cannot think a w=0 box scrubbed text.
		if (!std::isfinite(box.x) || !std::isfinite(box.y) || !std::isfinite(box.w) || !std::isfinite(box.h) ||
		    !std::isfinite(box.x + box.w) || !std::isfinite(box.y + box.h)) {
			throw InvalidInputException("pdf_redact: redaction coordinates must be finite");
		}
		if (!(box.w > 0.0) || !(box.h > 0.0)) {
			throw InvalidInputException("pdf_redact: redaction box w and h must be > 0 (got w=%f h=%f on page %d)",
			                            box.w, box.h, box.page);
		}
		boxes.push_back(box);
	}
	return boxes;
}

static unique_ptr<FunctionData> PdfRedactBind(ClientContext &context, TableFunctionBindInput &input,
                                              vector<LogicalType> &return_types, vector<Identifier> &names) {
	CheckNoNullArguments(input);
	auto result = make_uniq<PdfRedactBindData>();
	result->input = StringValue::Get(input.inputs[0]);
	result->output = StringValue::Get(input.inputs[1]);
	result->boxes = ParseRedactBoxes(input.inputs[2]);

	for (auto &kv : input.named_parameters) {
		auto key = StringUtil::Lower(kv.first.GetIdentifierName());
		if (key == "dpi") {
			result->dpi = IntegerValue::Get(kv.second.DefaultCastAs(LogicalType::INTEGER));
		} else if (key == "password") {
			result->password = StringValue::Get(kv.second);
		} else if (key == "method") {
			const auto method = StringUtil::Lower(StringValue::Get(kv.second));
			if (method != "image" && method != "text") {
				throw InvalidInputException("pdf_redact: method must be 'image' or 'text' (got '%s')", method);
			}
			result->method = method == "text" ? pdf_qpdf::RedactMethod::TEXT : pdf_qpdf::RedactMethod::IMAGE;
		}
	}
	if (result->dpi < 1 || result->dpi > 2400) {
		throw InvalidInputException("pdf_redact: dpi must be between 1 and 2400 (got %d)", result->dpi);
	}

	return_types = {LogicalType::INTEGER, LogicalType::BOOLEAN, LogicalType::INTEGER, LogicalType::VARCHAR};
	names = {"page", "redacted", "boxes_applied", "method"};
	return std::move(result);
}

static unique_ptr<GlobalTableFunctionState> PdfRedactInit(ClientContext &, TableFunctionInitInput &) {
	return make_uniq<PdfRedactState>();
}

// Fail loudly when poppler cannot resolve display fonts during redaction
// rasterization. Callback + flag live in poppler_private_ops.cpp (C++17);
// base-14 registration in base14_font_data.cpp (C++17). See base14_fonts.hpp.

// Render one page to RGB and paint the given boxes black. `boxes` are in PDF
// points, origin bottom-left. Fills the RebuiltPage (top-down RGB, media dims).
static pdf_qpdf::RebuiltPage RenderRedactedPage(poppler::document &doc, int page_idx0, int dpi,
                                                const vector<const RedactBox *> &boxes,
                                                const pdf_qpdf::RedactGeometry &geom) {
	std::lock_guard<std::recursive_mutex> poppler_guard(PopplerMutex());
	// Register base-14 *before* first render; re-run once if poppler still
	// reports missing fonts (first document open can race globalParams).
	PreparePopplerForRendering();
	ResetPopplerMissingDisplayFont();

	unique_ptr<poppler::page> page(doc.create_page(page_idx0));
	if (!page) {
		throw IOException("pdf_redact: could not read page %d", page_idx0 + 1);
	}
	poppler::page_renderer renderer;
	renderer.set_render_hint(poppler::page_renderer::antialiasing, true);
	renderer.set_render_hint(poppler::page_renderer::text_antialiasing, true);
	poppler::image img = renderer.render_page(page.get(), dpi, dpi);
	if (PopplerMissingDisplayFont()) {
		// Retry once. Windows also refreshes the base-14 registration.
		PreparePopplerForRendering();
		ResetPopplerMissingDisplayFont();
		img = renderer.render_page(page.get(), dpi, dpi);
	}
	// Fail loudly only if still missing after retry — silent blank redacts are
	// worse. With bundled binary PFB base-14 this should not fire for
	// Helvetica/Times/Courier PDFs.
	if (PopplerMissingDisplayFont()) {
		throw IOException(
		    "pdf_redact: poppler could not find display fonts for this PDF's fonts — the rendered page would be "
		    "blank/corrupted. Bundled base-14 substitutes (Helvetica/Times/Courier/Symbol/ZapfDingbats) are already "
		    "registered; this PDF likely uses a non-standard font that is neither embedded nor substitutable. Install "
		    "fontconfig + a broader font package (e.g. fonts-liberation) or embed fonts in the source PDF and retry.");
	}
	if (!img.is_valid()) {
		throw IOException("pdf_redact: failed to render page %d", page_idx0 + 1);
	}

	const int W = img.width();
	const int H = img.height();
	const int bpr = img.bytes_per_row();
	const char *data = img.const_data();
	const poppler::image::format_enum fmt = img.format();

	pdf_qpdf::RebuiltPage out;
	out.redacted = true;
	out.width = W;
	out.height = H;
	out.media_w = W * 72.0 / dpi;
	out.media_h = H * 72.0 / dpi;
	out.rgb.resize(static_cast<size_t>(W) * static_cast<size_t>(H) * 3);

	for (int y = 0; y < H; y++) {
		const unsigned char *row = reinterpret_cast<const unsigned char *>(data) + static_cast<size_t>(y) * bpr;
		for (int x = 0; x < W; x++) {
			unsigned char r = 0, g = 0, b = 0;
			switch (fmt) {
			case poppler::image::format_argb32: {
				uint32_t px;
				std::memcpy(&px, row + static_cast<size_t>(x) * 4, sizeof(px));
				r = (px >> 16) & 0xFF;
				g = (px >> 8) & 0xFF;
				b = px & 0xFF;
				break;
			}
			case poppler::image::format_rgb24:
				r = row[x * 3 + 0];
				g = row[x * 3 + 1];
				b = row[x * 3 + 2];
				break;
			case poppler::image::format_bgr24:
				b = row[x * 3 + 0];
				g = row[x * 3 + 1];
				r = row[x * 3 + 2];
				break;
			case poppler::image::format_gray8:
				r = g = b = row[x];
				break;
			case poppler::image::format_mono:
				r = g = b = (row[x / 8] & (0x80 >> (x % 8))) ? 0xFF : 0x00;
				break;
			default:
				throw IOException("pdf_redact: unsupported render format for page %d", page_idx0 + 1);
			}
			size_t o = (static_cast<size_t>(y) * W + x) * 3;
			out.rgb[o + 0] = static_cast<char>(r);
			out.rgb[o + 1] = static_cast<char>(g);
			out.rgb[o + 2] = static_cast<char>(b);
		}
	}

	// Map PDF user-space corners through CropBox and page rotation into the
	// renderer's upright raster. Scaling by the actual raster dimensions also
	// accounts for DPI rounding and /UserUnit scaling.
	auto clamp_pixel = [](double v, int hi) {
		return std::max(0.0, std::min(static_cast<double>(hi), v));
	};
	const double cw = geom.x1 - geom.x0, ch = geom.y1 - geom.y0;
	auto project = [&](double x, double y) -> std::pair<double, double> {
		x -= geom.x0;
		y -= geom.y0;
		switch (geom.rotation) {
		case 90:
			return {y / ch * W, x / cw * H};
		case 180:
			return {(cw - x) / cw * W, y / ch * H};
		case 270:
			return {(ch - y) / ch * W, (cw - x) / cw * H};
		default:
			return {x / cw * W, (ch - y) / ch * H};
		}
	};
	for (const RedactBox *box : boxes) {
		double minx = W, maxx = 0, miny = H, maxy = 0;
		for (int xi = 0; xi < 2; ++xi)
			for (int yi = 0; yi < 2; ++yi) {
				auto pt = project(box->x + xi * box->w, box->y + yi * box->h);
				minx = std::min(minx, pt.first);
				maxx = std::max(maxx, pt.first);
				miny = std::min(miny, pt.second);
				maxy = std::max(maxy, pt.second);
			}
		int px0 = static_cast<int>(std::floor(clamp_pixel(minx, W)));
		int px1 = static_cast<int>(std::ceil(clamp_pixel(maxx, W)));
		int ry0 = static_cast<int>(std::floor(clamp_pixel(miny, H)));
		int ry1 = static_cast<int>(std::ceil(clamp_pixel(maxy, H)));
		if (px0 >= px1 || ry0 >= ry1)
			throw InvalidInputException("pdf_redact: box does not intersect page CropBox");
		for (int y = ry0; y < ry1; y++)
			for (int x = px0; x < px1; x++) {
				size_t o = (static_cast<size_t>(y) * W + x) * 3;
				out.rgb[o] = out.rgb[o + 1] = out.rgb[o + 2] = 0;
			}
	}

	return out;
}

// The boxes of one page.
struct PageBoxes {
	vector<const RedactBox *> boxes;
	std::vector<pdf_qpdf::RedactBar> bars; // the same, for the content of the page
};

static std::vector<pdf_page::PageDrawing> DrawingsOf(const string &pdf, const string &password,
                                                     const std::vector<int> &pages) {
	std::lock_guard<std::recursive_mutex> poppler_guard(PopplerMutex());
	return pdf_page::ReadPageDrawings(pdf, password, pages);
}

// Plans the pages with boxes as text redactions. A page this cannot do stays an image.
static std::map<int, TextRedaction> PlanTextRedactions(const string &pdf, const string &password,
                                                       const std::vector<PageBoxes> &pages,
                                                       const std::vector<pdf_qpdf::RedactGeometry> &geometry) {
	std::vector<int> wanted;
	for (idx_t p = 0; p < pages.size(); p++) {
		// A box beside the page is an error, which the image method reports.
		const auto &crop = geometry[p];
		const bool on_page =
		    std::all_of(pages[p].bars.begin(), pages[p].bars.end(), [&](const pdf_qpdf::RedactBar &bar) {
			    return bar.x < crop.x1 && bar.x + bar.w > crop.x0 && bar.y < crop.y1 && bar.y + bar.h > crop.y0;
		    });
		if (!pages[p].bars.empty() && on_page) {
			wanted.push_back(static_cast<int>(p));
		}
	}
	std::map<int, TextRedaction> plans;
	const auto drawings = DrawingsOf(pdf, password, wanted);
	for (idx_t i = 0; i < wanted.size(); i++) {
		auto plan = PlanTextRedaction(drawings[i], pages[wanted[i]].bars);
		if (plan.obstacle.empty()) {
			plans.emplace(wanted[i], std::move(plan));
		}
	}
	return plans;
}

// The planned pages that still show what they should not, or lost what they should show.
static std::vector<int> BrokenTextRedactions(ClientContext &context, const string &output_path,
                                             const std::map<int, TextRedaction> &plans,
                                             const std::vector<PageBoxes> &pages) {
	std::vector<int> planned;
	for (const auto &plan : plans) {
		planned.push_back(plan.first);
	}
	string written;
	ReadAllBytes(context, output_path, written);
	const auto drawings = DrawingsOf(written, "", planned);
	std::vector<int> broken;
	for (idx_t i = 0; i < planned.size(); i++) {
		if (!TextRedactionHolds(plans.at(planned[i]), drawings[i], pages[planned[i]].bars)) {
			broken.push_back(planned[i]);
		}
	}
	return broken;
}

// Shared redaction core used by both pdf_redact (constant-arg scan) and
// pdf_redact_lateral (per-row in-out). Appends one result row per output page.
static void PdfRedactExecuteFile(ClientContext &context, const string &input_path, const string &output_path,
                                 const string &password, int32_t dpi, pdf_qpdf::RedactMethod method,
                                 const vector<RedactBox> &boxes, std::vector<std::vector<Value>> &rows) {
	PdfCheckAccess(context, input_path);
	PdfCheckAccess(context, output_path);
	PdfOpsCheckInputExists("pdf_redact", input_path);
	PdfOpsCheckOutputDir("pdf_redact", PdfOpsParentDir(output_path));
	if (PdfSameFile(input_path, output_path)) {
		throw InvalidInputException("pdf_redact: output path must differ from input path '%s'", input_path);
	}

	string bytes;
	ReadAllBytes(context, input_path, bytes);
	auto doc = LoadDoc("pdf_redact", bytes, password, input_path);
	const int page_count = doc->pages();

	std::vector<PageBoxes> page_boxes(static_cast<size_t>(page_count));
	for (auto &box : boxes) {
		if (box.page > page_count) {
			throw InvalidInputException("pdf_redact: redaction page %d is out of range (document has %d page%s)",
			                            box.page, page_count, page_count == 1 ? "" : "s");
		}
		page_boxes[box.page - 1].boxes.push_back(&box);
		page_boxes[box.page - 1].bars.push_back({box.x, box.y, box.w, box.h});
	}

	std::vector<pdf_qpdf::RedactGeometry> geometry;
	try {
		geometry = pdf_qpdf::ReadRedactGeometry(input_path, password);
	} catch (const std::exception &e) {
		ThrowPdfError("pdf_redact", input_path, e);
	}
	if (geometry.size() != static_cast<size_t>(page_count))
		throw InvalidInputException(
		    "pdf_redact: '%s' is damaged and its pages cannot be told apart safely; repair it first "
		    "with pdf_rewrite(..., {mode: 'repair'})",
		    input_path);

	std::map<int, TextRedaction> plans;
	if (method == pdf_qpdf::RedactMethod::TEXT) {
		plans = PlanTextRedactions(bytes, password, page_boxes, geometry);
	}
	std::vector<pdf_qpdf::RebuiltPage> rebuilt(static_cast<size_t>(page_count));
	try {
		AtomicPdfOutput staged(output_path);
		// Each round turns the pages that failed as text into images, so it ends.
		for (bool is_done = false; !is_done;) {
			for (int p = 0; p < page_count; p++) {
				if (page_boxes[p].boxes.empty() || !rebuilt[p].rgb.empty()) {
					continue;
				}
				auto plan = plans.find(p);
				if (plan == plans.end()) {
					rebuilt[p] = RenderRedactedPage(*doc, p, dpi, page_boxes[p].boxes, geometry[p]);
				} else {
					rebuilt[p].redacted = true;
					rebuilt[p].method = pdf_qpdf::RedactMethod::TEXT;
					rebuilt[p].strings = plan->second.strings;
					rebuilt[p].bars = page_boxes[p].bars;
				}
			}
			const auto failures = pdf_qpdf::WriteRedactedPages(input_path, staged.TempPath(), rebuilt, password);
			for (const auto &failure : failures) {
				plans.erase(static_cast<int>(failure.page));
			}
			is_done = failures.empty();
			if (is_done) {
				for (const int page : BrokenTextRedactions(context, staged.TempPath(), plans, page_boxes)) {
					plans.erase(page);
					is_done = false;
				}
			}
		}
		staged.Commit();
	} catch (const std::exception &e) {
		ThrowPdfError("pdf_redact", input_path, e);
	}

	for (int p = 0; p < page_count; p++) {
		const auto &page = rebuilt[p];
		rows.push_back({Value::INTEGER(p + 1), Value::BOOLEAN(page.redacted),
		                Value::INTEGER(static_cast<int32_t>(page_boxes[p].boxes.size())),
		                page.redacted ? Value(page.method == pdf_qpdf::RedactMethod::TEXT ? "text" : "image")
		                              : Value(LogicalType::VARCHAR)});
	}
}

static void PdfRedactScan(ClientContext &context, TableFunctionInput &data_p, DataChunk &output) {
	auto &bind = data_p.bind_data->Cast<PdfRedactBindData>();
	auto &st = data_p.global_state->Cast<PdfRedactState>();
	if (!st.executed) {
		PdfRedactExecuteFile(context, bind.input, bind.output, bind.password, bind.dpi, bind.method, bind.boxes,
		                     st.rows);
		st.executed = true;
	}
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

// =============================================================================
// Lateral join version: pdf_redact_lateral
// Pure in-out table function (function=nullptr). Named parameters don't work
// with in_out functions — dpi defaults to 200, password to ''.
// =============================================================================

static unique_ptr<FunctionData> PdfRedactLateralBind(ClientContext &, TableFunctionBindInput &input,
                                                     vector<LogicalType> &return_types, vector<Identifier> &names) {
	return_types = {LogicalType::INTEGER, LogicalType::BOOLEAN, LogicalType::INTEGER, LogicalType::VARCHAR};
	names = {"page", "redacted", "boxes_applied", "method"};
	auto result = make_uniq<PdfRedactLateralBindData>();
	result->constant_input = !input.inputs.empty();
	return std::move(result);
}

static unique_ptr<LocalTableFunctionState> PdfRedactLateralLocalInit(ExecutionContext &, TableFunctionInitInput &,
                                                                     GlobalTableFunctionState *) {
	return make_uniq<PdfRedactLateralState>();
}

// OperatorResultType protocol (mirrors ReadTextLinesLateralInOut):
//   - input.size()==0 → empty chunk + FINISHED
//   - never return FINISHED while carrying output rows
//   - HAVE_MORE_OUTPUT while the active row still has page rows, or the input
//     chunk still has unprocessed rows
//   - NEED_MORE_INPUT (after resetting current_row) when the chunk is fully
//     consumed (may still carry output rows — FINISHED alone requires empty)
static OperatorResultType PdfRedactLateralInOut(ExecutionContext &context, TableFunctionInput &data_p, DataChunk &input,
                                                DataChunk &output) {
	auto &state = data_p.local_state->Cast<PdfRedactLateralState>();

	if (input.size() == 0 || state.finished) {
		output.SetChildCardinality(0);
		return OperatorResultType::FINISHED;
	}

	if (input.ColumnCount() < 3) {
		throw InvalidInputException("pdf_redact_lateral: expected 3 arguments (input, output, redactions), got %llu",
		                            (unsigned long long)input.ColumnCount());
	}

	idx_t out_count = 0;
	while (out_count < STANDARD_VECTOR_SIZE) {
		if (!state.row_active) {
			if (state.current_row >= input.size()) {
				break;
			}

			const Value path_v = input.GetValue(0, state.current_row);
			const Value out_v = input.GetValue(1, state.current_row);
			const Value boxes_v = input.GetValue(2, state.current_row);

			// Skip NULL input path or NULL boxes (like read_lines_lateral skips NULL paths).
			if (path_v.IsNull() || boxes_v.IsNull()) {
				state.current_row++;
				continue;
			}
			if (out_v.IsNull()) {
				throw InvalidInputException("pdf_redact_lateral: output path must not be NULL");
			}

			const string input_path = StringValue::Get(path_v);
			const string output_path = StringValue::Get(out_v);
			vector<RedactBox> boxes = ParseRedactBoxes(boxes_v);

			state.page_rows.clear();
			// Lateral: fixed defaults (dpi=200, password='').
			PdfRedactExecuteFile(context.client, input_path, output_path, /*password=*/"", /*dpi=*/200,
			                     pdf_qpdf::RedactMethod::IMAGE, boxes, state.page_rows);
			state.row_active = true;
			state.emit_idx = 0;
		}

		while (out_count < STANDARD_VECTOR_SIZE && state.emit_idx < state.page_rows.size()) {
			auto &row = state.page_rows[state.emit_idx];
			for (idx_t col = 0; col < row.size(); col++) {
				output.SetValue(col, out_count, row[col]);
			}
			state.emit_idx++;
			out_count++;
		}

		if (state.emit_idx >= state.page_rows.size()) {
			state.row_active = false;
			state.page_rows.clear();
			state.emit_idx = 0;
			state.current_row++;
			if (out_count == 0) {
				// Zero-page edge case: advance without returning empty mid-chunk.
				continue;
			}
		}

		// Exit if we filled the vector or have no more work that packs into
		// remaining slots without a re-enter.
		if (out_count >= STANDARD_VECTOR_SIZE || state.row_active || state.current_row >= input.size()) {
			break;
		}
	}

	output.SetChildCardinality(out_count);

	// More page rows from the active input row?
	if (state.row_active) {
		return OperatorResultType::HAVE_MORE_OUTPUT;
	}
	// More input rows in this chunk?
	if (state.current_row < input.size()) {
		return OperatorResultType::HAVE_MORE_OUTPUT;
	}

	// Chunk fully consumed. Reset for the next input chunk. Do NOT return
	// FINISHED here — that requires an empty output chunk.
	state.current_row = 0;
	state.finished = data_p.bind_data->Cast<PdfRedactLateralBindData>().constant_input;
	return OperatorResultType::NEED_MORE_INPUT;
}

void RegisterRedact(PdfRegistry &registry) {
	// pdf_redact: classic table function (bind-time constant args + named dpi/password).
	// pdf_redact_lateral: pure in-out for column-ref / dependent-join rows
	// (read_lines / read_lines_lateral two-name pattern). Side effects at
	// scan / in-out execute time.
	auto redact_struct = LogicalType::STRUCT({{"page", LogicalType::INTEGER},
	                                          {"x", LogicalType::DOUBLE},
	                                          {"y", LogicalType::DOUBLE},
	                                          {"w", LogicalType::DOUBLE},
	                                          {"h", LogicalType::DOUBLE}});
	TableFunction pdf_redact("pdf_redact",
	                         {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::LIST(redact_struct)},
	                         PdfRedactScan, PdfRedactBind, PdfRedactInit);
	AddNamedParameter(pdf_redact, "dpi", LogicalType::INTEGER);
	AddNamedParameter(pdf_redact, "password", LogicalType::VARCHAR);
	AddNamedParameter(pdf_redact, "method", LogicalType::VARCHAR);
	registry.RegisterFunction(pdf_redact);

	TableFunction pdf_redact_lateral("pdf_redact_lateral",
	                                 {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::LIST(redact_struct)},
	                                 nullptr, PdfRedactLateralBind, nullptr, PdfRedactLateralLocalInit);
	pdf_redact_lateral.in_out_function = PdfRedactLateralInOut;
	registry.RegisterFunction(pdf_redact_lateral);
}

} // namespace pdf
} // namespace duckdb
