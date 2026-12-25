// COPY ... TO (FORMAT pdf)
#include "pdf_input.hpp"
#include "pdf_output.hpp"
#include "registry.hpp"
#include "write_pdf_document.hpp"
#include "write_pdf_table.hpp"

namespace duckdb {
namespace pdf {

//===--------------------------------------------------------------------===//
// COPY ... TO 'file.pdf' (FORMAT pdf [, LAYOUT 'text' | 'table']).
// text (default): one text line per input row (columns joined by single space; NULLs become
// empty), accumulated in a buffer and written by RenderTextToPdf in finalize.
// table: a ruled table with a repeated header row, by PdfTableWriter.
// Only copy_to (write); row order preserved by forcing REGULAR (serial) execution.
//===--------------------------------------------------------------------===//

struct PdfCopyBindData : public TableFunctionData {
	vector<string> column_names;
	vector<LogicalType> column_types;
	PdfWriteOptions write_opts;
	bool table = false;
};

struct PdfCopyGlobalState : public GlobalFunctionData {
	string file_path;
	string buffer;                    // layout text
	idx_t row_count = 0;              // in buffer
	unique_ptr<PdfTableWriter> table; // layout table
	mutex lock;
};

struct PdfCopyLocalState : public LocalFunctionData {
	string buffer;
};

static string PdfGetStringOption(const vector<Value> &set, const string &lopt) {
	if (set.empty()) {
		return string();
	}
	Value v = set[0];
	if (v.type().id() == LogicalTypeId::LIST) {
		auto children = ListValue::GetChildren(v);
		if (children.empty()) {
			return string();
		}
		v = children[0];
	}
	if (v.IsNull()) {
		return string();
	}
	if (v.type().id() != LogicalTypeId::VARCHAR) {
		throw BinderException("\"%s\" expects a string argument", lopt.c_str());
	}
	return v.GetValue<string>();
}

static double PdfGetDoubleOption(const vector<Value> &set, const string &lopt) {
	if (set.empty()) {
		throw BinderException("\"%s\" expects a numeric argument", lopt.c_str());
	}
	Value v = set[0];
	if (v.type().id() == LogicalTypeId::LIST) {
		auto children = ListValue::GetChildren(v);
		if (children.empty()) {
			throw BinderException("\"%s\" expects a numeric argument", lopt.c_str());
		}
		v = children[0];
	}
	if (v.IsNull()) {
		throw BinderException("\"%s\" expects a numeric argument", lopt.c_str());
	}
	try {
		Value d = v.DefaultCastAs(LogicalType::DOUBLE);
		return d.GetValue<double>();
	} catch (...) {
		throw BinderException("\"%s\" expects a numeric value", lopt.c_str());
	}
}

static unique_ptr<FunctionData> PdfCopyBind(ClientContext &context, CopyFunctionBindInput &input,
                                            const vector<Identifier> &names, const vector<LogicalType> &sql_types) {
	auto result = make_uniq<PdfCopyBindData>();
	for (auto &name : names) {
		result->column_names.push_back(name.GetIdentifierName());
	}
	result->column_types = sql_types;

	// Parse (case-insensitive keys: DuckDB populates via Lower in places; we Lower explicitly)
	// Unknown options now throw (house style); previously were silently ignored.
	for (auto &option : input.info.options) {
		string loption = StringUtil::Lower(option.first.GetIdentifierName());
		auto &set = option.second;
		if (loption == "title") {
			result->write_opts.title = PdfGetStringOption(set, loption);
		} else if (loption == "author") {
			result->write_opts.author = PdfGetStringOption(set, loption);
		} else if (loption == "header") {
			result->write_opts.header = PdfGetStringOption(set, loption);
		} else if (loption == "footer") {
			result->write_opts.footer = PdfGetStringOption(set, loption);
		} else if (loption == "font_size") {
			double fs = PdfGetDoubleOption(set, loption);
			if (!std::isfinite(fs) || fs < 4.0 || fs > 72.0) {
				throw BinderException("font_size must be between 4 and 72");
			}
			result->write_opts.font_size = fs;
		} else if (loption == "page_size") {
			string ps = StringUtil::Lower(PdfGetStringOption(set, loption));
			if (ps != "letter" && ps != "a4" && ps != "legal") {
				throw BinderException("page_size must be one of letter, a4, legal");
			}
			result->write_opts.page_size = ps;
		} else if (loption == "orientation") {
			string orientation = StringUtil::Lower(PdfGetStringOption(set, loption));
			if (orientation != "portrait" && orientation != "landscape") {
				throw BinderException("orientation must be one of portrait, landscape");
			}
			result->write_opts.landscape = orientation == "landscape";
		} else if (loption == "layout") {
			string layout = StringUtil::Lower(PdfGetStringOption(set, loption));
			if (layout != "text" && layout != "table") {
				throw BinderException("layout must be one of text, table");
			}
			result->table = layout == "table";
		} else if (loption == "margin") {
			double m = PdfGetDoubleOption(set, loption);
			if (!std::isfinite(m) || m < 0.0 || m > 216.0) {
				throw BinderException("margin must be between 0 and 216");
			}
			result->write_opts.margin = m;
		} else {
			throw BinderException("Unrecognized option \"%s\" for COPY ... (FORMAT pdf)", option.first.c_str());
		}
	}

	// After options: if header or footer present, margin must be large enough to fit inside band
	if ((!result->write_opts.header.empty() || !result->write_opts.footer.empty()) &&
	    result->write_opts.margin < 24.0) {
		throw BinderException("margin too small for header/footer");
	}

	return std::move(result);
}

static unique_ptr<GlobalFunctionData> PdfCopyInitializeGlobal(ClientContext &context, FunctionData &bind_data,
                                                              const string &file_path) {
	auto result = make_uniq<PdfCopyGlobalState>();
	// Not the path of the statement: DuckDB passes a temporary file to rename, or one file per partition.
	result->file_path = file_path;
	PdfCheckAccess(context, file_path);
	PdfOpsCheckOutputFile("COPY TO (FORMAT pdf)", file_path);
	auto &bind = bind_data.Cast<PdfCopyBindData>();
	if (bind.table) {
		result->table = make_uniq<PdfTableWriter>(context, bind.write_opts, bind.column_names, bind.column_types);
	}
	return std::move(result);
}

static unique_ptr<LocalFunctionData> PdfCopyInitializeLocal(ExecutionContext &context, FunctionData &bind_data) {
	return make_uniq<PdfCopyLocalState>();
}

static void PdfCopySink(ExecutionContext &context, FunctionData &bind_data, GlobalFunctionData &gstate,
                        LocalFunctionData &lstate, DataChunk &input) {
	auto &global = gstate.Cast<PdfCopyGlobalState>();
	lock_guard<mutex> glock(global.lock);
	if (global.table) {
		global.table->Append(input);
		return;
	}

	auto &names = bind_data.Cast<PdfCopyBindData>().column_names;
	for (idx_t r = 0; r < input.size(); r++) {
		global.row_count++;
		for (idx_t c = 0; c < input.ColumnCount(); c++) {
			if (c > 0) {
				global.buffer += " "; // columns space-separated (documented)
			}
			const auto value = input.GetValue(c, r).DefaultCastAs(LogicalType::VARCHAR);
			if (value.IsNull()) {
				continue;
			}
			// Here, where the row is known, and before the rest of the rows is read.
			global.buffer += PrintableCell(StringValue::Get(value), names[c], global.row_count);
		}
		global.buffer += "\n";
	}
}

static void PdfCopyCombine(ExecutionContext &context, FunctionData &bind_data, GlobalFunctionData &gstate,
                           LocalFunctionData &lstate) {
	// No-op: we append directly under lock in sink for simplicity and order safety.
	// (Per-local buffering + concat would also work; direct-to-global + lock is robust here.)
}

static CopyFunctionExecutionMode PdfCopyExecutionMode(bool preserve_insertion_order, bool supports_batch_index) {
	// Force serial to guarantee row order in the emitted text lines.
	return CopyFunctionExecutionMode::REGULAR_COPY_TO_FILE;
}

static void PdfCopyFinalize(ClientContext &context, FunctionData &bind_data, GlobalFunctionData &gstate) {
	auto &global = gstate.Cast<PdfCopyGlobalState>();
	auto &bind = bind_data.Cast<PdfCopyBindData>();
	const string &path = global.file_path;
	if (path.empty()) {
		throw IOException("COPY ... TO (FORMAT pdf): output file path is empty");
	}
	PdfCheckAccess(context, path);
	AtomicPdfOutput staged(path);
	if (global.table) {
		global.table->Save(staged.TempPath());
	} else {
		RenderTextToPdf(global.buffer, staged.TempPath(), bind.write_opts);
	}
	staged.Commit();
}

void RegisterCopyPdf(PdfRegistry &registry) {
	// COPY TO pdf
	CopyFunction pdf_copy("pdf");
	pdf_copy.extension = "pdf";
	pdf_copy.copy_to_bind = PdfCopyBind;
	pdf_copy.copy_to_initialize_global = PdfCopyInitializeGlobal;
	pdf_copy.copy_to_initialize_local = PdfCopyInitializeLocal;
	pdf_copy.copy_to_sink = PdfCopySink;
	pdf_copy.copy_to_combine = PdfCopyCombine;
	pdf_copy.copy_to_finalize = PdfCopyFinalize;
	pdf_copy.execution_mode = PdfCopyExecutionMode;
	registry.RegisterFunction(pdf_copy);
}

} // namespace pdf
} // namespace duckdb
