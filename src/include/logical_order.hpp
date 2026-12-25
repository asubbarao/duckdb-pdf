// Right-to-left text: from the order it stands on the page to the order it is typed.
#pragma once

#include "page_reader.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace duckdb {
namespace pdf_page {

// Whether a character is Hebrew, Arabic or of another script written to the left.
bool RunsToTheLeft(uint32_t character);

// Whether a character is written over or under the one before it.
bool IsMark(uint32_t character);

bool IsUtf8(const std::string &text);

// A PDF places letters; it does not say in which order they are read, and Poppler lists
// the letters of a word from left to right. For Hebrew and Arabic that is backwards. This
// puts the text of every word into the order it was typed, replaces the letter shapes of
// Arabic fonts by the letters, and sets right_to_left and turned_run, by which a line's
// words are sorted. Pages without right-to-left letters are left as they are.
void ToLogicalOrder(std::vector<Word> &words);

} // namespace pdf_page
} // namespace duckdb
