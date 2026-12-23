// DuckDB's multi-file scan around one per-file decoder.
#pragma once

#include "pdf_common.hpp"

namespace duckdb {
namespace pdf {

// DuckDB owns file discovery, open-ahead, source scheduling, projection mapping
// and scan teardown. The document libraries below only decode one ready file.
struct PdfNativeFunctionInfo : public TableFunctionInfo {
	TableFunction decode;
	std::function<unique_ptr<FunctionData>(const FunctionData &, const string &)> clone_bind;
	std::function<vector<string>(const FunctionData &)> files;
	std::function<unique_ptr<LocalTableFunctionState>()> new_local;
	explicit PdfNativeFunctionInfo(TableFunction decode) : decode(std::move(decode)) {
	}
};

TableFunction MakeNativePdfReader(shared_ptr<PdfNativeFunctionInfo> info);

template <class BIND_DATA>
TableFunction NativePdfReader(TableFunction decode,
                              std::function<unique_ptr<LocalTableFunctionState>()> new_local = nullptr) {
	auto info = make_shared_ptr<PdfNativeFunctionInfo>(std::move(decode));
	info->new_local = std::move(new_local);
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
