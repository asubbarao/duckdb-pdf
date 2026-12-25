// Shared by every module: the Poppler lock, UTF-8 and vector output helpers.
#include "pdf_common.hpp"

#include "utf8proc_wrapper.hpp"

namespace duckdb {
namespace pdf {

bool LayoutIsAuto(const string &s) {
	return StringUtil::Lower(s) == "auto";
}

void ValidateLayout(const string &s, const string &function) {
	auto l = StringUtil::Lower(s);
	if (l != "auto" && l != "physical" && l != "reading" && l != "raw") {
		throw InvalidInputException("%s: layout must be one of ['auto', 'physical', 'reading', 'raw'], not '%s'",
		                            function, s);
	}
}

poppler::page::text_layout_enum LayoutFromString(const string &s, bool parse_tables, const string &function) {
	if (parse_tables) {
		// physical layout preserves column alignment — the portable approximation of
		// poppler core's table mode (true cell extraction is a core-engine follow-up).
		return poppler::page::physical_layout;
	}
	ValidateLayout(s, function);
	auto l = StringUtil::Lower(s);
	if (l == "physical") {
		return poppler::page::physical_layout;
	}
	if (l == "raw") {
		return poppler::page::raw_order_layout;
	}
	// 'auto' never gets here — callers test LayoutIsAuto first and run the
	// geometry engine. It maps to 'reading' so a caller that has no word list
	// still returns text rather than nothing.
	return poppler::page::non_raw_non_physical_layout; // 'reading'
}

std::recursive_mutex &PopplerMutex() {
	static std::recursive_mutex m;
	return m;
}

string UStringToUtf8(const poppler::ustring &u) {
	poppler::byte_array b = u.to_utf8();
	return string(b.begin(), b.end());
}

string PopplerPageText(const poppler::page &page, poppler::page::text_layout_enum layout) {
	const string text = UStringToUtf8(page.text(poppler::rectf(), layout));
	string out;
	out.reserve(text.size());
	for (size_t i = 0; i < text.size(); i++) {
		if (text[i] == '\r' && i + 1 < text.size() && text[i + 1] == '\n') {
			continue;
		}
		out.push_back(text[i]);
	}
	return out;
}

int64_t Utf8CodepointCount(const string &text) {
	int64_t count = 0;
	for (unsigned char c : text) {
		if ((c & 0xC0) != 0x80) {
			count++;
		}
	}
	return count;
}

string ValidUtf8(const string &text) {
	string valid;
	for (size_t pos = 0; pos < text.size();) {
		const auto byte = static_cast<unsigned char>(text[pos]);
		const size_t length = byte < 0x80 ? 1 : byte < 0xE0 ? 2 : byte < 0xF0 ? 3 : 4;
		if (length <= text.size() - pos && Utf8Proc::IsValid(text.data() + pos, length)) {
			valid.append(text, pos, length);
			pos += length;
			continue;
		}
		if (byte < 0xA0) {
			valid += "\xEF\xBF\xBD"; // U+FFFD: Latin-1 has only control characters here
		} else {
			valid += static_cast<char>(0xC0 | (byte >> 6));
			valid += static_cast<char>(0x80 | (byte & 0x3F));
		}
		pos++;
	}
	return valid;
}

void OutString(Vector &v, idx_t row, const string &s) {
	auto &out = FlatVector::GetDataMutable<string_t>(v)[row];
	if (Utf8Proc::IsValid(s.data(), s.size())) {
		out = StringVector::AddString(v, s);
	} else {
		out = StringVector::AddString(v, ValidUtf8(s));
	}
}

void OutStringNull(Vector &v, idx_t row) {
	FlatVector::SetNull(v, row, true);
}

void OutStringOrNull(Vector &v, idx_t row, const string &s) {
	if (s.empty()) {
		OutStringNull(v, row);
	} else {
		OutString(v, row, s);
	}
}

void OutInt32(Vector &v, idx_t row, int32_t x) {
	FlatVector::GetDataMutable<int32_t>(v)[row] = x;
}

void OutInt64(Vector &v, idx_t row, int64_t x) {
	FlatVector::GetDataMutable<int64_t>(v)[row] = x;
}

void OutDouble(Vector &v, idx_t row, double x) {
	FlatVector::GetDataMutable<double>(v)[row] = x;
}

void OutBool(Vector &v, idx_t row, bool x) {
	FlatVector::GetDataMutable<bool>(v)[row] = x;
}

void OutDoubleNull(Vector &v, idx_t row) {
	FlatVector::SetNull(v, row, true);
}

void OutInt32Null(Vector &v, idx_t row) {
	FlatVector::SetNull(v, row, true);
}

void OutInt64Null(Vector &v, idx_t row) {
	FlatVector::SetNull(v, row, true);
}

static void OutTimestamp(Vector &v, idx_t row, timestamp_t t) {
	FlatVector::GetDataMutable<timestamp_t>(v)[row] = t;
}

static void OutTimestampNull(Vector &v, idx_t row) {
	FlatVector::SetNull(v, row, true);
}

void OutBlob(Vector &v, idx_t row, const string &bytes) {
	FlatVector::GetDataMutable<string_t>(v)[row] =
	    StringVector::AddStringOrBlob(v, string_t(bytes.data(), static_cast<uint32_t>(bytes.size())));
}

void OutDateOrNull(Vector &v, idx_t row, time_t t) {
	if (t <= 0) {
		OutTimestampNull(v, row);
	} else {
		OutTimestamp(v, row, Timestamp::FromEpochSeconds((int64_t)t));
	}
}

string TrimPdfPageText(string s) {
	size_t start = 0;
	while (start < s.size()) {
		const unsigned char c = static_cast<unsigned char>(s[start]);
		if (c != ' ' && c != '\t' && c != '\n' && c != '\r' && c != '\f' && c != '\v') {
			break;
		}
		start++;
	}
	size_t end = s.size();
	while (end > start) {
		const unsigned char c = static_cast<unsigned char>(s[end - 1]);
		if (c != ' ' && c != '\t' && c != '\n' && c != '\r' && c != '\f' && c != '\v') {
			break;
		}
		end--;
	}
	if (start == 0 && end == s.size()) {
		return s;
	}
	return s.substr(start, end - start);
}

double Median(std::vector<double> v) {
	if (v.empty()) {
		return 0.0;
	}
	std::sort(v.begin(), v.end());
	size_t m = v.size() / 2;
	if (v.size() % 2 == 1) {
		return v[m];
	}
	return 0.5 * (v[m - 1] + v[m]);
}

string QuotedList(const vector<string> &items) {
	return "'" + StringUtil::Join(items, "', '") + "'";
}

} // namespace pdf
} // namespace duckdb
