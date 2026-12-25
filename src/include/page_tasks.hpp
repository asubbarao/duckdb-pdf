// Work of one function call on several threads, for the functions that write files: they
// have to finish however few of their rows are read.
#pragma once

#include "pdf_common.hpp"

namespace duckdb {
namespace pdf {

// Runs `work` on as many threads as DuckDB has free, at most `count`, and returns when all
// are done. `work` takes items off a shared counter until none are left, and calls
// pdf_interrupt::Check before each. The first error stops the others and is thrown.
void RunOnThreads(ClientContext &context, idx_t count, const std::function<void()> &work);

} // namespace pdf
} // namespace duckdb
