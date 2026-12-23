// A file written beside its destination and renamed onto it once it is
// complete.
//
// Standard library only: the qpdf sources (C++17, no duckdb headers) and the
// DuckDB-facing ones share it.
#pragma once

#include <string>

namespace pdf_files {

class StagedFile {
public:
	// Creates the empty temporary file; throws std::runtime_error.
	explicit StagedFile(const std::string &destination);
	// Removes the temporary file unless it was committed.
	~StagedFile();
	StagedFile(const StagedFile &) = delete;
	StagedFile &operator=(const StagedFile &) = delete;

	const std::string &TempPath() const {
		return path;
	}
	// Replaces the destination; throws std::runtime_error.
	void Commit();

private:
	std::string destination;
	std::string path;
	// The permissions of the file being replaced; -1 when there is none.
	int replaced_mode = -1;
};

} // namespace pdf_files
