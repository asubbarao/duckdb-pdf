// Checks a file against PDF/A (ISO 19005), the archive format. Plain C++: no duckdb, qpdf or
// libxml2 types here, because those need other language standards than DuckDB's own.
#pragma once

#include <string>
#include <vector>

namespace pdf_pdfa {

// One broken requirement.
struct Finding {
	std::string clause;      // of the ISO 19005 part the file was checked against, "6.2.8"
	std::string requirement; // what that clause asks for
	int page = 0;            // 1-based; 0 when it is not about one page
	int object_id = 0;       // the PDF object, 0 when it has no number of its own
	std::string detail;      // what the file has instead
};

struct Report {
	std::string level; // what the file was checked against, "2b"
	std::vector<Finding> findings;
};

// Checks against `level` ("1b", "2b", "2u", "3b", "3u"), or, when it is empty, against the level
// the file says it has; a file that says nothing is checked against 2b.
// Throws a std::exception when the file cannot be read as a PDF.
Report Check(const std::string &pdf_bytes, const std::string &password, const std::string &level);

} // namespace pdf_pdfa
