// Right-to-left text: the Unicode bidirectional algorithm (UAX #9) turned round.
//
// The algorithm says where each letter of a typed line goes on the page. Here the places
// are known and the typed line is wanted. That has no single answer in general (a number
// beside a Latin word can have been typed on either side of it), so where two typed lines
// look the same, the one with the fewest changes of direction is chosen.
#include "logical_order.hpp"

#include "utf8proc.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace duckdb {
namespace pdf_page {

namespace {

// Words further apart than this many times the type size, such as those of two columns or
// table cells, are not parts of one phrase.
constexpr double MAX_PHRASE_GAP = 1.5;
// Words whose baselines are closer than this part of the type size stand on one line.
constexpr double MAX_BASELINE_SHIFT = 0.35;

enum class Direction : uint8_t { LEFT_TO_RIGHT, RIGHT_TO_LEFT, NUMBER, MARK, NEUTRAL };

struct Character {
	int32_t code = 0;
	int32_t word = -1; // -1 for the space between two words
	Direction direction = Direction::NEUTRAL;
	int32_t run = -1; // the run of the other direction it belongs to
};

utf8proc_bidi_class_t BidiClass(int32_t code) {
	return static_cast<utf8proc_bidi_class_t>(utf8proc_get_property(code)->bidi_class);
}

bool IsRightToLeft(int32_t code) {
	const auto bidi = BidiClass(code);
	return bidi == UTF8PROC_BIDI_CLASS_R || bidi == UTF8PROC_BIDI_CLASS_AL;
}

Direction DirectionOf(int32_t code) {
	switch (BidiClass(code)) {
	case UTF8PROC_BIDI_CLASS_L:
		return Direction::LEFT_TO_RIGHT;
	case UTF8PROC_BIDI_CLASS_R:
	case UTF8PROC_BIDI_CLASS_AL:
		return Direction::RIGHT_TO_LEFT;
	case UTF8PROC_BIDI_CLASS_EN:
	case UTF8PROC_BIDI_CLASS_AN:
		return Direction::NUMBER;
	case UTF8PROC_BIDI_CLASS_NSM:
		return Direction::MARK;
	default:
		return Direction::NEUTRAL;
	}
}

std::vector<int32_t> Decode(const std::string &text) {
	std::vector<int32_t> codes;
	const auto *bytes = reinterpret_cast<const utf8proc_uint8_t *>(text.data());
	auto left = static_cast<utf8proc_ssize_t>(text.size());
	while (left > 0) {
		utf8proc_int32_t code = 0;
		const auto used = utf8proc_iterate(bytes, left, &code);
		if (used <= 0) {
			return {}; // not text we can turn
		}
		codes.push_back(code);
		bytes += used;
		left -= used;
	}
	return codes;
}

void AppendCode(std::string &text, int32_t code) {
	utf8proc_uint8_t bytes[4];
	const auto length = utf8proc_encode_char(code, bytes);
	text.append(reinterpret_cast<const char *>(bytes), static_cast<size_t>(length));
}

// Arabic fonts have a glyph for each shape a letter takes in a word, and Hebrew ones for
// letters with their points. Text holds the letters.
bool IsPresentationForm(int32_t code) {
	return (code >= 0xFB1D && code <= 0xFDFF) || (code >= 0xFE70 && code <= 0xFEFC);
}

void AppendLetters(std::string &text, int32_t code) {
	if (!IsPresentationForm(code)) {
		AppendCode(text, code);
		return;
	}
	utf8proc_int32_t letters[32];
	int last_boundclass = 0;
	const auto count = utf8proc_decompose_char(
	    code, letters, 32, static_cast<utf8proc_option_t>(UTF8PROC_DECOMPOSE | UTF8PROC_COMPAT), &last_boundclass);
	if (count <= 0 || count > 32) {
		AppendCode(text, code);
		return;
	}
	for (utf8proc_ssize_t i = 0; i < count; i++) {
		if (letters[i] != ' ') { // the carrier of a mark that stands alone
			AppendCode(text, letters[i]);
		}
	}
}

int32_t Mirrored(int32_t code) {
	switch (code) {
	case '(':
		return ')';
	case ')':
		return '(';
	case '[':
		return ']';
	case ']':
		return '[';
	case '{':
		return '}';
	case '}':
		return '{';
	case '<':
		return '>';
	case '>':
		return '<';
	case 0xAB:
		return 0xBB;
	case 0xBB:
		return 0xAB;
	default:
		return code;
	}
}

// The place of a word along its line and across it, for any rotation.
struct Place {
	double start;
	double end;
	double baseline;
};

Place PlaceOf(const Word &word) {
	switch (word.rotation & 3) {
	case 1:
		return {word.y0, word.y1, -word.baseline};
	case 2:
		return {-word.x1, -word.x0, -word.baseline};
	case 3:
		return {-word.y1, -word.y0, word.baseline};
	default:
		return {word.x0, word.x1, word.baseline};
	}
}

class PageOrder {
public:
	explicit PageOrder(std::vector<Word> &words) : words(words) {
		codes.reserve(words.size());
		for (const auto &word : words) {
			codes.push_back(Decode(word.text));
			places.push_back(PlaceOf(word));
		}
	}

