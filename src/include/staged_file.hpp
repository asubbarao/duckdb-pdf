// A file written beside its destination and renamed onto it once it is
// complete.
//
// Standard library only: the qpdf sources (C++17, no duckdb headers) and the
// DuckDB-facing ones share it.
#pragma once

#include <cstddef>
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

// Writes data that is built into the extension to a file other processes share. A file of
// the same size is kept. False when it could not be written.
bool ExtractFile(const std::string &path, const unsigned char *data, size_t size);

} // namespace pdf_files
