// The pdf_objects kinds qpdf answers: form fields, annotations, images; and pdf_info(detail := 'qpdf').
#pragma once

#include "pdf_common.hpp"

namespace duckdb {
namespace pdf {

struct PdfQpdfRowsState : public GlobalTableFunctionState {
	bool executed = false;
	idx_t emit_idx = 0;
	std::vector<std::vector<Value>> rows;
	idx_t MaxThreads() const override {
		return 1;
	}
};

unique_ptr<GlobalTableFunctionState> PdfQpdfRowsInit(ClientContext &, TableFunctionInitInput &);

void PdfQpdfRowsEmit(PdfQpdfRowsState &st, DataChunk &output);

} // namespace pdf
} // namespace duckdb