	void Run() {
		CountPage();
		if (right_to_left_letters == 0) {
			return;
		}
		std::vector<size_t> order(words.size());
		for (size_t i = 0; i < order.size(); i++) {
			order[i] = i;
		}
		std::sort(order.begin(), order.end(), [&](size_t a, size_t b) {
			if (words[a].rotation != words[b].rotation) {
				return words[a].rotation < words[b].rotation;
			}
			return places[a].baseline < places[b].baseline;
		});
		for (size_t begin = 0; begin < order.size();) {
			size_t end = begin + 1;
			while (end < order.size() && SameLine(order[end - 1], order[end])) {
				end++;
			}
			std::vector<size_t> line(order.begin() + static_cast<std::ptrdiff_t>(begin),
			                         order.begin() + static_cast<std::ptrdiff_t>(end));
			OrderLine(line);
			begin = end;
		}
		Write();
	}

private:
	void CountPage() {
		size_t marks_before = 0, marks_after = 0;
		for (const auto &word : codes) {
			for (const int32_t code : word) {
				right_to_left_letters += IsRightToLeft(code);
				left_to_right_letters += BidiClass(code) == UTF8PROC_BIDI_CLASS_L;
			}
			if (!word.empty() && std::any_of(word.begin(), word.end(), IsRightToLeft)) {
				marks_before += DirectionOf(word.front()) == Direction::MARK;
				marks_after += DirectionOf(word.back()) == Direction::MARK;
			}
		}
		letters_before_marks = marks_after > marks_before;
	}

	bool SameLine(size_t a, size_t b) const {
		const double size = std::max(words[a].font_size, words[b].font_size);
		return words[a].rotation == words[b].rotation &&
		       std::fabs(places[a].baseline - places[b].baseline) <= MAX_BASELINE_SHIFT * size;
	}

	void OrderLine(std::vector<size_t> &line) {
		std::sort(line.begin(), line.end(), [&](size_t a, size_t b) { return places[a].start < places[b].start; });
		for (size_t begin = 0; begin < line.size();) {
			size_t end = begin + 1;
			while (end < line.size() &&
			       places[line[end]].start - places[line[end - 1]].end <= MAX_PHRASE_GAP * words[line[end]].font_size) {
				end++;
			}
			OrderPhrase(
			    {line.begin() + static_cast<std::ptrdiff_t>(begin), line.begin() + static_cast<std::ptrdiff_t>(end)});
			begin = end;
		}
	}

	void OrderPhrase(const std::vector<size_t> &phrase) {
		std::vector<Character> seen; // from left to right
		size_t to_left = 0, to_right = 0;
		for (const size_t word : phrase) {
			if (!seen.empty()) {
				seen.emplace_back();
			}
			for (const int32_t code : codes[word]) {
				Character character;
				character.code = code;
				character.word = static_cast<int32_t>(word);
				character.direction = DirectionOf(code);
				to_left += character.direction == Direction::RIGHT_TO_LEFT;
				to_right += character.direction == Direction::LEFT_TO_RIGHT;
				seen.push_back(character);
			}
		}
		const bool page_to_left = right_to_left_letters > left_to_right_letters;
		if (to_left == 0) {
			// Numbers of a right-to-left page keep its direction, a Latin phrase its own.
			for (const size_t word : phrase) {
				words[word].right_to_left = page_to_left && to_right == 0;
			}
			if (page_to_left && to_right == 0) {
				MarkNumbers(seen, 0, seen.size());
				Emit(seen, /*to_left=*/true);
			}
			return;
		}
		const bool line_to_left = page_to_left || to_left > to_right;
		for (const size_t word : phrase) {
			words[word].right_to_left = line_to_left;
		}
		if (line_to_left) {
			MarkLeftToRightRuns(seen);
		} else {
			MarkRightToLeftRuns(seen);
		}
		Emit(seen, line_to_left);
	}

