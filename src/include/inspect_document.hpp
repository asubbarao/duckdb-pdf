// Shared by pdf_info and the kinds of pdf_objects.
#pragma once

#include "native_reader.hpp"
#include "pdf_input.hpp"
#include "pdf_common.hpp"
#include "pdf_options.hpp"

#include <initializer_list>

namespace duckdb {
namespace pdf {

struct PdfInspectBindData : public TableFunctionData {
	vector<string> files;
	PdfOptions opt; // readers register only the options they honor
};

// A text string of the document: title, author, the name of an attachment. Poppler reads
// PDFDocEncoding as Latin-1, where the codes of its quotes, dashes and further letters are
// control characters.
string DocumentText(const poppler::ustring &text);

// Shared bind: resolve the file list and parse the named parameters.
unique_ptr<FunctionData> PdfInspectBindCommon(ClientContext &context, TableFunctionBindInput &input);

// The bind of a kind that only has to name its columns.
template <void (*COLUMNS)(vector<LogicalType> &types, vector<Identifier> &names)>
unique_ptr<FunctionData> PdfInspectBind(ClientContext &context, TableFunctionBindInput &input,
                                        vector<LogicalType> &return_types, vector<Identifier> &names) {
	COLUMNS(return_types, names);
	return PdfInspectBindCommon(context, input);
}

// The rows of a function in the qpdf sources, for the READ of PdfRowsReader.
template <class ROW, std::vector<ROW> (*FUNCTION)(const std::string &bytes, const std::string &password)>
std::vector<ROW> ReadQpdfRows(ClientContext &context, const string &path, const PdfOptions &opt) {
	FileBytes storage;
	const auto &bytes = BorrowAllBytes(context, path, storage);
	try {
		return FUNCTION(bytes, opt.password);
	} catch (const std::exception &e) {
		ThrowPdfError(opt.function, path, e);
	}
}

// Where each revision of the file ends, oldest first: see inspect_revisions.cpp. Empty when nothing marks one.
std::vector<int64_t> RevisionEnds(const string &bytes);

template <class ROW>
struct PdfFileRows : public GlobalTableFunctionState {
	std::vector<ROW> rows;
	idx_t row_idx = 0;
	idx_t MaxThreads() const override {
		return 1;
	}
};

template <class ROW, std::vector<ROW> (*READ)(ClientContext &, const string &path, const PdfOptions &)>
unique_ptr<GlobalTableFunctionState> PdfRowsInit(ClientContext &context, TableFunctionInitInput &input) {
	auto &bind = input.bind_data->Cast<PdfInspectBindData>();
	auto state = make_uniq<PdfFileRows<ROW>>();
	state->rows = READ(context, bind.files[0], bind.opt);
	return std::move(state);
}

template <class ROW, void (*WRITE)(DataChunk &, idx_t, const string &path, const ROW &)>
void PdfRowsScan(ClientContext &, TableFunctionInput &data, DataChunk &output) {
	auto &bind = data.bind_data->Cast<PdfInspectBindData>();
	auto &state = data.global_state->Cast<PdfFileRows<ROW>>();
	const idx_t count = MinValue<idx_t>(STANDARD_VECTOR_SIZE, state.rows.size() - state.row_idx);
	for (idx_t i = 0; i < count; i++) {
		WRITE(output, i, bind.files[0], state.rows[state.row_idx + i]);
	}
	state.row_idx += count;
	output.SetChildCardinality(count);
}

// A reader that READs all rows of a file at once and WRITEs them one by one. Every one
// takes password and ignore_errors; `integers` and `texts` name further options.
template <class ROW, std::vector<ROW> (*READ)(ClientContext &, const string &path, const PdfOptions &),
          void (*WRITE)(DataChunk &, idx_t, const string &path, const ROW &)>
TableFunction PdfRowsReader(const char *name, table_function_bind_t bind,
                            std::initializer_list<const char *> integers = {},
                            std::initializer_list<const char *> texts = {}) {
	TableFunction reader(Identifier(name), {LogicalType::VARCHAR}, PdfRowsScan<ROW, WRITE>, bind,
	                     PdfRowsInit<ROW, READ>);
	AddNamedParameter(reader, "password", LogicalType::VARCHAR);
	AddNamedParameter(reader, "ignore_errors", LogicalType::BOOLEAN);
	for (auto option : integers) {
		AddNamedParameter(reader, option, LogicalType::INTEGER);
	}
	for (auto option : texts) {
		AddNamedParameter(reader, option, LogicalType::VARCHAR);
	}
	return NativePdfReader<PdfInspectBindData>(std::move(reader));
}

} // namespace pdf
} // namespace duckdb
