//===--------------------------------------------------------------------===//
// text_wrap.hpp — widths and line breaks of WinAnsi text in a one-byte font.
//
// Standard library only: the qpdf sources (C++17, no duckdb headers) include this.
//===--------------------------------------------------------------------===//
#pragma once

#include <cstdint>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace pdf_text {

// Advance widths of one WinAnsi-encoded font, in ems (multiply by the font size to get points).
struct FontWidths {
	double advance[256];

	double Of(const std::string &text) const {
		double width = 0;
		for (char c : text) {
			width += advance[static_cast<uint8_t>(c)];
		}
		return width;
	}
};

inline std::string ExpandTabs(const std::string &s) {
	std::string r;
	r.reserve(s.size() + (s.size() / 4));
	for (char c : s) {
		if (c == '\t') {
			r += "    ";
		} else {
			r.push_back(c);
		}
	}
	return r;
}

// Breaks one line at spaces, and inside a word only when the word alone is too wide.
// max_width is in ems. Runs of spaces become one.
inline std::vector<std::string> WrapLine(const FontWidths &widths, const std::string &line, double max_width) {
	std::vector<std::string> out;
	// The input is WinAnsi by this point, so byte offsets are character offsets.
	std::istringstream words(line);
	std::string word;
	std::string current;
	double current_width = 0;
	const double space = widths.advance[static_cast<uint8_t>(' ')];
	while (words >> word) {
		double width = widths.Of(word);
		if (!current.empty() && current_width + space + width <= max_width) {
			current += " " + word;
			current_width += space + width;
			continue;
		}
		if (!current.empty()) {
			out.push_back(std::move(current));
		}
		// A word wider than the page on its own: split it across lines at the width boundary. Without this it
		// runs off the page and poppler clips it on read-back, so the text is silently lost.
		size_t start = 0;
		while (width > max_width) {
			size_t end = start;
			double part = 0;
			// At least one character per line, however narrow the line is.
			do {
				part += widths.advance[static_cast<uint8_t>(word[end++])];
			} while (end < word.size() && part + widths.advance[static_cast<uint8_t>(word[end])] <= max_width);
			if (end == word.size()) {
				break;
			}
			out.push_back(word.substr(start, end - start));
			start = end;
			width -= part;
		}
		current = word.substr(start);
		current_width = width;
	}
	if (!current.empty() || out.empty()) {
		out.push_back(std::move(current));
	}
	return out;
}

} // namespace pdf_text
