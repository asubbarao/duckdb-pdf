// What a redaction leaves of a document besides the pages' contents. Only for files compiled as C++17 without duckdb
// headers; see qpdf_ops.hpp.
#pragma once

#include "qpdf_assemble.hpp"
#include "qpdf_ops.hpp"

#include <set>
#include <string>
#include <vector>

namespace pdf_qpdf {

// Removes every key of the dictionary but these.
void KeepOnly(QPDFObjectHandle dict, const std::set<std::string> &keys);

// To be called when the contents of the redacted pages are written. Takes out of the document everything that can
// still hold what was removed: it keeps only what is known to belong to something that stays.
//
// - A page without boxes keeps its links, comments, form fields and tags.
// - A page redacted with TEXT keeps those that no box touches, and its tags without the words in them.
// - A page redacted with IMAGE keeps none.
// - Bookmarks, page labels, names, attachments, metadata, scripts and private data of programs go: they are not
//   bound to a page. So does what no one sees when they check the result, such as hidden fields.
void RemoveTraces(SourceDocument &source, const std::vector<RebuiltPage> &pages);

} // namespace pdf_qpdf