	static bool IsText(const Character &c) {
		return c.direction == Direction::LEFT_TO_RIGHT || c.direction == Direction::NUMBER;
	}

	// The Latin words and the numbers inside a right-to-left phrase.
	void MarkLeftToRightRuns(std::vector<Character> &seen) {
		for (size_t begin = 0; begin < seen.size();) {
			if (seen[begin].direction == Direction::RIGHT_TO_LEFT) {
				begin++;
				continue;
			}
			size_t end = begin;
			while (end < seen.size() && seen[end].direction != Direction::RIGHT_TO_LEFT) {
				end++;
			}
			size_t first = begin;
			while (first < end && seen[first].direction != Direction::LEFT_TO_RIGHT) {
				first++;
			}
			MarkNumbers(seen, begin, first);
			if (first < end) {
				// Everything after a Latin letter up to the last letter or digit reads on.
				size_t last = end;
				while (!IsText(seen[last - 1])) {
					last--;
				}
				last = std::max(last, ClosingBracket(seen, first, last, end));
				MarkRun(seen, first, last);
			}
			begin = end;
		}
	}

	// A bracket opened in a run and closed right after it.
	static size_t ClosingBracket(const std::vector<Character> &seen, size_t first, size_t last, size_t end) {
		int depth = 0;
		for (size_t i = first; i < last; i++) {
			depth += (seen[i].code == '(' || seen[i].code == '[') - (seen[i].code == ')' || seen[i].code == ']');
		}
		return depth > 0 && last < end && (seen[last].code == ')' || seen[last].code == ']') ? last + 1 : last;
	}

	void MarkNumbers(std::vector<Character> &seen, size_t begin, size_t end) {
		// After an Arabic letter, unlike after a Hebrew one, signs beside a number are not part of it.
		bool arabic = false;
		for (size_t i = end; i < seen.size() && !arabic; i++) {
			if (seen[i].direction == Direction::RIGHT_TO_LEFT) {
				arabic = BidiClass(seen[i].code) == UTF8PROC_BIDI_CLASS_AL;
				break;
			}
		}
		for (size_t i = begin; i > 0 && end == seen.size(); i--) {
			if (seen[i - 1].direction == Direction::RIGHT_TO_LEFT) {
				arabic = BidiClass(seen[i - 1].code) == UTF8PROC_BIDI_CLASS_AL;
				break;
			}
		}
		auto is_number = [&](size_t i) {
			return i >= begin && i < end && seen[i].direction == Direction::NUMBER;
		};
		auto is_sign = [&](size_t i) {
			return !arabic && i >= begin && i < end && seen[i].word >= 0 &&
			       BidiClass(seen[i].code) == UTF8PROC_BIDI_CLASS_ET;
		};
		for (size_t i = begin; i < end;) {
			if (!is_number(i)) {
				i++;
				continue;
			}
			size_t first = i, last = i + 1;
			while (last < end) {
				const auto bidi = seen[last].word < 0 ? UTF8PROC_BIDI_CLASS_WS : BidiClass(seen[last].code);
				const bool joins = bidi == UTF8PROC_BIDI_CLASS_CS || (!arabic && bidi == UTF8PROC_BIDI_CLASS_ES);
				if (is_number(last)) {
					last++;
				} else if (joins && is_number(last + 1)) {
					last += 2;
				} else {
					break;
				}
			}
			while (first > begin && is_sign(first - 1)) {
				first--;
			}
			while (is_sign(last)) {
				last++;
			}
			MarkRun(seen, first, last);
			i = last;
		}
	}

	// The Hebrew or Arabic phrases inside a Latin one.
	void MarkRightToLeftRuns(std::vector<Character> &seen) {
		for (size_t i = 0; i < seen.size();) {
			if (seen[i].direction != Direction::RIGHT_TO_LEFT) {
				i++;
				continue;
			}
			size_t last = i + 1;
			for (size_t k = last; k < seen.size() && seen[k].direction != Direction::LEFT_TO_RIGHT; k++) {
				if (seen[k].direction == Direction::RIGHT_TO_LEFT || seen[k].direction == Direction::MARK) {
					last = k + 1;
				}
			}
			MarkRun(seen, i, last);
			i = last;
		}
	}

	void MarkRun(std::vector<Character> &seen, size_t first, size_t last) {
		for (size_t i = first; i < last; i++) {
			seen[i].run = runs;
		}
		runs++;
	}

