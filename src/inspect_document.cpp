// pdf_info and the pdf_objects kinds Poppler answers: outline, structure, attachments, pages, fonts, destinations.
#include "inspect_document.hpp"
#include "native_reader.hpp"
#include "pdf_input.hpp"
#include "pdf_options.hpp"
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

static const char *PageModeName(poppler::document::page_mode_enum m) {
	switch (m) {
	case poppler::document::use_outlines:
		return "use_outlines";
	case poppler::document::use_thumbs:
		return "use_thumbs";
	case poppler::document::fullscreen:
		return "fullscreen";
	case poppler::document::use_oc:
		return "use_oc";
	case poppler::document::use_attach:
		return "use_attach";
	case poppler::document::use_none:
	default:
		return "use_none";
	}
}

static const char *PageLayoutName(poppler::document::page_layout_enum l) {
	switch (l) {
	case poppler::document::single_page:
		return "single_page";
	case poppler::document::one_column:
		return "one_column";
	case poppler::document::two_column_left:
		return "two_column_left";
	case poppler::document::two_column_right:
		return "two_column_right";
	case poppler::document::two_page_left:
		return "two_page_left";
	case poppler::document::two_page_right:
		return "two_page_right";
	case poppler::document::no_layout:
	default:
		return "no_layout";
	}
}

