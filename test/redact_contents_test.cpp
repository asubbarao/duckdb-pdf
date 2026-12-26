// Nothing of a word under a box is left in the file, also not in the contents of pages and pictures.
//
// The SQL tests see the text a page shows and the objects of the file as JSON, which leaves out what is in the
// streams. A word stayed there in a comment. test/data/gen_redact_hiding_places.py has the places. Run from the
// repository root (`make test` does), after the build.
#include "duckdb.hpp"

#include <zlib.h>

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>

static bool failed = false;

static void Expect(bool condition, const std::string &what) {
	std::cout << (condition ? "ok   " : "FAIL ") << what << "\n";
	failed = failed || !condition;
}

static std::string ReadFile(const std::string &path) {
	std::ifstream file(path, std::ios::binary);
	return std::string(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
}

// What the stream that starts here holds, or nothing when it is not compressed.
static std::string Inflate(const char *data, size_t size) {
	std::string result;
	z_stream stream = {};
	if (inflateInit(&stream) != Z_OK) {
		return result;
	}
	stream.next_in = reinterpret_cast<Bytef *>(const_cast<char *>(data));
	stream.avail_in = static_cast<uInt>(size);
	char buffer[4096];
	int status = Z_OK;
	while (status == Z_OK) {
		stream.next_out = reinterpret_cast<Bytef *>(buffer);
		stream.avail_out = sizeof(buffer);
		status = inflate(&stream, Z_NO_FLUSH);
		result.append(buffer, sizeof(buffer) - stream.avail_out);
	}
	inflateEnd(&stream);
	return result;
}

// The file as it is, and all its streams unpacked.
static std::string Everything(const std::string &path) {
	const std::string file = ReadFile(path);
	std::string result = file;
	const std::string start = "stream\n";
	for (size_t at = file.find(start); at != std::string::npos; at = file.find(start, at + 1)) {
		const size_t from = at + start.size();
		result += Inflate(file.data() + from, file.size() - from) + "\n";
	}
	return result;
}

static bool Contains(const std::string &text, const std::string &part) {
	return text.find(part) != std::string::npos;
}

int main() {
	const std::string input = "test/data/redact_hiding_places.pdf";
	const std::string output = "redact_contents_test.pdf";
	duckdb::DuckDB db(nullptr);
	duckdb::Connection con(db);
	auto loaded = con.Query("LOAD pdf");
	Expect(!loaded->HasError(), "LOAD pdf");
	Expect(Contains(Everything(input), "% ZQTEXT"), "the input has the word in a comment");
	for (const std::string method : {"text", "image"}) {
		auto result =
		    con.Query("SELECT method FROM pdf_redact('" + input + "', '" + output +
		              "', [{page: 1, x: 139, y: 697, w: 48, h: 16}], method := '" + method + "') WHERE redacted");
		std::string methods;
		if (!result->HasError()) {
			for (auto &row : *result) {
				methods += row.GetValue<std::string>(0);
			}
		}
		Expect(methods == method, "page 1 is redacted as " + method + " " + result->GetError());
		const auto left = Everything(output);
		Expect(!Contains(left, "ZQ") && !Contains(left, "5A51") && !Contains(left, "5a51"),
		       "nothing is left of the word");
		Expect(Contains(left, "KEEPPAGE"), "the streams were unpacked, and page 2 has its text");
		if (method == "text") {
			Expect(Contains(left, "/Indexed /RGB 0 "), "the small picture keeps its colors");
		}
		std::remove(output.c_str());
	}
	return failed ? 1 : 0;
}
