// Every file the extension writes has the permissions any other program's
// would.
//
// Outputs are staged beside their destination and renamed onto it. The staging
// file came from mkstemp, which makes it 0600 whatever the umask, so nobody but
// the owner could read the result. Run from the repository root (`make test`
// does), after the build.
#include "duckdb.hpp"

#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <string>

#ifndef _WIN32
#include <sys/stat.h>
#include <unistd.h>

static bool failed = false;

static void Run(duckdb::Connection &con, const std::string &sql) {
	auto result = con.Query(sql);
	if (result->HasError()) {
		std::cout << "FAIL " << sql << "\n  " << result->GetError() << "\n";
		failed = true;
	}
}

static void ExpectMode(const std::string &path, int expected) {
	struct stat info;
	const int mode = stat(path.c_str(), &info) == 0 ? static_cast<int>(info.st_mode & 0777) : -1;
	const bool ok = mode == expected;
	char line[64];
	snprintf(line, sizeof(line), "%s mode %o, expected %o: ", ok ? "ok  " : "FAIL", static_cast<unsigned>(mode),
	         static_cast<unsigned>(expected));
	std::cout << line << path << "\n";
	failed = failed || !ok;
}
#endif

int main() {
#ifdef _WIN32
	std::cout << "skip: POSIX only\n";
	return 0;
#else
	char pattern[] = "/tmp/pdf_permissions_XXXXXX";
	if (!mkdtemp(pattern)) {
		std::cout << "FAIL mkdtemp\n";
		return 1;
	}
	const std::string dir = std::string(pattern) + "/";
	umask(022);

	{
		duckdb::DuckDB db(nullptr);
		duckdb::Connection con(db);
		Run(con, "LOAD pdf");
		Run(con, "SELECT write_pdf('hello', '" + dir + "written.pdf')");
		ExpectMode(dir + "written.pdf", 0644);
		Run(con, "COPY (SELECT 'hello' AS t) TO '" + dir + "copied.pdf' (FORMAT pdf)");
		ExpectMode(dir + "copied.pdf", 0644);
		Run(con, "SELECT pdf_merge(['" + dir + "written.pdf', '" + dir + "copied.pdf'], '" + dir + "merged.pdf')");
		ExpectMode(dir + "merged.pdf", 0644);
		// pdf_split stages its pages in the qpdf sources.
		Run(con, "SELECT * FROM pdf_split('" + dir + "merged.pdf', '" + pattern + "')");
		ExpectMode(dir + "merged_p1.pdf", 0644);
		ExpectMode(dir + "merged_p2.pdf", 0644);

		// The umask decides, not a fixed mode.
		umask(027);
		Run(con, "SELECT write_pdf('hello', '" + dir + "group.pdf')");
		ExpectMode(dir + "group.pdf", 0640);
		umask(022);

		// A file that is replaced keeps its permissions, whether they are fewer or
		// more.
		for (const int mode : {0600, 0400, 0664}) {
			chmod((dir + "written.pdf").c_str(), static_cast<mode_t>(mode));
			Run(con, "SELECT write_pdf('again', '" + dir + "written.pdf')");
			ExpectMode(dir + "written.pdf", mode);
		}
	}
	for (const char *name :
	     {"written.pdf", "copied.pdf", "merged.pdf", "merged_p1.pdf", "merged_p2.pdf", "group.pdf"}) {
		std::remove((dir + name).c_str());
	}
	// Fails when a staging file was left behind.
	if (rmdir(pattern) != 0) {
		std::cout << "FAIL something was left in " << pattern << "\n";
		failed = true;
	}
	return failed ? 1 : 0;
#endif
}
