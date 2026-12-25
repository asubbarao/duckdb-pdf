// Writing files: atomic output, temporary files and output path checks.
#pragma once

#include "pdf_common.hpp"
#include "pdf_input.hpp"
#include "staged_file.hpp"

namespace duckdb {
namespace pdf {

// Removes a path on scope exit (best-effort; never throws).
struct TempFileGuard {
	std::string path;
	explicit TempFileGuard(std::string p) : path(std::move(p)) {
	}
	~TempFileGuard() {
		if (!path.empty()) {
			std::remove(path.c_str());
		}
	}
	TempFileGuard(const TempFileGuard &) = delete;
	TempFileGuard &operator=(const TempFileGuard &) = delete;
	TempFileGuard(TempFileGuard &&other) noexcept : path(std::move(other.path)) {
		other.path.clear();
	}
	TempFileGuard &operator=(TempFileGuard &&other) noexcept {
		if (this != &other) {
			if (!path.empty()) {
				std::remove(path.c_str());
			}
			path = std::move(other.path);
			other.path.clear();
		}
		return *this;
	}
};

// Stage outputs beside their destination and publish only after a successful
// complete write. The same-directory rename avoids cross-filesystem failures.
// StagedFile, with its errors as DuckDB's.
class AtomicPdfOutput {
public:
	explicit AtomicPdfOutput(const string &destination);
	const string &TempPath() const {
		return file->TempPath();
	}
	void Commit();

private:
	unique_ptr<pdf_files::StagedFile> file;
};

// Portable temp directory (avoids std::filesystem, which is unavailable on some
// of the extension's build targets). Honors the standard env vars, falls back to
// /tmp (POSIX) or the current dir (Windows, where TEMP/TMP are virtually always
// set). Returns a directory path WITHOUT a trailing separator.
string TempDir();

// The directory for files that a function needs while it runs: DuckDB's temp_directory, or that
// of the system when it is not set. DuckDB makes its own only when it needs it, so this makes it,
// and removes it again when nothing else is in it.
class WorkDirectory {
public:
	explicit WorkDirectory(ClientContext &context);
	~WorkDirectory();
	WorkDirectory(const WorkDirectory &) = delete;
	WorkDirectory &operator=(const WorkDirectory &) = delete;

	const string &Path() const {
		return path;
	}

private:
	string path;
	bool is_shared = false; // counted among the users of a directory that may have to go
};

// Parent directory of a path, honoring both separators; empty string means
// "bare filename in the current directory" (nothing to validate).
string PdfOpsParentDir(const string &path);

// Filename without directory and without the last extension: '/a/b/x.pdf' -> 'x'.
string PdfOpsStem(const string &path);

// pdf_render(output_dir := ...) writes out_dir/<stem>/pN.png. A stem of '.' or '..'
// (from filenames like '..pdf' / '...pdf') resolves to out_dir itself or its
// parent, so preview files would land outside the caller-supplied directory.
void PdfOpsCheckOutputStem(const char *fn, const string &stem, const string &path);

void PdfOpsCheckInputExists(const char *fn, const string &path);

void PdfOpsCheckOutputDir(const char *fn, const string &dir);

// pdf_merge(inputs LIST(VARCHAR), output VARCHAR) -> VARCHAR (the output path).
// Concatenates the inputs' pages in list order. Build the list in SQL — the
// glob recipe is: SELECT list(DISTINCT filename ORDER BY filename) FROM
// pdf_info('dir/*.pdf').
// Compare file identity, not just spelling: qpdf reads input lazily.
bool PdfSameFile(const string &a, const string &b);

// Shared preamble for the single-input scalar ops.
void PdfOpsCheckInOut(const char *fn, const string &input, const string &output);

// pdf_rewrite(mode: 'compress') -> VARCHAR (the output path).
// Structural optimization only: object streams, stream recompression, and
// linearization ("fast web view"). Image data is carried over as-is — this
// does NOT downsample or re-encode images.
template <class WRITE>
string PdfStagedOperation(const char *name, const string &input, const string &output, WRITE write) {
	PdfOpsCheckInOut(name, input, output);
	try {
		AtomicPdfOutput staged(output);
		write(staged.TempPath());
		staged.Commit();
	} catch (const std::exception &e) {
		ThrowPdfError(name, input, e);
	}
	return output;
}

} // namespace pdf
} // namespace duckdb
