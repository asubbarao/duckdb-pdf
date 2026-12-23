// pdf_info and the pdf_objects kinds Poppler answers: outline, structure, attachments, pages, fonts, destinations.
#pragma once

#include "pdf_common.hpp"
#include "pdf_options.hpp"

namespace duckdb {
namespace pdf {

//===--------------------------------------------------------------------===//
// Inspection suite: pdf_info / pdf_outline / pdf_attachments
//
// Read-only "folder census" functions. All three take the same files argument
// as read_pdf (single path or glob), run serially per file, and follow the
// strict-by-default failure contract: corrupt/missing/locked files throw unless
// the reader supports ignore_errors and the caller opts in. Poppler work stays inside the
// per-call PopplerMutex critical section.
//===--------------------------------------------------------------------===//
struct PdfInspectBindData : public TableFunctionData {
	vector<string> files;
	PdfOptions opt; // readers register only the options they honor
};

// Shared bind: resolve the file list and parse the password named parameter.
unique_ptr<FunctionData> PdfInspectBindCommon(ClientContext &context, TableFunctionBindInput &input);

} // namespace pdf
} // namespace duckdb