// poppler::document has both `enum class form_type` and a method form_type(),
// so the type name is hidden in this scope under C++11. Use the underlying int.
static const char *FormTypeName(int t) {
	// Values match poppler::document::form_type { none=0, acro=1, xfa=2 }.
	switch (t) {
	case 1:
		return "acro";
	case 2:
		return "xfa";
	case 0:
	default:
		return "none";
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
	result->files = ResolveFiles(context, input);
	ParseNamed(input, result->opt);
	PdfCheckOcrPaths(context, result->opt);
	return std::move(result);
}

// Empty/missing metadata strings surface as NULL, never as ''.
// Trim leading/trailing ASCII whitespace from an XMP-extracted value.
static string TrimXmpValue(const string &s) {
	size_t a = 0, b = s.size();
	while (a < b && isspace((unsigned char)s[a])) {
		a++;
	}
	while (b > a && isspace((unsigned char)s[b - 1])) {
		b--;
	}
	return s.substr(a, b - a);
}

// Detection-only scan of an XMP metadata packet for a pdfaid:<key> value.
// Handles both the attribute form (pdfaid:part="2") and the element form
// (<pdfaid:part>2</pdfaid:part>) that both occur in the wild. Returns the
// trimmed value, or an empty string when the key is absent. No validation and
// no XML library — a corrupt packet simply yields no match.
static string ExtractPdfaId(const string &xmp, const string &key) {
	const string needle = "pdfaid:" + key;
	size_t pos = 0;
	while ((pos = xmp.find(needle, pos)) != string::npos) {
		// Skip closing tags like </pdfaid:part>.
		if (pos > 0 && xmp[pos - 1] == '/') {
			pos += needle.size();
			continue;
		}
		size_t p = pos + needle.size();
		while (p < xmp.size() && isspace((unsigned char)xmp[p])) {
			p++;
		}
		if (p < xmp.size() && xmp[p] == '=') {
			// Attribute form: pdfaid:key="value" or pdfaid:key='value'.
			p++;
			while (p < xmp.size() && isspace((unsigned char)xmp[p])) {
				p++;
			}
			if (p < xmp.size() && (xmp[p] == '"' || xmp[p] == '\'')) {
				char quote = xmp[p++];
				size_t end = xmp.find(quote, p);
				if (end != string::npos) {
					return TrimXmpValue(xmp.substr(p, end - p));
				}
			}
		} else if (p < xmp.size() && xmp[p] == '>') {
			// Element form: <pdfaid:key>value</pdfaid:key>.
			p++;
			size_t end = xmp.find('<', p);
			if (end != string::npos) {
				return TrimXmpValue(xmp.substr(p, end - p));
			}
		}
		pos += needle.size();
	}
	return string();
}

struct PdfInfoState : public GlobalTableFunctionState {
	idx_t idx = 0;
	vector<column_t> column_ids;
	bool needs_geometry = false;
	bool needs_pdfa = false;
	bool needs_features = false;
	bool needs_ids = false;
	idx_t MaxThreads() const override {
		return 1;
	}
};

// Title, author and the like. Poppler reads those in PDFDocEncoding as Latin-1, where the codes of its quotes, dashes
// and further letters are control characters.
static string MetadataText(const poppler::ustring &text) {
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

static unique_ptr<FunctionData> PdfInfoBind(ClientContext &context, TableFunctionBindInput &input,
                                            vector<LogicalType> &return_types, vector<Identifier> &names) {
	return_types = {LogicalType::VARCHAR,   LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR,
	                LogicalType::VARCHAR,   LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::TIMESTAMP,
	                LogicalType::TIMESTAMP, LogicalType::INTEGER, LogicalType::BOOLEAN, LogicalType::BOOLEAN,
	                LogicalType::VARCHAR,   LogicalType::DOUBLE,  LogicalType::DOUBLE,  LogicalType::BIGINT,
	                LogicalType::INTEGER,   LogicalType::VARCHAR, LogicalType::BOOLEAN, LogicalType::BOOLEAN,
	                LogicalType::BOOLEAN,   LogicalType::BOOLEAN, LogicalType::BOOLEAN, LogicalType::BOOLEAN,
	                LogicalType::BOOLEAN,   LogicalType::BOOLEAN, LogicalType::BOOLEAN, LogicalType::BOOLEAN,
	                LogicalType::VARCHAR,   LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR,
	                LogicalType::VARCHAR};
	names = {"file",
	         "title",
	         "author",
	         "subject",
	         "keywords",
	         "creator",
	         "producer",
	         "creation_date",
	         "mod_date",
	         "page_count",
	         "is_encrypted",
	         "is_linearized",
	         "pdf_version",
	         "width",
	         "height",
	         "file_size",
	         "pdfa_part",
	         "pdfa_conformance",
	         "is_locked",
	         "perm_print",
	         "perm_print_high_resolution",
	         "perm_change",
	         "perm_copy",
	         "perm_add_notes",
	         "perm_fill_forms",
	         "perm_accessibility",
	         "perm_assemble",
	         "has_javascript",
	         "form_type",
	         "page_mode",
	         "page_layout",
	         "permanent_id",
	         "update_id"};
	return PdfInspectBindCommon(context, input);
}

static unique_ptr<GlobalTableFunctionState> PdfInfoInit(ClientContext &, TableFunctionInitInput &input) {
	auto state = make_uniq<PdfInfoState>();
	state->column_ids = input.column_ids;
	for (auto column : state->column_ids) {
		state->needs_geometry |= column == 13 || column == 14;
		state->needs_pdfa |= column == 16 || column == 17;
		state->needs_features |= column == 27 || column == 28;
		state->needs_ids |= column == 31 || column == 32;
	}
	return std::move(state);
}

static void PdfInfoScan(ClientContext &context, TableFunctionInput &data_p, DataChunk &output) {
	PopplerDocGuard poppler_guard;
	auto &bind = data_p.bind_data->Cast<PdfInspectBindData>();
	auto &st = data_p.global_state->Cast<PdfInfoState>();
	idx_t count = 0;
	while (count < STANDARD_VECTOR_SIZE && st.idx < bind.files.size()) {
		context.BlockingInterruptCheck();
		const auto &path = bind.files[st.idx++];
		string storage;
		PdfDocument doc;
		int64_t file_size = 0;
		try {
			const auto &bytes = BorrowAllBytes(context, path, storage);
			file_size = static_cast<int64_t>(bytes.size());
			doc = LoadDoc(bind.opt.function, bytes, bind.opt.password, path);
		} catch (const std::exception &) {
			context.BlockingInterruptCheck();
			if (!bind.opt.ignore_errors)
				throw;
			continue;
		}
		bool has_page_size = false, has_pdfa_part = false;
		double page_width = 0, page_height = 0;
		int32_t pdfa_part = 0;
		string pdfa_conformance;
		if (st.needs_geometry) {
			auto page = doc.Page(0);
			if (page) {
				auto rect = page->page_rect(poppler::media_box);
				page_width = rect.width();
				page_height = rect.height();
				has_page_size = true;
			}
		}
		if (st.needs_pdfa) {
			auto xmp = UStringToUtf8(doc->metadata());
			auto part_str = ExtractPdfaId(xmp, "part");
			if (!part_str.empty()) {
				try {
					size_t consumed = 0;
					pdfa_part = std::stoi(part_str, &consumed);
					has_pdfa_part = consumed == part_str.size();
				} catch (const std::exception &) {
					// Invalid identification metadata stays NULL.
				}
			}
			pdfa_conformance = ExtractPdfaId(xmp, "conformance");
		}
		std::string permanent_id, update_id;
		if (st.needs_ids)
			doc->get_pdf_id(&permanent_id, &update_id);
		bool has_features = true, javascript = false;
		int form_type = 0;
		if (st.needs_features) {
#if POPPLER_VERSION_MAJOR >= 25
			javascript = doc->has_javascript();
			form_type = static_cast<int>(doc->form_type());
#else
			has_features = PopplerLegacyDocumentFeatures(bytes, bind.opt.password, javascript, form_type);
#endif
		}
		static const char *metadata_keys[] = {"Title", "Author", "Subject", "Keywords", "Creator", "Producer"};
		static const poppler::permission_enum permissions[] = {
		    poppler::perm_print,         poppler::perm_print_high_resolution,
		    poppler::perm_change,        poppler::perm_copy,
		    poppler::perm_add_notes,     poppler::perm_fill_forms,
		    poppler::perm_accessibility, poppler::perm_assemble};
		for (idx_t col = 0; col < st.column_ids.size(); ++col) {
			auto &out = output.data[col];
			auto id = st.column_ids[col];
			if (id >= 1 && id <= 6) {
				OutStringOrNull(out, count, MetadataText(doc->info_key(metadata_keys[id - 1])));
				continue;
			}
			if (id >= 19 && id <= 26) {
				OutBool(out, count, doc->has_permission(permissions[id - 19]));
				continue;
			}
			switch (id) {
			case 0:
				OutString(out, count, path);
				break;
			case 7:
				OutDateOrNull(out, count, doc->info_date_t("CreationDate"));
				break;
			case 8:
				OutDateOrNull(out, count, doc->info_date_t("ModDate"));
				break;
			case 9:
				OutInt32(out, count, doc->pages());
				break;
			case 10:
				OutBool(out, count, doc->is_encrypted());
				break;
			case 11:
				OutBool(out, count, doc->is_linearized());
				break;
			case 12: {
				int major = 0, minor = 0;
				doc->get_pdf_version(&major, &minor);
				OutString(out, count, to_string(major) + "." + to_string(minor));
				break;
			}
			case 13:
			case 14:
				if (has_page_size)
					OutDouble(out, count, id == 13 ? page_width : page_height);
				else
					OutDoubleNull(out, count);
				break;
			case 15:
				OutInt64(out, count, file_size);
				break;
			case 16:
				if (has_pdfa_part)
					OutInt32(out, count, pdfa_part);
				else
					OutInt32Null(out, count);
				break;
			case 17:
				OutStringOrNull(out, count, pdfa_conformance);
				break;
			case 18:
				OutBool(out, count, doc->is_locked());
				break;
			case 27:
				if (has_features)
					OutBool(out, count, javascript);
				else
					FlatVector::SetNull(out, count, true);
				break;
			case 28:
				if (has_features)
					OutString(out, count, FormTypeName(form_type));
				else
					OutStringNull(out, count);
				break;
			case 29:
				OutString(out, count, PageModeName(doc->page_mode()));
				break;
			case 30:
				OutString(out, count, PageLayoutName(doc->page_layout()));
				break;
			case 31:
				OutStringOrNull(out, count, permanent_id);
				break;
			case 32:
				OutStringOrNull(out, count, update_id);
				break;
			default:
				out.SetValue(count, Value::BIGINT(st.idx - 1));
				break;
			}
		}
		++count;
	}
	output.SetChildCardinality(count);
}

//===--------------------------------------------------------------------===//
// pdf_objects(kind := 'outline')  -> one row per bookmark (depth-first document order)
//===--------------------------------------------------------------------===//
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

struct PdfOutlineState : public GlobalTableFunctionState {
	idx_t file_idx = 0;
	idx_t row_idx = 0;
	string current_file;
	std::vector<PdfOutlineRow> rows; // materialized per file; doc is not kept
	idx_t MaxThreads() const override {
		return 1;
	}
};

//===--------------------------------------------------------------------===//
// pdf_objects(kind := 'structure') -> one row per tagged structure element (depth-first)
//===--------------------------------------------------------------------===//
struct PdfStructureState : public GlobalTableFunctionState {
	idx_t file_idx = 0;
	idx_t row_idx = 0;
	string current_file;
	std::vector<pdf_qpdf::StructureElement> rows;
	idx_t MaxThreads() const override {
		return 1;
	}
};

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

static unique_ptr<GlobalTableFunctionState> PdfStructureInit(ClientContext &, TableFunctionInitInput &) {
	return make_uniq<PdfStructureState>();
}

static void PdfStructureScan(ClientContext &context, TableFunctionInput &data_p, DataChunk &output) {
	PopplerDocGuard poppler_guard;
	auto &bind = data_p.bind_data->Cast<PdfInspectBindData>();
	auto &st = data_p.global_state->Cast<PdfStructureState>();
	idx_t count = 0;
	while (count < STANDARD_VECTOR_SIZE) {
		if (st.row_idx >= st.rows.size()) {
			if (st.file_idx >= bind.files.size()) {
				break;
			}
			st.rows.clear();
			st.row_idx = 0;
			st.current_file = bind.files[st.file_idx++];
			string storage;
			try {
				const auto &bytes = BorrowAllBytes(context, st.current_file, storage);
				try {
					st.rows = pdf_qpdf::ReadStructure(bytes, bind.opt.password);
				} catch (const std::exception &e) {
					ThrowPdfError("pdf_objects", st.current_file, e);
				}
				int first_page = bind.opt.first_page > 0 ? bind.opt.first_page : 1;
				int last_page = bind.opt.last_page;
				if (last_page < 0) {
					last_page = NumericLimits<int>::Maximum();
				}
				st.rows.erase(std::remove_if(st.rows.begin(), st.rows.end(),
				                             [&](const pdf_qpdf::StructureElement &row) {
					                             return row.page > 0 && (row.page < first_page || row.page > last_page);
				                             }),
				              st.rows.end());
			} catch (const std::exception &) {
				if (!bind.opt.ignore_errors) {
					throw;
				}
				continue;
			}
			continue;
		}
		auto &row = st.rows[st.row_idx];
		OutString(output.data[0], count, st.current_file);
		OutInt32(output.data[1], count, row.ord);
		OutInt32(output.data[2], count, row.depth);
		if (row.parent_ord > 0) {
			OutInt32(output.data[3], count, row.parent_ord);
		} else {
			OutInt32Null(output.data[3], count);
		}
		OutString(output.data[4], count, row.tag);
		OutString(output.data[5], count, row.role);
		if (row.page > 0) {
			OutInt32(output.data[6], count, row.page);
		} else {
			OutInt32Null(output.data[6], count);
		}
		if (row.has_alt) {
			OutString(output.data[7], count, row.alt);
		} else {
			OutStringNull(output.data[7], count);
		}
		if (row.has_actual_text) {
			OutString(output.data[8], count, row.actual_text);
		} else {
			OutStringNull(output.data[8], count);
		}
		if (row.has_lang) {
			OutString(output.data[9], count, row.lang);
		} else {
			OutStringNull(output.data[9], count);
		}
		vector<Value> mcids;
		for (auto mcid : row.mcids) {
			mcids.emplace_back(Value::INTEGER(mcid));
		}
		output.SetValue(10, count, Value::LIST(LogicalType::INTEGER, std::move(mcids)));
		st.row_idx++;
		count++;
	}
	output.SetChildCardinality(count);
}

static unique_ptr<FunctionData> PdfOutlineBind(ClientContext &context, TableFunctionBindInput &input,
                                               vector<LogicalType> &return_types, vector<Identifier> &names) {
	return_types = {LogicalType::VARCHAR, LogicalType::INTEGER, LogicalType::INTEGER, LogicalType::VARCHAR,
	                LogicalType::INTEGER};
	names = {"file", "ord", "depth", "title", "page"};
	return PdfInspectBindCommon(context, input);
}

static unique_ptr<GlobalTableFunctionState> PdfOutlineInit(ClientContext &, TableFunctionInitInput &) {
	return make_uniq<PdfOutlineState>();
}

static void PdfOutlineScan(ClientContext &context, TableFunctionInput &data_p, DataChunk &output) {
	PopplerDocGuard poppler_guard;
	auto &bind = data_p.bind_data->Cast<PdfInspectBindData>();
	auto &st = data_p.global_state->Cast<PdfOutlineState>();
	idx_t count = 0;
	while (count < STANDARD_VECTOR_SIZE) {
		if (st.row_idx >= st.rows.size()) {
			// advance to the next file; files without an outline yield no rows
			if (st.file_idx >= bind.files.size()) {
				break;
			}
			st.rows.clear();
			st.row_idx = 0;
			st.current_file = bind.files[st.file_idx++];
			string storage;
			try {
				const auto &bytes = BorrowAllBytes(context, st.current_file, storage);
				auto doc = LoadDoc(bind.opt.function, bytes, bind.opt.password, st.current_file);
				unique_ptr<poppler::toc> toc(doc->create_toc());
				if (toc && toc->root()) {
					int ord = 0;
					OutlineWalk(toc->root(), 1, ord, st.rows);
				}
				try {
					auto pages = pdf_qpdf::ReadOutlinePages(bytes, bind.opt.password);
					if (pages.size() == st.rows.size()) {
						for (idx_t i = 0; i < st.rows.size(); i++) {
							st.rows[i].page = pages[i];
						}
					}
				} catch (const std::exception &) {
					// Poppler remains authoritative for rows; an unresolved qpdf pass means NULL pages.
				}
			} catch (const std::exception &) {
				if (!bind.opt.ignore_errors) {
					throw;
				}
				continue;
			}
			continue;
		}
		auto &row = st.rows[st.row_idx];
		OutString(output.data[0], count, st.current_file);
		OutInt32(output.data[1], count, row.ord);
		OutInt32(output.data[2], count, row.depth);
		OutString(output.data[3], count, row.title);
		if (row.page > 0) {
			OutInt32(output.data[4], count, row.page);
		} else {
			OutInt32Null(output.data[4], count);
		}
		st.row_idx++;
		count++;
	}
	output.SetChildCardinality(count);
}

//===--------------------------------------------------------------------===//
// pdf_objects(kind := 'attachments')  -> one row per embedded file
//===--------------------------------------------------------------------===//
struct PdfAttachmentsState : public GlobalTableFunctionState {
	vector<column_t> column_ids;
	idx_t file_idx = 0;
	string storage;
	PdfDocument doc;
	std::vector<poppler::embedded_file *> attachments; // of `doc`, which owns them
	idx_t attachment_idx = 0;
	idx_t MaxThreads() const override {
		return 1;
	}
};

static unique_ptr<FunctionData> PdfAttachmentsBind(ClientContext &context, TableFunctionBindInput &input,
                                                   vector<LogicalType> &return_types, vector<Identifier> &names) {
	return_types = {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR,
	                LogicalType::BIGINT,  LogicalType::VARCHAR, LogicalType::BLOB};
	names = {"file", "name", "description", "size", "mime_type", "data"};
	return PdfInspectBindCommon(context, input);
}

static unique_ptr<GlobalTableFunctionState> PdfAttachmentsInit(ClientContext &, TableFunctionInitInput &input) {
	auto state = make_uniq<PdfAttachmentsState>();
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
	while (count < STANDARD_VECTOR_SIZE && bytes < max_bytes) {
		if (st.attachment_idx >= st.attachments.size()) {
			// advance to the next file; files without attachments yield no rows
			st.attachments.clear();
			st.attachment_idx = 0;
			st.doc.Close();
			if (st.file_idx >= bind.files.size()) {
				break;
			}
			const auto &path = bind.files[st.file_idx++];
			const auto &file_bytes = BorrowAllBytes(context, path, st.storage);
			st.doc = LoadDoc(bind.opt.function, file_bytes, bind.opt.password, path);
			st.attachments = st.doc->embedded_files();
			continue;
		}
		context.BlockingInterruptCheck();
		auto *attachment = st.attachments[st.attachment_idx++];
		if (!attachment || !attachment->is_valid()) {
			continue;
		}
		for (idx_t col = 0; col < st.column_ids.size(); col++) {
			auto &out = output.data[col];
			switch (st.column_ids[col]) {
			case 0:
				OutString(out, count, bind.files[st.file_idx - 1]);
				break;
			case 1:
				// name() (not unicodeName()): CI's poppler predates unicodeName, and
				// name() exists across all pinned poppler versions.
				OutStringOrNull(out, count, attachment->name());
				break;
			case 2:
				OutStringOrNull(out, count, UStringToUtf8(attachment->description()));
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

//---- pdf_objects(kind := 'pages') -------------------------------------------------------
struct PdfPagesInfoRow {
	int page = 0;
	double width = 0, height = 0;
	double media_w = 0, media_h = 0;
	double crop_w = 0, crop_h = 0;
	int rotation = 0;
	string orientation;
	string label;
	double duration = -1;
};

struct PdfPagesInfoState : public GlobalTableFunctionState {
	idx_t file_idx = 0;
	idx_t row_idx = 0;
	string current_file;
	int page_count = 0;
	bool has_page_labels = false;
	std::vector<PdfPagesInfoRow> rows;
	idx_t MaxThreads() const override {
		return 1;
	}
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

static unique_ptr<GlobalTableFunctionState> PdfPagesInfoInit(ClientContext &, TableFunctionInitInput &) {
	return make_uniq<PdfPagesInfoState>();
}

static void PdfPagesInfoScan(ClientContext &context, TableFunctionInput &data_p, DataChunk &output) {
	PopplerDocGuard poppler_guard;
	auto &bind = data_p.bind_data->Cast<PdfInspectBindData>();
	auto &st = data_p.global_state->Cast<PdfPagesInfoState>();
	idx_t count = 0;
	while (count < STANDARD_VECTOR_SIZE) {
		if (st.row_idx >= st.rows.size()) {
			if (st.file_idx >= bind.files.size()) {
				break;
			}
			st.rows.clear();
			st.row_idx = 0;
			st.current_file = bind.files[st.file_idx++];
			string storage;
			const auto &bytes = BorrowAllBytes(context, st.current_file, storage);
			auto doc = LoadDoc(bind.opt.function, bytes, bind.opt.password, st.current_file);
			st.has_page_labels = doc.HasPageLabels();
			st.page_count = doc->pages();
			for (int i = 0; i < st.page_count; i++) {
				auto page = doc.Page(i);
				if (!page) {
					continue;
				}
				PdfPagesInfoRow row;
				row.page = i + 1;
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
				auto poppler_label = UStringToUtf8(page->label());
				if (st.has_page_labels) {
					row.label = std::move(poppler_label);
				}
				row.duration = page->duration();
				st.rows.push_back(std::move(row));
			}
			continue;
		}
		auto &row = st.rows[st.row_idx];
		OutString(output.data[0], count, st.current_file);
		OutInt32(output.data[1], count, row.page);
		OutInt32(output.data[2], count, st.page_count);
		OutDouble(output.data[3], count, row.width);
		OutDouble(output.data[4], count, row.height);
		OutDouble(output.data[5], count, row.media_w);
		OutDouble(output.data[6], count, row.media_h);
		OutDouble(output.data[7], count, row.crop_w);
		OutDouble(output.data[8], count, row.crop_h);
		OutInt32(output.data[9], count, row.rotation);
		OutString(output.data[10], count, row.orientation);
		OutStringOrNull(output.data[11], count, row.label);
		if (row.duration < 0) {
			OutDoubleNull(output.data[12], count);
		} else {
			OutDouble(output.data[12], count, row.duration);
		}
		st.row_idx++;
		count++;
	}
	output.SetChildCardinality(count);
}

//---- pdf_objects(kind := 'fonts') ------------------------------------------------------------
struct PdfFontRow {
	int page = 0; // 1-based; 0 when unknown / document-level
	string name;
	string type;
	bool embedded = false;
	bool subset = false;
	string file;
};

struct PdfFontsState : public GlobalTableFunctionState {
	idx_t file_idx = 0;
	idx_t row_idx = 0;
	string current_file;
	std::vector<PdfFontRow> rows;
	idx_t MaxThreads() const override {
		return 1;
	}
};

static unique_ptr<FunctionData> PdfFontsBind(ClientContext &context, TableFunctionBindInput &input,
                                             vector<LogicalType> &return_types, vector<Identifier> &names) {
	return_types = {LogicalType::VARCHAR, LogicalType::INTEGER, LogicalType::VARCHAR, LogicalType::VARCHAR,
	                LogicalType::BOOLEAN, LogicalType::BOOLEAN, LogicalType::VARCHAR};
	names = {"file", "page", "name", "type", "embedded", "subset", "font_file"};
	return PdfInspectBindCommon(context, input);
}

static unique_ptr<GlobalTableFunctionState> PdfFontsInit(ClientContext &, TableFunctionInitInput &) {
	return make_uniq<PdfFontsState>();
}

static void PdfFontsScan(ClientContext &context, TableFunctionInput &data_p, DataChunk &output) {
	PopplerDocGuard poppler_guard;
	auto &bind = data_p.bind_data->Cast<PdfInspectBindData>();
	auto &st = data_p.global_state->Cast<PdfFontsState>();
	idx_t count = 0;
	while (count < STANDARD_VECTOR_SIZE) {
		if (st.row_idx >= st.rows.size()) {
			if (st.file_idx >= bind.files.size()) {
				break;
			}
			st.rows.clear();
			st.row_idx = 0;
			st.current_file = bind.files[st.file_idx++];
			string storage;
			const auto &bytes = BorrowAllBytes(context, st.current_file, storage);
			auto doc = LoadDoc(bind.opt.function, bytes, bind.opt.password, st.current_file);
			// Prefer the page-walking iterator so each font is tagged with the
			// page it first appears on; fall back to document::fonts() if the
			// iterator is unavailable.
			unique_ptr<poppler::font_iterator> it(doc->create_font_iterator(0));
			if (it) {
				while (it->has_next()) {
					int page0 = it->current_page();
					auto fonts = it->next();
					for (auto &fi : fonts) {
						PdfFontRow row;
						row.page = page0 + 1;
						row.name = fi.name();
						row.type = FontTypeName(fi.type());
						row.embedded = fi.is_embedded();
						row.subset = fi.is_subset();
						row.file = fi.file();
						st.rows.push_back(std::move(row));
					}
				}
			} else {
				for (auto &fi : doc->fonts()) {
					PdfFontRow row;
					row.page = 0;
					row.name = fi.name();
					row.type = FontTypeName(fi.type());
					row.embedded = fi.is_embedded();
					row.subset = fi.is_subset();
					row.file = fi.file();
					st.rows.push_back(std::move(row));
				}
			}
			continue;
		}
		auto &row = st.rows[st.row_idx];
		OutString(output.data[0], count, st.current_file);
		if (row.page > 0) {
			OutInt32(output.data[1], count, row.page);
		} else {
			OutInt32Null(output.data[1], count);
		}
		OutStringOrNull(output.data[2], count, row.name);
		OutString(output.data[3], count, row.type);
		OutBool(output.data[4], count, row.embedded);
		OutBool(output.data[5], count, row.subset);
		OutStringOrNull(output.data[6], count, row.file);
		st.row_idx++;
		count++;
	}
	output.SetChildCardinality(count);
}

//---- pdf_objects(kind := 'destinations') -----------------------------------------------------
struct PdfDestRow {
	string name;
	string type;
	int page = 0;
	double left = 0, bottom = 0, right = 0, top = 0, zoom = 0;
	bool change_left = false, change_top = false, change_zoom = false;
};

struct PdfDestinationsState : public GlobalTableFunctionState {
	idx_t file_idx = 0;
	idx_t row_idx = 0;
	string current_file;
	std::vector<PdfDestRow> rows;
	idx_t MaxThreads() const override {
		return 1;
	}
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

static unique_ptr<GlobalTableFunctionState> PdfDestinationsInit(ClientContext &, TableFunctionInitInput &) {
	return make_uniq<PdfDestinationsState>();
}

static void PdfDestinationsScan(ClientContext &context, TableFunctionInput &data_p, DataChunk &output) {
	PopplerDocGuard poppler_guard;
	auto &bind = data_p.bind_data->Cast<PdfInspectBindData>();
	auto &st = data_p.global_state->Cast<PdfDestinationsState>();
	idx_t count = 0;
	while (count < STANDARD_VECTOR_SIZE) {
		if (st.row_idx >= st.rows.size()) {
			if (st.file_idx >= bind.files.size()) {
				break;
			}
			st.rows.clear();
			st.row_idx = 0;
			st.current_file = bind.files[st.file_idx++];
			string storage;
			const auto &bytes = BorrowAllBytes(context, st.current_file, storage);
			auto doc = LoadDoc(bind.opt.function, bytes, bind.opt.password, st.current_file);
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
				st.rows.push_back(std::move(row));
			}
			continue;
		}
		auto &row = st.rows[st.row_idx];
		OutString(output.data[0], count, st.current_file);
		OutString(output.data[1], count, row.name);
		OutString(output.data[2], count, row.type);
		OutInt32(output.data[3], count, row.page);
		OutDouble(output.data[4], count, row.left);
		OutDouble(output.data[5], count, row.bottom);
		OutDouble(output.data[6], count, row.right);
		OutDouble(output.data[7], count, row.top);
		OutDouble(output.data[8], count, row.zoom);
		OutBool(output.data[9], count, row.change_left);
		OutBool(output.data[10], count, row.change_top);
		OutBool(output.data[11], count, row.change_zoom);
		st.row_idx++;
		count++;
	}
	output.SetChildCardinality(count);
}

void RegisterInspectDocument(PdfRegistry &registry) {
	// inspection suite — read-only, serial per file, password is the only knob
	TableFunction pdf_info("pdf_info", {LogicalType::VARCHAR}, PdfInfoScan, PdfInfoBind, PdfInfoInit);
	pdf_info.projection_pushdown = true;
	AddNamedParameter(pdf_info, "password", LogicalType::VARCHAR);
	AddNamedParameter(pdf_info, "ignore_errors", LogicalType::BOOLEAN);
	registry.census.AddReader("basic", NativePdfReader<PdfInspectBindData>(pdf_info));

	TableFunction pdf_outline("pdf_outline", {LogicalType::VARCHAR}, PdfOutlineScan, PdfOutlineBind, PdfOutlineInit);
	AddNamedParameter(pdf_outline, "password", LogicalType::VARCHAR);
	AddNamedParameter(pdf_outline, "ignore_errors", LogicalType::BOOLEAN);
	registry.objects.AddReader("outline", NativePdfReader<PdfInspectBindData>(pdf_outline));

	TableFunction pdf_structure("pdf_structure", {LogicalType::VARCHAR}, PdfStructureScan, PdfStructureBind,
	                            PdfStructureInit);
	AddNamedParameter(pdf_structure, "password", LogicalType::VARCHAR);
	AddNamedParameter(pdf_structure, "first_page", LogicalType::INTEGER);
	AddNamedParameter(pdf_structure, "last_page", LogicalType::INTEGER);
	AddNamedParameter(pdf_structure, "ignore_errors", LogicalType::BOOLEAN);
	registry.objects.AddReader("structure", NativePdfReader<PdfInspectBindData>(pdf_structure));

	TableFunction pdf_attachments("pdf_attachments", {LogicalType::VARCHAR}, PdfAttachmentsScan, PdfAttachmentsBind,
	                              PdfAttachmentsInit);
	pdf_attachments.projection_pushdown = true;
	AddNamedParameter(pdf_attachments, "password", LogicalType::VARCHAR);
	registry.objects.AddReader("attachments", NativePdfReader<PdfInspectBindData>(pdf_attachments));

	// Comprehensive poppler / qpdf surface
	TableFunction pdf_pages_info("pdf_pages_info", {LogicalType::VARCHAR}, PdfPagesInfoScan, PdfPagesInfoBind,
	                             PdfPagesInfoInit);
	AddNamedParameter(pdf_pages_info, "password", LogicalType::VARCHAR);
	registry.objects.AddReader("pages", NativePdfReader<PdfInspectBindData>(pdf_pages_info));

	TableFunction pdf_fonts("pdf_fonts", {LogicalType::VARCHAR}, PdfFontsScan, PdfFontsBind, PdfFontsInit);
	AddNamedParameter(pdf_fonts, "password", LogicalType::VARCHAR);
	registry.objects.AddReader("fonts", NativePdfReader<PdfInspectBindData>(pdf_fonts));

	TableFunction pdf_destinations("pdf_destinations", {LogicalType::VARCHAR}, PdfDestinationsScan, PdfDestinationsBind,
	                               PdfDestinationsInit);
	AddNamedParameter(pdf_destinations, "password", LogicalType::VARCHAR);
	registry.objects.AddReader("destinations", NativePdfReader<PdfInspectBindData>(pdf_destinations));
}

} // namespace pdf
} // namespace duckdb
