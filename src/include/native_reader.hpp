// DuckDB's multi-file scan around one per-file decoder.
#pragma once

#include "pdf_common.hpp"

namespace duckdb {
namespace pdf {

// The most lanes a file is read in. More lanes than threads even out pages that take
// longer than others.
idx_t PdfScanLanes(ClientContext &context);

// Local state of a decoder that reads a file in lanes, which PdfNativeFunctionInfo's
// new_local makes. A decoder's global state says through MaxThreads how many lanes
// the file has work for.
struct PdfLaneState : public LocalTableFunctionState {
	idx_t lane = 0;
};

// DuckDB owns file discovery, open-ahead, source scheduling, projection mapping
// and scan teardown. The document libraries below only decode one ready file. init_global
// opens it: a file whose init_global throws is the one that ignore_errors skips.
struct PdfNativeFunctionInfo : public TableFunctionInfo {
	TableFunction decode;
	std::function<unique_ptr<FunctionData>(const FunctionData &, const string &)> clone_bind;
	std::function<vector<string>(const FunctionData &)> files;
	std::function<unique_ptr<PdfLaneState>()> new_local;
	explicit PdfNativeFunctionInfo(TableFunction decode) : decode(std::move(decode)) {
	}
};

TableFunction MakeNativePdfReader(shared_ptr<PdfNativeFunctionInfo> info);

// LANE is the PdfLaneState of a decoder that reads a file in lanes; without one, a
// single thread decodes each file.
template <class BIND_DATA, class LANE = void>
TableFunction NativePdfReader(TableFunction decode) {
	auto info = make_shared_ptr<PdfNativeFunctionInfo>(std::move(decode));
	if constexpr (!std::is_void<LANE>::value) {
		info->new_local = []() -> unique_ptr<PdfLaneState> {
			return make_uniq<LANE>();
		};
	}
	info->clone_bind = [](const FunctionData &source, const string &path) -> unique_ptr<FunctionData> {
		auto copy = make_uniq<BIND_DATA>(source.Cast<BIND_DATA>());
		if (!path.empty()) {
			copy->files = {path};
		}
		return std::move(copy);
	};
	info->files = [](const FunctionData &source) {
		return source.Cast<BIND_DATA>().files;
	};
	return MakeNativePdfReader(std::move(info));
}

} // namespace pdf
} // namespace duckdb
