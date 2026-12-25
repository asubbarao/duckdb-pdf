// The pdf_objects kinds Poppler answers: outline, structure, attachments, pages, fonts, destinations.
#include "inspect_document.hpp"
#include "registry.hpp"

namespace duckdb {
namespace pdf {

static const char *OrientationName(poppler::page::orientation_enum o) {
	switch (o) {
	case poppler::page::landscape:
		return "landscape";
	case poppler::page::seascape:
		return "seascape";
	case poppler::page::upside_down:
		return "upside_down";
	case poppler::page::portrait:
	default:
		return "portrait";
	}
}

static int OrientationDegrees(poppler::page::orientation_enum o) {
	switch (o) {
	case poppler::page::landscape:
		return 90;
	case poppler::page::upside_down:
		return 180;
	case poppler::page::seascape:
		return 270;
	case poppler::page::portrait:
	default:
		return 0;
	}
}

static const char *FontTypeName(poppler::font_info::type_enum t) {
	switch (t) {
	case poppler::font_info::type1:
		return "type1";
	case poppler::font_info::type1c:
		return "type1c";
	case poppler::font_info::type1c_ot:
		return "type1c_ot";
	case poppler::font_info::type3:
		return "type3";
	case poppler::font_info::truetype:
		return "truetype";
	case poppler::font_info::truetype_ot:
		return "truetype_ot";
	case poppler::font_info::cid_type0:
		return "cid_type0";
	case poppler::font_info::cid_type0c:
		return "cid_type0c";
	case poppler::font_info::cid_type0c_ot:
		return "cid_type0c_ot";
	case poppler::font_info::cid_truetype:
		return "cid_truetype";
	case poppler::font_info::cid_truetype_ot:
		return "cid_truetype_ot";
	case poppler::font_info::unknown:
	default:
		return "unknown";
	}
}

static const char *DestinationTypeName(poppler::destination::type_enum t) {
	switch (t) {
	case poppler::destination::xyz:
		return "xyz";
	case poppler::destination::fit:
		return "fit";
	case poppler::destination::fit_h:
		return "fit_h";
	case poppler::destination::fit_v:
		return "fit_v";
	case poppler::destination::fit_r:
		return "fit_r";
	case poppler::destination::fit_b:
		return "fit_b";
	case poppler::destination::fit_b_h:
		return "fit_b_h";
	case poppler::destination::fit_b_v:
		return "fit_b_v";
	case poppler::destination::unknown:
	default:
		return "unknown";
	}
}

unique_ptr<FunctionData> PdfInspectBindCommon(ClientContext &context, TableFunctionBindInput &input) {
	auto result = make_uniq<PdfInspectBindData>();
	ParseNamed(input, result->opt);
	result->files = ResolveFiles(context, input);
	return std::move(result);
}

string DocumentText(const poppler::ustring &text) {
	static const uint16_t SPACING_ACCENTS[] = {0x02D8, 0x02C7, 0x02C6, 0x02D9, 0x02DD, 0x02DB, 0x02DA, 0x02DC};
	static const uint16_t HIGH[] = {0x2022, 0x2020, 0x2021, 0x2026, 0x2014, 0x2013, 0x0192, 0x2044,
	                                0x2039, 0x203A, 0x2212, 0x2030, 0x201E, 0x201C, 0x201D, 0x2018,
	                                0x2019, 0x201A, 0x2122, 0xFB01, 0xFB02, 0x0141, 0x0152, 0x0160,
	                                0x0178, 0x017D, 0x0131, 0x0142, 0x0153, 0x0161, 0x017E};
	auto decoded = text;
	for (auto &letter : decoded) {
		const auto code = static_cast<uint32_t>(letter);
		if (code >= 0x18 && code < 0x20) {
			letter = static_cast<poppler::ustring::value_type>(SPACING_ACCENTS[code - 0x18]);
		} else if (code >= 0x80 && code < 0x9F) {
			letter = static_cast<poppler::ustring::value_type>(HIGH[code - 0x80]);
		}
	}
	return UStringToUtf8(decoded);
}

// pdf_objects(kind := 'outline'): one row per bookmark, depth-first
struct PdfOutlineRow {
	int ord = 0;   // 1-based, depth-first document order
	int depth = 0; // 1 = top level
	int page = 0;  // 1-based physical page; zero is SQL NULL
	string title;
};

// Depth-first walk over the toc tree. poppler's root() is a synthetic node;
// its children are the visible top-level bookmarks (depth 1).
static void OutlineWalk(const poppler::toc_item *item, int depth, int &ord, std::vector<PdfOutlineRow> &rows) {
	for (auto child : item->children()) {
		PdfOutlineRow row;
		row.ord = ++ord;
		row.depth = depth;
		row.title = UStringToUtf8(child->title());
		rows.push_back(std::move(row));
		OutlineWalk(child, depth + 1, ord, rows);
	}
}

// pdf_objects(kind := 'structure'): one row per tagged structure element, depth-first
static unique_ptr<FunctionData> PdfStructureBind(ClientContext &context, TableFunctionBindInput &input,
                                                 vector<LogicalType> &return_types, vector<Identifier> &names) {
	return_types = {LogicalType::VARCHAR,
	                LogicalType::INTEGER,
	                LogicalType::INTEGER,
	                LogicalType::INTEGER,
	                LogicalType::VARCHAR,
	                LogicalType::VARCHAR,
	                LogicalType::INTEGER,
	                LogicalType::VARCHAR,
	                LogicalType::VARCHAR,
	                LogicalType::VARCHAR,
	                LogicalType::LIST(LogicalType::INTEGER)};
	names = {"file", "ord", "depth", "parent_ord", "tag", "role", "page", "alt", "actual_text", "lang", "mcids"};
	return PdfInspectBindCommon(context, input);
}

static std::vector<pdf_qpdf::StructureElement> ReadStructureRows(ClientContext &context, const string &path,
                                                                 const PdfOptions &opt) {
	auto rows = ReadQpdfRows<pdf_qpdf::StructureElement, pdf_qpdf::ReadStructure>(context, path, opt);
	rows.erase(std::remove_if(rows.begin(), rows.end(),
	                          [&](const pdf_qpdf::StructureElement &row) {
		                          return row.page > 0 &&
		                                 (row.page < opt.first_page || (opt.last_page > 0 && row.page > opt.last_page));
	                          }),
	           rows.end());
	return rows;
}

static void WriteStructureRow(DataChunk &output, idx_t i, const string &path, const pdf_qpdf::StructureElement &row) {
	OutString(output.data[0], i, path);
	OutInt32(output.data[1], i, row.ord);
	OutInt32(output.data[2], i, row.depth);
	if (row.parent_ord > 0) {
		OutInt32(output.data[3], i, row.parent_ord);
	} else {
		OutInt32Null(output.data[3], i);
	}
	OutString(output.data[4], i, row.tag);
	OutString(output.data[5], i, row.role);
	if (row.page > 0) {
		OutInt32(output.data[6], i, row.page);
	} else {
		OutInt32Null(output.data[6], i);
	}
	if (row.has_alt) {
		OutString(output.data[7], i, row.alt);
	} else {
		OutStringNull(output.data[7], i);
	}
	if (row.has_actual_text) {
		OutString(output.data[8], i, row.actual_text);
	} else {
		OutStringNull(output.data[8], i);
	}
	if (row.has_lang) {
		OutString(output.data[9], i, row.lang);
	} else {
		OutStringNull(output.data[9], i);
	}
	vector<Value> mcids;
	for (auto mcid : row.mcids) {
		mcids.emplace_back(Value::INTEGER(mcid));
	}
	output.SetValue(10, i, Value::LIST(LogicalType::INTEGER, std::move(mcids)));
}

static unique_ptr<FunctionData> PdfOutlineBind(ClientContext &context, TableFunctionBindInput &input,
                                               vector<LogicalType> &return_types, vector<Identifier> &names) {
	return_types = {LogicalType::VARCHAR, LogicalType::INTEGER, LogicalType::INTEGER, LogicalType::VARCHAR,
	                LogicalType::INTEGER};
	names = {"file", "ord", "depth", "title", "page"};
	return PdfInspectBindCommon(context, input);
}

static std::vector<PdfOutlineRow> ReadOutlineRows(ClientContext &context, const string &path, const PdfOptions &opt) {
	PopplerDocGuard poppler_guard;
	FileBytes storage;
	const auto &bytes = BorrowAllBytes(context, path, storage);
	auto doc = LoadDoc(opt.function, bytes, opt.password, path);
	std::vector<PdfOutlineRow> rows;
	unique_ptr<poppler::toc> toc(doc->create_toc());
	if (toc && toc->root()) {
		int ord = 0;
		OutlineWalk(toc->root(), 1, ord, rows);
	}
	try {
		auto pages = pdf_qpdf::ReadOutlinePages(bytes, opt.password);
		if (pages.size() == rows.size()) {
			for (idx_t i = 0; i < rows.size(); i++) {
				rows[i].page = pages[i];
			}
		}
	} catch (const std::exception &) {
		// Poppler remains authoritative for rows; an unresolved qpdf pass means NULL pages.
	}
	return rows;
}

static void WriteOutlineRow(DataChunk &output, idx_t i, const string &path, const PdfOutlineRow &row) {
	OutString(output.data[0], i, path);
	OutInt32(output.data[1], i, row.ord);
	OutInt32(output.data[2], i, row.depth);
	OutString(output.data[3], i, row.title);
	if (row.page > 0) {
		OutInt32(output.data[4], i, row.page);
	} else {
		OutInt32Null(output.data[4], i);
	}
}

// pdf_objects(kind := 'attachments'): one row per embedded file
struct PdfAttachmentsState : public GlobalTableFunctionState {
	vector<column_t> column_ids;
	FileBytes storage;
	PdfDocument doc;
	std::vector<poppler::embedded_file *> attachments; // of `doc`, which owns them
	idx_t next = 0;
	idx_t MaxThreads() const override {
		return 1;
	}
};

// Older versions of Poppler have only name(), which ends at the first zero byte of a UTF-16 name.
template <class ATTACHMENT>
static auto AttachmentName(const ATTACHMENT &file, int) -> decltype(DocumentText(file.unicodeName())) {
	return DocumentText(file.unicodeName());
}

template <class ATTACHMENT>
static string AttachmentName(const ATTACHMENT &file, long) {
	return file.name();
}

static unique_ptr<FunctionData> PdfAttachmentsBind(ClientContext &context, TableFunctionBindInput &input,
                                                   vector<LogicalType> &return_types, vector<Identifier> &names) {
	return_types = {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR,
	                LogicalType::BIGINT,  LogicalType::VARCHAR, LogicalType::BLOB};
	names = {"file", "name", "description", "size", "mime_type", "data"};
	return PdfInspectBindCommon(context, input);
}

static unique_ptr<GlobalTableFunctionState> PdfAttachmentsInit(ClientContext &context, TableFunctionInitInput &input) {
	PopplerDocGuard poppler_guard;
	auto &bind = input.bind_data->Cast<PdfInspectBindData>();
	auto state = make_uniq<PdfAttachmentsState>();
	const auto &path = bind.files[0];
	state->doc = LoadDoc(bind.opt.function, BorrowAllBytes(context, path, state->storage), bind.opt.password, path);
	state->attachments = state->doc->embedded_files();
	state->column_ids = input.column_ids;
	return std::move(state);
}

static void PdfAttachmentsScan(ClientContext &context, TableFunctionInput &data_p, DataChunk &output) {
	PopplerDocGuard poppler_guard;
	auto &bind = data_p.bind_data->Cast<PdfInspectBindData>();
	auto &st = data_p.global_state->Cast<PdfAttachmentsState>();
	// Attachments can be large, so a chunk ends early once it holds a few megabytes of them.
	const idx_t max_bytes = 4 * 1024 * 1024;
	idx_t bytes = 0;
	idx_t count = 0;
	while (count < STANDARD_VECTOR_SIZE && bytes < max_bytes && st.next < st.attachments.size()) {
		context.BlockingInterruptCheck();
		auto *attachment = st.attachments[st.next++];
		if (!attachment || !attachment->is_valid()) {
			continue;
		}
		for (idx_t col = 0; col < st.column_ids.size(); col++) {
			auto &out = output.data[col];
			switch (st.column_ids[col]) {
			case 0:
				OutString(out, count, bind.files[0]);
				break;
			case 1:
				OutStringOrNull(out, count, AttachmentName(*attachment, 0));
				break;
			case 2:
				OutStringOrNull(out, count, DocumentText(attachment->description()));
				break;
			case 3:
				// poppler reports an unknown size as -1
				if (attachment->size() < 0) {
					OutInt64Null(out, count);
				} else {
					OutInt64(out, count, attachment->size());
				}
				break;
			case 4:
				OutStringOrNull(out, count, attachment->mime_type());
				break;
			case 5: {
				const auto data = attachment->data();
				FlatVector::GetDataMutable<string_t>(out)[count] =
				    StringVector::AddStringOrBlob(out, data.data(), data.size());
				bytes += data.size();
				break;
			}
			}
		}
		count++;
	}
	output.SetChildCardinality(count);
}

// pdf_objects(kind := 'pages'): one row per page
struct PdfPagesInfoRow {
	int page = 0;
	int page_count = 0;
	double width = 0, height = 0;
	double media_w = 0, media_h = 0;
	double crop_w = 0, crop_h = 0;
	int rotation = 0;
	string orientation;
	string label;
	double duration = -1;
};

static unique_ptr<FunctionData> PdfPagesInfoBind(ClientContext &context, TableFunctionBindInput &input,
                                                 vector<LogicalType> &return_types, vector<Identifier> &names) {
	return_types = {LogicalType::VARCHAR, LogicalType::INTEGER, LogicalType::INTEGER, LogicalType::DOUBLE,
	                LogicalType::DOUBLE,  LogicalType::DOUBLE,  LogicalType::DOUBLE,  LogicalType::DOUBLE,
	                LogicalType::DOUBLE,  LogicalType::INTEGER, LogicalType::VARCHAR, LogicalType::VARCHAR,
	                LogicalType::DOUBLE};
	names = {"file",       "page",        "page_count", "width",       "height", "media_width", "media_height",
	         "crop_width", "crop_height", "rotation",   "orientation", "label",  "duration"};
	return PdfInspectBindCommon(context, input);
}

static std::vector<PdfPagesInfoRow> ReadPagesInfoRows(ClientContext &context, const string &path,
                                                      const PdfOptions &opt) {
	PopplerDocGuard poppler_guard;
	FileBytes storage;
	const auto &bytes = BorrowAllBytes(context, path, storage);
	std::vector<PdfPagesInfoRow> rows;
	auto doc = LoadDoc(opt.function, bytes, opt.password, path);
	const int page_count = doc->pages();
	const bool has_page_labels = doc.HasPageLabels();
	for (int i = 0; i < page_count; i++) {
		auto page = doc.Page(i);
		if (!page) {
			continue;
		}
		PdfPagesInfoRow row;
		row.page = i + 1;
		row.page_count = page_count;
		auto crop = page->page_rect(poppler::crop_box);
		auto media = page->page_rect(poppler::media_box);
		row.width = crop.width();
		row.height = crop.height();
		row.crop_w = crop.width();
		row.crop_h = crop.height();
		row.media_w = media.width();
		row.media_h = media.height();
		auto ori = page->orientation();
		row.orientation = OrientationName(ori);
		row.rotation = OrientationDegrees(ori);
		if (has_page_labels) {
			row.label = UStringToUtf8(page->label());
		}
		row.duration = page->duration();
		rows.push_back(std::move(row));
	}
	return rows;
}

static void WritePagesInfoRow(DataChunk &output, idx_t i, const string &path, const PdfPagesInfoRow &row) {
	OutString(output.data[0], i, path);
	OutInt32(output.data[1], i, row.page);
	OutInt32(output.data[2], i, row.page_count);
	OutDouble(output.data[3], i, row.width);
	OutDouble(output.data[4], i, row.height);
	OutDouble(output.data[5], i, row.media_w);
	OutDouble(output.data[6], i, row.media_h);
	OutDouble(output.data[7], i, row.crop_w);
	OutDouble(output.data[8], i, row.crop_h);
	OutInt32(output.data[9], i, row.rotation);
	OutString(output.data[10], i, row.orientation);
	OutStringOrNull(output.data[11], i, row.label);
	if (row.duration < 0) {
		OutDoubleNull(output.data[12], i);
	} else {
		OutDouble(output.data[12], i, row.duration);
	}
}

// pdf_objects(kind := 'fonts'): one row per font
struct PdfFontRow {
	int page = 0; // 1-based
	string name;
	string type;
	bool embedded = false;
	bool subset = false;
	string file;
};

static unique_ptr<FunctionData> PdfFontsBind(ClientContext &context, TableFunctionBindInput &input,
                                             vector<LogicalType> &return_types, vector<Identifier> &names) {
	return_types = {LogicalType::VARCHAR, LogicalType::INTEGER, LogicalType::VARCHAR, LogicalType::VARCHAR,
	                LogicalType::BOOLEAN, LogicalType::BOOLEAN, LogicalType::VARCHAR};
	names = {"file", "page", "name", "type", "embedded", "subset", "font_file"};
	return PdfInspectBindCommon(context, input);
}

static std::vector<PdfFontRow> ReadFontsRows(ClientContext &context, const string &path, const PdfOptions &opt) {
	PopplerDocGuard poppler_guard;
	FileBytes storage;
	const auto &bytes = BorrowAllBytes(context, path, storage);
	std::vector<PdfFontRow> rows;
	auto doc = LoadDoc(opt.function, bytes, opt.password, path);
	// The iterator returns each font with the first page that uses it.
	unique_ptr<poppler::font_iterator> it(doc->create_font_iterator(0));
	while (it->has_next()) {
		pdf_interrupt::Check();
		const int page = it->current_page() + 1;
		for (auto &font : it->next()) {
			PdfFontRow row;
			row.page = page;
			row.name = font.name();
			row.type = FontTypeName(font.type());
			row.embedded = font.is_embedded();
			row.subset = font.is_subset();
			row.file = font.file();
			rows.push_back(std::move(row));
		}
	}
	return rows;
}

static void WriteFontsRow(DataChunk &output, idx_t i, const string &path, const PdfFontRow &row) {
	OutString(output.data[0], i, path);
	OutInt32(output.data[1], i, row.page);
	OutStringOrNull(output.data[2], i, row.name);
	OutString(output.data[3], i, row.type);
	OutBool(output.data[4], i, row.embedded);
	OutBool(output.data[5], i, row.subset);
	OutStringOrNull(output.data[6], i, row.file);
}

// pdf_objects(kind := 'destinations'): one row per named destination
struct PdfDestRow {
	string name;
	string type;
	int page = 0;
	double left = 0, bottom = 0, right = 0, top = 0, zoom = 0;
	bool change_left = false, change_top = false, change_zoom = false;
};

static unique_ptr<FunctionData> PdfDestinationsBind(ClientContext &context, TableFunctionBindInput &input,
                                                    vector<LogicalType> &return_types, vector<Identifier> &names) {
	return_types = {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::INTEGER,
	                LogicalType::DOUBLE,  LogicalType::DOUBLE,  LogicalType::DOUBLE,  LogicalType::DOUBLE,
	                LogicalType::DOUBLE,  LogicalType::BOOLEAN, LogicalType::BOOLEAN, LogicalType::BOOLEAN};
	names = {"file",  "name", "type", "page",        "left",       "bottom",
	         "right", "top",  "zoom", "change_left", "change_top", "change_zoom"};
	return PdfInspectBindCommon(context, input);
}

static std::vector<PdfDestRow> ReadDestinationsRows(ClientContext &context, const string &path, const PdfOptions &opt) {
	PopplerDocGuard poppler_guard;
	FileBytes storage;
	const auto &bytes = BorrowAllBytes(context, path, storage);
	std::vector<PdfDestRow> rows;
	auto doc = LoadDoc(opt.function, bytes, opt.password, path);
	// create_destination_map returns by value; destinations are movable.
	auto dest_map = doc->create_destination_map();
	for (auto &kv : dest_map) {
		PdfDestRow row;
		row.name = kv.first;
		auto &d = kv.second;
		row.type = DestinationTypeName(d.type());
		row.page = d.page_number();
		row.left = d.left();
		row.bottom = d.bottom();
		row.right = d.right();
		row.top = d.top();
		row.zoom = d.zoom();
		row.change_left = d.is_change_left();
		row.change_top = d.is_change_top();
		row.change_zoom = d.is_change_zoom();
		rows.push_back(std::move(row));
	}
	return rows;
}

static void WriteDestinationsRow(DataChunk &output, idx_t i, const string &path, const PdfDestRow &row) {
	OutString(output.data[0], i, path);
	OutString(output.data[1], i, row.name);
	OutString(output.data[2], i, row.type);
	OutInt32(output.data[3], i, row.page);
	OutDouble(output.data[4], i, row.left);
	OutDouble(output.data[5], i, row.bottom);
	OutDouble(output.data[6], i, row.right);
	OutDouble(output.data[7], i, row.top);
	OutDouble(output.data[8], i, row.zoom);
	OutBool(output.data[9], i, row.change_left);
	OutBool(output.data[10], i, row.change_top);
	OutBool(output.data[11], i, row.change_zoom);
}

void RegisterInspectDocument(PdfRegistry &registry) {
	registry.objects.AddReader(
	    "outline", PdfRowsReader<PdfOutlineRow, ReadOutlineRows, WriteOutlineRow>("pdf_outline", PdfOutlineBind));
	registry.objects.AddReader("structure",
	                           PdfRowsReader<pdf_qpdf::StructureElement, ReadStructureRows, WriteStructureRow>(
	                               "pdf_structure", PdfStructureBind, {"first_page", "last_page"}));
	TableFunction pdf_attachments("pdf_attachments", {LogicalType::VARCHAR}, PdfAttachmentsScan, PdfAttachmentsBind,
	                              PdfAttachmentsInit);
	pdf_attachments.projection_pushdown = true;
	AddNamedParameter(pdf_attachments, "password", LogicalType::VARCHAR);
	AddNamedParameter(pdf_attachments, "ignore_errors", LogicalType::BOOLEAN);
	registry.objects.AddReader("attachments", NativePdfReader<PdfInspectBindData>(std::move(pdf_attachments)));
	registry.objects.AddReader("pages", PdfRowsReader<PdfPagesInfoRow, ReadPagesInfoRows, WritePagesInfoRow>(
	                                        "pdf_pages_info", PdfPagesInfoBind));
	registry.objects.AddReader("fonts",
	                           PdfRowsReader<PdfFontRow, ReadFontsRows, WriteFontsRow>("pdf_fonts", PdfFontsBind));
	registry.objects.AddReader("destinations", PdfRowsReader<PdfDestRow, ReadDestinationsRows, WriteDestinationsRow>(
	                                               "pdf_destinations", PdfDestinationsBind));
}

} // namespace pdf
} // namespace duckdb
