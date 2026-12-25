// Output files that appear at their destination only once they are complete.
//
// MUST NOT include duckdb.hpp: qpdf_ops.cpp uses this too.
#include "staged_file.hpp"

#include <cstdio>
#include <fstream>
#include <cstring>
#include <random>
#include <stdexcept>
#include <vector>

#include <fcntl.h>
#include <sys/stat.h>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <io.h>
#include <windows.h>
#else
#include <cerrno>
#include <unistd.h>
#endif

namespace pdf_files {

#ifndef _WIN32
static std::string RandomSuffix() {
	static const char LETTERS[] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
	std::random_device random;
	std::string suffix;
	for (int i = 0; i < 12; i++) {
		suffix += LETTERS[random() % (sizeof(LETTERS) - 1)];
	}
	return suffix;
}
#endif

StagedFile::StagedFile(const std::string &destination_p) : destination(destination_p) {
#ifdef _WIN32
	const std::string pattern = destination + ".tmp-XXXXXX";
	std::vector<char> name(pattern.begin(), pattern.end());
	name.push_back('\0');
	if (_mktemp_s(name.data(), name.size()) != 0) {
		throw std::runtime_error("could not create temporary PDF path");
	}
	const int fd = _open(name.data(), _O_CREAT | _O_EXCL | _O_WRONLY | _O_BINARY, _S_IREAD | _S_IWRITE);
	if (fd < 0) {
		throw std::runtime_error("could not create temporary PDF output beside '" + destination + "'");
	}
	_close(fd);
	path = name.data();
#else
	struct stat replaced;
	if (stat(destination.c_str(), &replaced) == 0 && S_ISREG(replaced.st_mode)) {
		replaced_mode = static_cast<int>(replaced.st_mode & 0777);
	}
	// Not mkstemp: it always makes the file 0600, and the rename keeps that, so
	// nobody but the owner could read the output. open() lets the kernel apply
	// the umask, which a thread cannot read without changing it for the whole
	// process. A file that replaces a private one is private from the start.
	const mode_t mode = replaced_mode < 0 ? 0666 : static_cast<mode_t>(replaced_mode | 0600);
	int fd = -1;
	std::string name;
	for (int attempt = 0; attempt < 100 && fd < 0; attempt++) {
		name = destination + ".tmp-" + RandomSuffix();
		fd = open(name.c_str(), O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, mode);
		if (fd < 0 && errno != EEXIST && errno != EINTR) {
			break;
		}
	}
	if (fd < 0) {
		throw std::runtime_error("could not create temporary PDF output beside '" + destination +
		                         "': " + std::strerror(errno));
	}
	close(fd);
	path = name;
#endif
}

StagedFile::~StagedFile() {
	if (!path.empty()) {
		std::remove(path.c_str());
	}
}

void StagedFile::Commit() {
#ifdef _WIN32
	if (!MoveFileExA(path.c_str(), destination.c_str(), MOVEFILE_REPLACE_EXISTING)) {
		throw std::runtime_error("could not replace PDF output '" + destination + "'");
#else
	// Best effort: where this fails, the file has fewer permissions than the old
	// one, not more.
	if (replaced_mode >= 0) {
		(void)chmod(path.c_str(), static_cast<mode_t>(replaced_mode));
	}
	if (std::rename(path.c_str(), destination.c_str()) != 0) {
		throw std::runtime_error("could not replace PDF output '" + destination + "': " + std::strerror(errno));
#endif
	}
	path.clear();
}

static bool HasSize(const std::string &path, size_t size) {
	std::ifstream in(path, std::ios::binary | std::ios::ate);
	return in && static_cast<size_t>(in.tellg()) == size;
}

bool ExtractFile(const std::string &path, const unsigned char *data, size_t size) {
	if (HasSize(path, size)) {
		return true;
	}
	try {
		StagedFile staged(path);
		std::ofstream out(staged.TempPath(), std::ios::binary | std::ios::trunc);
		out.write(reinterpret_cast<const char *>(data), static_cast<std::streamsize>(size));
		out.close();
		if (!out) {
			return false;
		}
		staged.Commit();
		return true;
	} catch (const std::exception &) {
		// Windows cannot replace a file that another process has just written and opened.
		return HasSize(path, size);
	}
}

} // namespace pdf_files