	// Lists the characters in the order they were typed and hands them to their words.
	void Emit(const std::vector<Character> &seen, bool to_left) {
		std::vector<Character> typed;
		typed.reserve(seen.size());
		const auto count = static_cast<std::ptrdiff_t>(seen.size());
		auto at = [&](std::ptrdiff_t i) -> const Character & {
			return seen[static_cast<size_t>(to_left ? count - 1 - i : i)];
		};
		for (std::ptrdiff_t i = 0; i < count;) {
			std::ptrdiff_t end = i + 1;
			if (at(i).run >= 0) {
				while (end < count && at(end).run == at(i).run) {
					end++;
				}
				for (std::ptrdiff_t k = end; k > i; k--) {
					typed.push_back(at(k - 1));
				}
			} else {
				typed.push_back(at(i));
			}
			i = end;
		}
		for (const auto &character : typed) {
			if (character.word >= 0) {
				phrases.push_back(character);
				const bool turned = to_left ? character.run >= 0 : character.run < 0;
				phrases.back().direction = turned ? Direction::LEFT_TO_RIGHT : Direction::RIGHT_TO_LEFT;
				if (character.run >= 0) {
					words[static_cast<size_t>(character.word)].turned_run = character.run;
				}
			}
		}
	}

	// Some programs store the bracket a reader sees, others the one that was typed. Typed
	// ones open before they close.
	bool BracketsAreMirrored() const {
		int as_stored = 0, mirrored = 0, depth = 0, mirrored_depth = 0;
		for (const auto &c : phrases) {
			if (c.direction != Direction::RIGHT_TO_LEFT) {
				continue;
			}
			const int step =
			    (c.code == '(' || c.code == '[' || c.code == 0xAB) - (c.code == ')' || c.code == ']' || c.code == 0xBB);
			depth += step;
			mirrored_depth -= step;
			if (depth < 0) {
				depth = 0;
				as_stored++;
			}
			if (mirrored_depth < 0) {
				mirrored_depth = 0;
				mirrored++;
			}
		}
		return as_stored + depth > mirrored + mirrored_depth;
	}

	void Write() {
		const bool mirrored = BracketsAreMirrored();
		std::vector<std::string> texts(words.size());
		std::vector<std::vector<int32_t>> waiting(words.size()); // marks that wait for their letter
		for (const auto &c : phrases) {
			const auto word = static_cast<size_t>(c.word);
			const bool turned = c.direction == Direction::RIGHT_TO_LEFT;
			if (turned && letters_before_marks && DirectionOf(c.code) == Direction::MARK) {
				waiting[word].insert(waiting[word].begin(), c.code);
				continue;
			}
			AppendLetters(texts[word], turned && mirrored ? Mirrored(c.code) : c.code);
			for (const int32_t mark : waiting[word]) {
				AppendCode(texts[word], mark);
			}
			waiting[word].clear();
		}
		for (size_t i = 0; i < words.size(); i++) {
			for (const int32_t mark : waiting[i]) {
				AppendCode(texts[i], mark);
			}
			if (!texts[i].empty()) {
				words[i].text = std::move(texts[i]);
			}
		}
	}

	std::vector<Word> &words;
	std::vector<std::vector<int32_t>> codes;
	std::vector<Place> places;
	std::vector<Character> phrases; // the characters of every phrase that was turned, as typed
	size_t right_to_left_letters = 0;
	size_t left_to_right_letters = 0;
	bool letters_before_marks = false; // a letter stands left of its marks, not right of them
	int32_t runs = 0;
};

} // namespace

bool RunsToTheLeft(uint32_t character) {
	return IsRightToLeft(static_cast<int32_t>(character));
}

bool IsUtf8(const std::string &text) {
	const bool is_ascii = std::all_of(text.begin(), text.end(), [](char c) { return (c & 0x80) == 0; });
	return is_ascii || !Decode(text).empty();
}

bool IsMark(uint32_t character) {
	return DirectionOf(static_cast<int32_t>(character)) == Direction::MARK;
}

void ToLogicalOrder(std::vector<Word> &words) {
	// Every right-to-left letter starts with one of these bytes in UTF-8.
	auto may_turn = [](const Word &word) {
		return std::any_of(word.text.begin(), word.text.end(), [](char c) {
			const auto byte = static_cast<unsigned char>(c);
			return (byte >= 0xD6 && byte <= 0xDF) || byte == 0xE0 || byte == 0xEF || byte == 0xF0;
		});
	};
	if (std::any_of(words.begin(), words.end(), may_turn)) {
		PageOrder(words).Run();
	}
}

} // namespace pdf_page
} // namespace duckdb
