// to_pdf: Office documents to PDF through an installed converter.
#include "pdf_office_conversion.hpp"
#ifdef __APPLE__
#include <CoreServices/CoreServices.h>
#endif
#include "pdf_input.hpp"
#include "pdf_output.hpp"
#include "registry.hpp"
#include "pdf_platform.hpp"

namespace duckdb {
namespace pdf {

//===--------------------------------------------------------------------===//
// to_pdf(input_path[, output_path]) converts office/markup documents by
// selecting native macOS applications, then LibreOffice, without a shell.
//
// This is a runtime process, not a build/link dependency: the
// extension compiles and CI stays green on machines with no converter
// installed. If every converter is unavailable, we throw a clear, actionable
// IOException (mirroring the graceful-require pattern the OCR path uses).
//===--------------------------------------------------------------------===//

// Remove only the temporary tree itself; never follow symbolic links and
// never pass an environment-controlled path through a shell.
#ifndef _WIN32
static int PdfRemoveTempEntry(const char *path, const struct stat *, int, struct FTW *) {
	return std::remove(path);
}
#else
static void PdfRemoveTempTree(const string &path) {
	WIN32_FIND_DATAA entry;
	HANDLE find = FindFirstFileA((path + "\\*").c_str(), &entry);
	if (find != INVALID_HANDLE_VALUE) {
		do {
			string name(entry.cFileName);
			if (name == "." || name == "..")
				continue;
			string child = path + "\\" + name;
			if (entry.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
				if (entry.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)
					RemoveDirectoryA(child.c_str());
				else
					PdfRemoveTempTree(child);
			} else
				DeleteFileA(child.c_str());
		} while (FindNextFileA(find, &entry));
		FindClose(find);
	}
	RemoveDirectoryA(path.c_str());
}
#endif

struct TempDirGuard {
	std::string path;
	explicit TempDirGuard(std::string p) : path(std::move(p)) {
#ifdef _WIN32
		if (_mkdir(path.c_str()) != 0)
			throw IOException("to_pdf: failed to create temporary directory '%s'", path);
#else
		if (mkdir(path.c_str(), 0700) != 0)
			throw IOException("to_pdf: failed to create temporary directory '%s'", path);
#endif
	}
	~TempDirGuard() {
		if (path.empty())
			return;
#ifdef _WIN32
		PdfRemoveTempTree(path);
#else
		nftw(path.c_str(), PdfRemoveTempEntry, 32, FTW_DEPTH | FTW_PHYS);
#endif
	}
	TempDirGuard(const TempDirGuard &) = delete;
	TempDirGuard &operator=(const TempDirGuard &) = delete;
};

// True if `path` names an existing executable file.
static bool IsExecutable(const string &path) {
	if (path.empty()) {
		return false;
	}
#ifdef _WIN32
	return _access(path.c_str(), 0) == 0; // existence; Windows has no X bit
#else
	return access(path.c_str(), X_OK) == 0;
#endif
}

// Resolve a bare command name (no separator) against the entries of $PATH,
// returning the first executable match, or empty string if none.
static string WhichOnPath(const string &name) {
	const char *path_env = std::getenv("PATH");
	if (!path_env || !*path_env) {
		return string();
	}
#ifdef _WIN32
	const char list_sep = ';';
	const char dir_sep = '\\';
#else
	const char list_sep = ':';
	const char dir_sep = '/';
#endif
	string paths(path_env);
	size_t start = 0;
	while (start <= paths.size()) {
		size_t end = paths.find(list_sep, start);
		string dir = (end == string::npos) ? paths.substr(start) : paths.substr(start, end - start);
		if (!dir.empty()) {
			string candidate = dir;
			if (candidate.back() != dir_sep) {
				candidate += dir_sep;
			}
			candidate += name;
			if (IsExecutable(candidate)) {
				return candidate;
			}
		}
		if (end == string::npos) {
			break;
		}
		start = end + 1;
	}
	return string();
}

// Locate the LibreOffice binary (graceful-require). Resolution order, first hit
// wins:
//   1. env LIBREOFFICE_PATH  (explicit absolute path to the binary)
//   2. `soffice` on $PATH
//   3. `libreoffice` on $PATH
//   4. macOS app bundle: /Applications/LibreOffice.app/Contents/MacOS/soffice
//   5. none -> throw a clear, actionable IOException naming LibreOffice + install.
static string ResolveLibreOffice() {
	const char *explicit_path = std::getenv("LIBREOFFICE_PATH");
	if (explicit_path && *explicit_path && IsExecutable(explicit_path)) {
		return string(explicit_path);
	}
	string soffice = WhichOnPath("soffice");
	if (!soffice.empty()) {
		return soffice;
	}
	string libreoffice = WhichOnPath("libreoffice");
	if (!libreoffice.empty()) {
		return libreoffice;
	}
	static const char *kBundle = "/Applications/LibreOffice.app/Contents/MacOS/soffice";
	if (IsExecutable(kBundle)) {
		return string(kBundle);
	}
	throw IOException(
	    "to_pdf: could not find a LibreOffice converter. Install LibreOffice — macOS: `brew install --cask "
	    "libreoffice`; Debian/Ubuntu: `apt-get install libreoffice`; Windows: https://www.libreoffice.org/download. "
	    "The `soffice`/`libreoffice` binary is auto-detected on $PATH (and the macOS app bundle); if yours is in a "
	    "non-standard location, set the LIBREOFFICE_PATH environment variable to the binary's absolute path.");
}

// Split a path into directory, basename-without-extension, and extension.
// Coordinate-system-free string surgery (no std::filesystem, which does not
// compile on this target). A path with no directory separator has empty `dir`.
static void SplitPath(const string &path, string &dir, string &stem, string &ext) {
	size_t slash = path.find_last_of("/\\");
	string fname = (slash == string::npos) ? path : path.substr(slash + 1);
	dir = (slash == string::npos) ? string() : path.substr(0, slash);
	size_t dot = fname.find_last_of('.');
	if (dot == string::npos || dot == 0) {
		stem = fname;
		ext = string();
	} else {
		stem = fname.substr(0, dot);
		ext = fname.substr(dot); // includes the leading '.'
	}
}

// Spawn without a shell: filenames are passed as literal arguments.
static int RunCapture(const vector<string> &args, string &output) {
	output.clear();
	const size_t limit = 65536;
#ifdef _WIN32
	// CreateProcess takes a single command line. Quote arguments according to
	// the Microsoft CRT rules so spaces, quotes and backslashes stay literal.
	auto quote = [](const string &arg) {
		string result = "\"";
		size_t slashes = 0;
		for (char c : arg) {
			if (c == '\\') {
				++slashes;
				continue;
			}
			if (c == '"') {
				result.append(slashes * 2 + 1, '\\');
				result += c;
			} else {
				result.append(slashes, '\\');
				result += c;
			}
			slashes = 0;
		}
		result.append(slashes * 2, '\\');
		result += '"';
		return result;
	};
	string command;
	for (const auto &arg : args) {
		if (!command.empty())
			command += ' ';
		command += quote(arg);
	}
	SECURITY_ATTRIBUTES sa = {sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
	HANDLE read_pipe = nullptr, write_pipe = nullptr;
	if (!CreatePipe(&read_pipe, &write_pipe, &sa, 0))
		throw IOException("to_pdf: failed to create process pipe");
	SetHandleInformation(read_pipe, HANDLE_FLAG_INHERIT, 0);
	STARTUPINFOA startup = {};
	startup.cb = sizeof(startup);
	startup.dwFlags = STARTF_USESTDHANDLES;
	startup.hStdOutput = write_pipe;
	startup.hStdError = write_pipe;
	startup.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
	PROCESS_INFORMATION process = {};
	std::vector<char> mutable_command(command.begin(), command.end());
	mutable_command.push_back('\0');
	BOOL started = CreateProcessA(args[0].c_str(), mutable_command.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW,
	                              nullptr, nullptr, &startup, &process);
	CloseHandle(write_pipe);
	if (!started) {
		CloseHandle(read_pipe);
		throw IOException("to_pdf: failed to spawn converter");
	}
	auto deadline = std::chrono::steady_clock::now() + std::chrono::minutes(2);
	char buf[4096];
	DWORD status = STILL_ACTIVE;
	while (status == STILL_ACTIVE) {
		DWORD available = 0;
		if (PeekNamedPipe(read_pipe, nullptr, 0, nullptr, &available, nullptr) && available) {
			DWORD n = 0;
			if (ReadFile(read_pipe, buf, std::min<DWORD>(available, sizeof(buf)), &n, nullptr) && output.size() < limit)
				output.append(buf, std::min(static_cast<size_t>(n), limit - output.size()));
		}
		GetExitCodeProcess(process.hProcess, &status);
		if (std::chrono::steady_clock::now() >= deadline && status == STILL_ACTIVE) {
			TerminateProcess(process.hProcess, 1);
			WaitForSingleObject(process.hProcess, INFINITE);
			CloseHandle(read_pipe);
			CloseHandle(process.hThread);
			CloseHandle(process.hProcess);
			throw IOException("to_pdf: converter conversion timed out after 120 seconds");
		}
		if (status == STILL_ACTIVE)
			WaitForSingleObject(process.hProcess, 20);
	}
	DWORD available = 0;
	while (PeekNamedPipe(read_pipe, nullptr, 0, nullptr, &available, nullptr) && available) {
		DWORD n = 0;
		if (!ReadFile(read_pipe, buf, std::min<DWORD>(available, sizeof(buf)), &n, nullptr) || !n)
			break;
		if (output.size() < limit)
			output.append(buf, std::min(static_cast<size_t>(n), limit - output.size()));
	}
	CloseHandle(read_pipe);
	CloseHandle(process.hThread);
	CloseHandle(process.hProcess);
	return static_cast<int>(status);
#else
	int fds[2];
	if (pipe(fds) != 0)
		throw IOException("to_pdf: failed to create process pipe");
	std::vector<char *> argv;
	for (const auto &arg : args)
		argv.push_back(const_cast<char *>(arg.c_str()));
	argv.push_back(nullptr);
	pid_t child = fork();
	if (child < 0) {
		close(fds[0]);
		close(fds[1]);
		throw IOException("to_pdf: failed to spawn converter");
	}
	if (child == 0) {
		close(fds[0]);
		dup2(fds[1], STDOUT_FILENO);
		dup2(fds[1], STDERR_FILENO);
		close(fds[1]);
		execvp(argv[0], argv.data());
		_exit(127);
	}
	close(fds[1]);
	auto deadline = std::chrono::steady_clock::now() + std::chrono::minutes(2);
	char buf[4096];
	for (;;) {
		if (std::chrono::steady_clock::now() >= deadline) {
			kill(child, SIGKILL);
			while (waitpid(child, nullptr, 0) < 0 && errno == EINTR) {
			}
			close(fds[0]);
			throw IOException("to_pdf: converter conversion timed out after 120 seconds");
		}
		struct pollfd pfd = {fds[0], POLLIN | POLLHUP, 0};
		int ready = poll(&pfd, 1, 100);
		if (ready < 0 && errno == EINTR)
			continue;
		if (ready < 0) {
			kill(child, SIGKILL);
			waitpid(child, nullptr, 0);
			close(fds[0]);
			throw IOException("to_pdf: process output failed");
		}
		if (!ready)
			continue;
		ssize_t n = read(fds[0], buf, sizeof(buf));
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			break;
		if (output.size() < limit)
			output.append(buf, std::min(static_cast<size_t>(n), limit - output.size()));
	}
	close(fds[0]);
	int status = 0;
	for (;;) {
		pid_t done = waitpid(child, &status, WNOHANG);
		if (done == child)
			break;
		if (done < 0 && errno != EINTR)
			throw IOException("to_pdf: failed waiting for converter");
		if (std::chrono::steady_clock::now() >= deadline) {
			kill(child, SIGKILL);
			while (waitpid(child, nullptr, 0) < 0 && errno == EINTR) {
			}
			throw IOException("to_pdf: converter conversion timed out after 120 seconds");
		}
		poll(nullptr, 0, 50);
	}
	return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
#endif
}

// Convert `input_path` to a PDF written at `output_path`, returning output_path.
// LibreOffice cannot name its output directly (it writes
// <outdir>/<input-stem>.pdf), so we convert into a unique temp outdir and then
// move the produced file to `output_path`. A unique per-call user-profile dir
// avoids the "another LibreOffice instance is running" lock.
static string ConvertWithLibreOffice(const string &input_path, const string &output_path) {
	{
		std::ifstream input_check(input_path.c_str(), std::ios::binary);
		if (!input_check.good()) {
			throw IOException("to_pdf: input file '%s' does not exist or is not readable", input_path);
		}
	}
	string soffice = ResolveLibreOffice();

#ifdef _WIN32
	const char sep = '\\';
#else
	const char sep = '/';
#endif
	string base = TempDir();
	string unique = BaseUUID::ToString(UUID::GenerateRandomUUID());
	string profile_dir = base + sep + "to_pdf_profile_" + unique;
	string out_dir = base + sep + "to_pdf_out_" + unique;
	TempDirGuard profile_guard(profile_dir);
	TempDirGuard out_guard(out_dir);

	// Percent-encode the profile path for the file URI (including spaces).
#ifdef _WIN32
	string profile_uri = "file:///";
#else
	string profile_uri = "file://";
#endif
	const char *hex = "0123456789ABCDEF";
	for (unsigned char c : profile_dir) {
#ifdef _WIN32
		if (c == '\\') {
			profile_uri += '/';
			continue;
		}
		if (c == ':') {
			profile_uri += ':';
			continue;
		}
#endif
		if (std::isalnum(c) || c == '/' || c == '-' || c == '_' || c == '.' || c == '~')
			profile_uri += c;
		else {
			profile_uri += '%';
			profile_uri += hex[c >> 4];
			profile_uri += hex[c & 15];
		}
	}
	vector<string> args {soffice,        "--headless", "-env:UserInstallation=" + profile_uri,
	                     "--convert-to", "pdf",        "--outdir",
	                     out_dir,        input_path};
	string captured;
	int rc = RunCapture(args, captured);
	if (rc != 0)
		throw IOException("to_pdf: LibreOffice failed with exit status %d: %s", rc,
		                  captured.empty() ? "(no output)" : captured);

	// LibreOffice names the output <out_dir>/<input-stem>.pdf.
	string in_dir, in_stem, in_ext;
	SplitPath(input_path, in_dir, in_stem, in_ext);
	string produced = out_dir + sep + in_stem + ".pdf";

	std::ifstream check(produced, std::ios::binary);
	if (!check.good()) {
		throw IOException("to_pdf: LibreOffice did not produce a PDF for '%s' (exit status %d). soffice output: %s",
		                  input_path, rc, captured.empty() ? "(none)" : captured);
	}

	// Validate the produced file starts with the PDF magic bytes; fail loud
	// otherwise (mirrors the PNG-magic check in pdf_render(format: 'svg')).
	char magic[5] = {0};
	check.read(magic, 5);
	check.close();
	if (string(magic, 5) != "%PDF-") {
		throw IOException("to_pdf: the file LibreOffice produced for '%s' is not a valid PDF (missing %%PDF- header)",
		                  input_path);
	}

	// Copy into a same-directory staging file before atomically replacing the destination.
	AtomicPdfOutput staged(output_path);
	std::ifstream src(produced, std::ios::binary);
	std::ofstream dst(staged.TempPath(), std::ios::binary | std::ios::trunc);
	if (!src || !dst)
		throw IOException("to_pdf: could not write converted PDF to '%s'", output_path);
	dst << src.rdbuf();
	dst.close();
	if (!dst || src.bad())
		throw IOException("to_pdf: failed writing converted PDF to '%s'", output_path);
	staged.Commit();

	return output_path;
}

#ifdef __APPLE__
static bool OfficeApplicationInstalled(const string &bundle_id) {
	CFStringRef identifier = CFStringCreateWithCString(nullptr, bundle_id.c_str(), kCFStringEncodingUTF8);
	if (!identifier)
		return false;
	CFArrayRef urls = LSCopyApplicationURLsForBundleIdentifier(identifier, nullptr);
	CFRelease(identifier);
	bool installed = false;
	if (urls) {
		for (CFIndex i = 0; i < CFArrayGetCount(urls); ++i) {
			auto url = static_cast<CFURLRef>(CFArrayGetValueAtIndex(urls, i));
			if (CFURLResourceIsReachable(url, nullptr)) {
				installed = true;
				break;
			}
		}
	}
	if (urls)
		CFRelease(urls);
	return installed;
}

static void ConvertWithMacApplication(const pdf_office::Application &app, const string &input_path,
                                      const string &output_path) {
	// Opening a private copy avoids touching or closing an existing user document.
	string unique = BaseUUID::ToString(UUID::GenerateRandomUUID());
	string workspace = TempDir() + "/to_pdf_native_" + unique;
	TempDirGuard guard(workspace);
	string dir, stem, ext;
	SplitPath(input_path, dir, stem, ext);
	string private_input = workspace + "/" + unique + ext;
	string captured;
	if (RunCapture({"/usr/bin/ditto", input_path, private_input}, captured) != 0)
		throw IOException("could not copy conversion input: %s", captured);
	string produced = workspace + "/export.pdf";
	int rc = RunCapture({"/usr/bin/osascript", "-e", pdf_office::Script(app), "--", private_input, produced}, captured);
	if (rc != 0)
		throw IOException("export failed (status %d): %s", rc, captured);
	std::ifstream src(produced, std::ios::binary);
	char magic[5] = {};
	src.read(magic, sizeof(magic));
	if (!src || string(magic, sizeof(magic)) != "%PDF-")
		throw IOException("export did not produce a PDF");
	src.seekg(0);
	AtomicPdfOutput staged(output_path);
	std::ofstream dst(staged.TempPath(), std::ios::binary | std::ios::trunc);
	if (!dst)
		throw IOException("could not stage converted PDF");
	dst << src.rdbuf();
	dst.close();
	if (!dst || src.bad())
		throw IOException("failed writing converted PDF");
	staged.Commit();
}
#endif

static string ConvertToPdf(const string &input_path, const string &output_path) {
	PdfOpsCheckInOut("to_pdf", input_path, output_path);
#ifdef __APPLE__
	struct stat info;
	if (stat(input_path.c_str(), &info) != 0)
		throw IOException("to_pdf: input file '%s' does not exist or is not readable", input_path);
	string dir, stem, ext;
	SplitPath(input_path, dir, stem, ext);
	try {
		pdf_office::Convert(
		    pdf_office::Applications(ext),
		    [&](const pdf_office::Application &app) {
			    if (!OfficeApplicationInstalled(app.bundle_id))
				    return false;
			    ConvertWithMacApplication(app, input_path, output_path);
			    return true;
		    },
		    [&]() { ConvertWithLibreOffice(input_path, output_path); });
	} catch (const std::exception &error) {
		throw IOException("to_pdf: conversion failed: %s", error.what());
	}
	return output_path;
#else
	return ConvertWithLibreOffice(input_path, output_path);
#endif
}

// Default output path: the input path with its extension swapped to `.pdf`.
static string DefaultPdfOutput(const string &input_path) {
	string dir, stem, ext;
	SplitPath(input_path, dir, stem, ext);
#ifdef _WIN32
	const char sep = '\\';
#else
	const char sep = '/';
#endif
	string out = dir.empty() ? stem : (dir + sep + stem);
	out += ".pdf";
	return out;
}

static void ToPdfFun(DataChunk &args, ExpressionState &state, Vector &result) {
	PdfCheckProcessAccess(state.GetContext());
	UnaryExecutor::Execute<string_t, string_t>(args.data[0], result, args.size(), [&](string_t in) {
		string input_path = in.GetString();
		PdfCheckAccess(state.GetContext(), input_path);
		PdfCheckAccess(state.GetContext(), DefaultPdfOutput(input_path));
		return StringVector::AddString(result, ConvertToPdf(input_path, DefaultPdfOutput(input_path)));
	});
}

static void ToPdfOutFun(DataChunk &args, ExpressionState &state, Vector &result) {
	PdfCheckProcessAccess(state.GetContext());
	PdfCheckPairArgs(state.GetContext(), args);
	BinaryExecutor::Execute<string_t, string_t, string_t>(
	    args.data[0], args.data[1], result, args.size(), [&](string_t in, string_t out) {
		    return StringVector::AddString(result, ConvertToPdf(in.GetString(), out.GetString()));
	    });
}

void RegisterToPdf(PdfRegistry &registry) {
	ScalarFunctionSet to_pdf_set("to_pdf");
	to_pdf_set.AddFunction(ScalarFunction({LogicalType::VARCHAR}, LogicalType::VARCHAR, ToPdfFun));
	to_pdf_set.AddFunction(
	    ScalarFunction({LogicalType::VARCHAR, LogicalType::VARCHAR}, LogicalType::VARCHAR, ToPdfOutFun));
	registry.RegisterVolatile(to_pdf_set);
}

} // namespace pdf
} // namespace duckdb
