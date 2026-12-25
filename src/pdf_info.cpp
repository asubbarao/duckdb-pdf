// pdf_info: what a file says about itself, one row per file.
#include "inspect_document.hpp"
#include "registry.hpp"

namespace duckdb {
namespace pdf {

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
	FileBytes storage;
	const string *bytes = nullptr;
	PdfDocument doc;
	bool done = false;
	vector<column_t> column_ids;
	bool needs_geometry = false;
	bool needs_pdfa = false;
	bool needs_features = false;
	bool needs_ids = false;
	idx_t MaxThreads() const override {
		return 1;
	}
};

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

static unique_ptr<GlobalTableFunctionState> PdfInfoInit(ClientContext &context, TableFunctionInitInput &input) {
	auto &bind = input.bind_data->Cast<PdfInspectBindData>();
	auto state = make_uniq<PdfInfoState>();
	state->bytes = &BorrowAllBytes(context, bind.files[0], state->storage);
	state->doc = LoadDoc(bind.opt.function, *state->bytes, bind.opt.password, bind.files[0]);
	state->column_ids = input.column_ids;
	for (auto column : state->column_ids) {
		state->needs_geometry |= column == 13 || column == 14;
		state->needs_pdfa |= column == 16 || column == 17;
		state->needs_features |= column == 27 || column == 28;
		state->needs_ids |= column == 31 || column == 32;
	}
	return std::move(state);
}

static void PdfInfoScan(ClientContext &, TableFunctionInput &data_p, DataChunk &output) {
	PopplerDocGuard poppler_guard;
	auto &bind = data_p.bind_data->Cast<PdfInspectBindData>();
	auto &st = data_p.global_state->Cast<PdfInfoState>();
	if (st.done) {
		output.SetChildCardinality(0);
		return;
	}
	st.done = true;
	auto &doc = st.doc;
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
		has_features = PopplerLegacyDocumentFeatures(*st.bytes, bind.opt.password, javascript, form_type);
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
			OutStringOrNull(out, 0, DocumentText(doc->info_key(metadata_keys[id - 1])));
			continue;
		}
		if (id >= 19 && id <= 26) {
			OutBool(out, 0, doc->has_permission(permissions[id - 19]));
			continue;
		}
		switch (id) {
		case 0:
			OutString(out, 0, bind.files[0]);
			break;
		case 7:
			OutDateOrNull(out, 0, doc->info_date_t("CreationDate"));
			break;
		case 8:
			OutDateOrNull(out, 0, doc->info_date_t("ModDate"));
			break;
		case 9:
			OutInt32(out, 0, doc->pages());
			break;
		case 10:
			OutBool(out, 0, doc->is_encrypted());
			break;
		case 11:
			OutBool(out, 0, doc->is_linearized());
			break;
		case 12: {
			int major = 0, minor = 0;
			doc->get_pdf_version(&major, &minor);
			OutString(out, 0, to_string(major) + "." + to_string(minor));
			break;
		}
		case 13:
		case 14:
			if (has_page_size)
				OutDouble(out, 0, id == 13 ? page_width : page_height);
			else
				OutDoubleNull(out, 0);
			break;
		case 15:
			OutInt64(out, 0, static_cast<int64_t>(st.bytes->size()));
			break;
		case 16:
			if (has_pdfa_part)
				OutInt32(out, 0, pdfa_part);
			else
				OutInt32Null(out, 0);
			break;
		case 17:
			OutStringOrNull(out, 0, pdfa_conformance);
			break;
		case 18:
			OutBool(out, 0, doc->is_locked());
			break;
		case 27:
			if (has_features)
				OutBool(out, 0, javascript);
			else
				FlatVector::SetNull(out, 0, true);
			break;
		case 28:
			if (has_features)
				OutString(out, 0, FormTypeName(form_type));
			else
				OutStringNull(out, 0);
			break;
		case 29:
			OutString(out, 0, PageModeName(doc->page_mode()));
			break;
		case 30:
			OutString(out, 0, PageLayoutName(doc->page_layout()));
			break;
		case 31:
			OutStringOrNull(out, 0, permanent_id);
			break;
		case 32:
			OutStringOrNull(out, 0, update_id);
			break;
		default:
			out.SetValue(0, Value::BIGINT(0));
			break;
		}
	}
	doc.Close();
	output.SetChildCardinality(1);
}

void RegisterPdfInfo(PdfRegistry &registry) {
	TableFunction pdf_info("pdf_info", {LogicalType::VARCHAR}, PdfInfoScan, PdfInfoBind, PdfInfoInit);
	pdf_info.projection_pushdown = true;
	AddNamedParameter(pdf_info, "password", LogicalType::VARCHAR);
	AddNamedParameter(pdf_info, "ignore_errors", LogicalType::BOOLEAN);
	registry.census.AddReader("basic", NativePdfReader<PdfInspectBindData>(pdf_info));
}

} // namespace pdf
} // namespace duckdb
