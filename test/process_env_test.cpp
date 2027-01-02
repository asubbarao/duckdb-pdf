// Rendering a page must leave the process environment as it found it.
//
// Every child process the host starts inherits its environment. When page
// rendering set FONTCONFIG_FILE / FONTCONFIG_PATH to the extension's 14 bundled
// fonts, LibreOffice started afterwards found no other fonts and failed to
// convert. Run from the repository root (`make test` does), after the build.
#include "duckdb.hpp"

#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <sstream>
#include <string>

#ifndef _WIN32
static std::string Child(const char *command) {
	std::string out;
	FILE *pipe = popen(command, "r");
	if (!pipe) {
		return out;
	}
	char buffer[4096];
	size_t n;
	while ((n = fread(buffer, 1, sizeof(buffer), pipe)) > 0) {
		out.append(buffer, n);
	}
	pclose(pipe);
	return out;
}
#endif

int main() {
#ifdef _WIN32
	// The extension never touched the environment on Windows, and popen differs.
	std::cout << "skip: POSIX only\n";
	return 0;
#else
	// Start from neither variable set. The old code only set them when unset, so a
	// host that presets them would otherwise hide it.
	unsetenv("FONTCONFIG_FILE");
	unsetenv("FONTCONFIG_PATH");

	// A child sees what this process has set.
	const std::string before = Child("env");

	duckdb::DuckDB db(nullptr);
	duckdb::Connection con(db);
	auto load = con.Query("LOAD pdf");
	if (load->HasError()) {
		std::cout << "FAIL LOAD pdf: " << load->GetError() << "\n";
		return 1;
	}
	// Forced OCR rasterizes the page, which registers the bundled base-14 fonts.
	auto ocr = con.Query("SELECT count(*) FROM read_pdf_words('test/data/scanned.pdf', ocr := true) "
	                     "WHERE source = 'ocr'");
	if (ocr->HasError()) {
		std::cout << "FAIL OCR read: " << ocr->GetError() << "\n";
		return 1;
	}
	auto chunk = ocr->Fetch();
	const int64_t words = chunk ? chunk->GetValue(0, 0).GetValue<int64_t>() : 0;
	if (words == 0) {
		std::cout << "FAIL OCR read returned no OCR words, so no page was rendered\n";
		return 1;
	}
	std::cout << "ok   OCR read: " << words << " words\n";

	const std::string after = Child("env");
	if (before.empty() || before != after) {
		// Only what is new, since the rest may hold secrets and this ends up in a build log.
		std::cout << "FAIL the environment changed\n";
		std::istringstream lines(after);
		for (std::string line; std::getline(lines, line);) {
			if (before.find(line) == std::string::npos) {
				std::cout << "  " << line << "\n";
			}
		}
		return 1;
	}
	std::cout << "ok   the environment is the same\n";
	return 0;
#endif
}
