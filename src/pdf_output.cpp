// Writing files: atomic output, temporary files and output path checks.
#include "pdf_output.hpp"
#include "pdf_platform.hpp"

namespace duckdb {
namespace pdf {

AtomicPdfOutput::AtomicPdfOutput(const string &destination_p) : destination(destination_p) {
	string pattern = destination + ".tmp-XXXXXX";
	std::vector<char> name(pattern.begin(), pattern.end());
	name.push_back('\0');
#ifdef _WIN32
	if (_mktemp_s(name.data(), name.size()) != 0)
		throw IOException("could not create temporary PDF path");
	int fd = _open(name.data(), _O_CREAT | _O_EXCL | _O_WRONLY | _O_BINARY, _S_IREAD | _S_IWRITE);
	if (fd < 0)
		throw IOException("could not create temporary PDF output");
	_close(fd);
#else
	int fd = mkstemp(name.data());
	if (fd < 0)
		throw IOException("could not create temporary PDF output beside '%s'", destination);
	close(fd);
#endif
	path = name.data();
}

AtomicPdfOutput::~AtomicPdfOutput() {
	if (!path.empty())
		std::remove(path.c_str());
}

void AtomicPdfOutput::Commit() {
#ifdef _WIN32
	if (!MoveFileExA(path.c_str(), destination.c_str(), MOVEFILE_REPLACE_EXISTING))
		throw IOException("could not replace PDF output '%s'", destination);
#else
	if (std::rename(path.c_str(), destination.c_str()) != 0)
		throw IOException("could not replace PDF output '%s'", destination);
#endif
	path.clear();
}

string TempDir() {
	const char *candidates[] = {
#ifdef _WIN32
	    std::getenv("TEMP"), std::getenv("TMP"), "."
#else
	    std::getenv("TMPDIR"), std::getenv("TMP"), "/tmp"
#endif
	};
	for (const char *c : candidates) {
		if (c && *c) {
			string dir(c);
			while (dir.size() > 1 && (dir.back() == '/' || dir.back() == '\\')) {
				dir.pop_back();
			}
			return dir;
		}
	}
	return ".";
}

string PdfOpsParentDir(const string &path) {
	auto pos = path.find_last_of("/\\");
	if (pos == string::npos) {
		return string();
	}
	return path.substr(0, pos);
}

string PdfOpsStem(const string &path) {
	auto slash = path.find_last_of("/\\");
	string base = (slash == string::npos) ? path : path.substr(slash + 1);
	auto dot = base.find_last_of('.');
	if (dot != string::npos && dot > 0) {
		base = base.substr(0, dot);
	}
	return base;
}

void PdfOpsCheckOutputStem(const char *fn, const string &stem, const string &path) {
	if (stem.empty()) {
		throw InvalidInputException("%s: could not derive a stem from '%s'", fn, path);
	}
	if (stem == "." || stem == "..") {
		throw InvalidInputException("%s: refusing output stem '%s' from '%s' (would write outside out_dir/<stem>/)", fn,
		                            stem, path);
	}
}

void PdfOpsCheckInputExists(const char *fn, const string &path) {
	auto fs = FileSystem::CreateLocal();
	if (!fs->FileExists(path)) {
		throw InvalidInputException("%s: input file '%s' does not exist", fn, path);
	}
}

void PdfOpsCheckOutputDir(const char *fn, const string &dir) {
	if (dir.empty()) {
		return; // bare filename resolves to the process working directory
	}
	auto fs = FileSystem::CreateLocal();
	if (!fs->DirectoryExists(dir)) {
		throw InvalidInputException("%s: output directory '%s' does not exist", fn, dir);
	}
}

bool PdfSameFile(const string &a, const string &b) {
	if (a == b)
		return true;
#ifdef _WIN32
	auto open_identity = [](const string &path) {
		return CreateFileA(path.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
		                   nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
	};
	HANDLE ah = open_identity(a), bh = open_identity(b);
	BY_HANDLE_FILE_INFORMATION ai, bi;
	bool same = ah != INVALID_HANDLE_VALUE && bh != INVALID_HANDLE_VALUE && GetFileInformationByHandle(ah, &ai) &&
	            GetFileInformationByHandle(bh, &bi) && ai.dwVolumeSerialNumber == bi.dwVolumeSerialNumber &&
	            ai.nFileIndexHigh == bi.nFileIndexHigh && ai.nFileIndexLow == bi.nFileIndexLow;
	if (ah != INVALID_HANDLE_VALUE)
		CloseHandle(ah);
	if (bh != INVALID_HANDLE_VALUE)
		CloseHandle(bh);
	if (same)
		return true;
	char ap[_MAX_PATH], bp[_MAX_PATH];
	return _fullpath(ap, a.c_str(), _MAX_PATH) && _fullpath(bp, b.c_str(), _MAX_PATH) && _stricmp(ap, bp) == 0;
#else
	struct stat as, bs;
	return stat(a.c_str(), &as) == 0 && stat(b.c_str(), &bs) == 0 && as.st_dev == bs.st_dev && as.st_ino == bs.st_ino;
#endif
}

void PdfOpsCheckInOut(const char *fn, const string &input, const string &output) {
	PdfOpsCheckInputExists(fn, input);
	PdfOpsCheckOutputDir(fn, PdfOpsParentDir(output));
	if (PdfSameFile(input, output)) {
		// qpdf reads the source lazily during write; writing over it would corrupt.
		throw InvalidInputException("%s: output path must differ from input path '%s'", fn, input);
	}
}

} // namespace pdf
} // namespace duckdb
