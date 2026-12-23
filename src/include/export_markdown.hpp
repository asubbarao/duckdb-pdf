// pdf_text(format: 'markdown')
#pragma once

#include "pdf_common.hpp"

namespace duckdb {
namespace pdf {

string DocToMarkdown(ClientContext &context, const string &path);

} // namespace pdf
} // namespace duckdb
