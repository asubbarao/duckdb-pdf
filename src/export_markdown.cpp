// pdf_text(format: 'markdown')
#include "export_markdown.hpp"
#include "pdf_elements.hpp"

#include "duckdb/parallel/task_executor.hpp"

namespace duckdb {
namespace pdf {

namespace {

using LineIterator = std::vector<ElemLine>::const_iterator;

class ReadMarkdownPages : public BaseExecutorTask {
public:
	ReadMarkdownPages(TaskExecutor &executor, ClientContext &context, PdfElementScan &scan, const PdfOptions &opt)
	    : BaseExecutorTask(executor), context(context), scan(scan), opt(opt) {
	}
	static void Run(ClientContext &context, PdfElementScan &scan, const PdfOptions &opt) {
		scan.ReadPages(context, [&](const PdfPage &page, int page_idx) {
			return ReadElementPage(page, page_idx, opt, /*find_tables=*/true);
		});
	}
	void ExecuteTask() override {
		Run(context, scan, opt);
	}
	string TaskType() const override {
		return "ReadMarkdownPages";
	}

private:
	ClientContext &context;
	PdfElementScan &scan;
	const PdfOptions &opt;
};

//===--------------------------------------------------------------------===//
// Text with bold, italic and code
//===--------------------------------------------------------------------===//

// A run of characters in one style.
struct Span {
	string text;
	pdf_page::FontStyle style;
	bool space_before = false;
};

bool SameStyle(const pdf_page::FontStyle &a, const pdf_page::FontStyle &b) {
	return a.bold == b.bold && a.italic == b.italic && a.monospaced == b.monospaced;
}

bool HasLetterOrDigit(const string &text) {
	return std::any_of(text.begin(), text.end(), [](unsigned char c) { return isalnum(c) || c >= 0x80; });
}

bool HasLetter(const string &text) {
	return std::any_of(text.begin(), text.end(), [](unsigned char c) { return isalpha(c) || c >= 0x80; });
}

bool StartsLowerCase(const string &text) {
	utf8proc_int32_t first = 0;
	utf8proc_iterate(reinterpret_cast<const utf8proc_uint8_t *>(text.data()), UnsafeNumericCast<int64_t>(text.size()),
	                 &first);
	return utf8proc_category(first) == UTF8PROC_CATEGORY_LL;
}

// Whether a line's last hyphen divides a word that goes on in `next`. German and English
// also end a line in a hyphen that stands for a later word: "Vor- und Nachteile".
bool HyphenDividesWord(const string &line_end, const string &next) {
	const size_t hyphen = TrailingLineHyphenBytes(line_end);
	return hyphen > 0 && line_end.size() > hyphen &&
	       HasLetterOrDigit(line_end.substr(line_end.size() - hyphen - 1, 1)) && next != "und" && next != "oder" &&
	       next != "and" && next != "or";
}

// Ranges ("2018–23") and addresses are broken after a dash or a slash, which stays.
bool BreaksInsideWord(const string &line_end) {
	return (StringUtil::EndsWith(line_end, "\xE2\x80\x93") || StringUtil::EndsWith(line_end, "/")) &&
	       HasLetterOrDigit(line_end.substr(0, 1));
}

// The words of some lines, without line breaks and without the hyphens at them.
std::vector<Span> JoinLines(LineIterator line, LineIterator end) {
	std::vector<Span> words;
	for (; line != end; ++line) {
		for (size_t i = 0; i < line->words.size(); i++) {
			auto &word = line->words[i];
			bool space_before =
			    i == 0 ? !words.empty() && LayoutLinesNeedSpace(words.back().text, word.text) : word.space_before;
			if (i == 0 && !words.empty() && BreaksInsideWord(words.back().text)) {
				space_before = false;
			} else if (i == 0 && !words.empty() && HyphenDividesWord(words.back().text, word.text)) {
				space_before = false;
				if (StartsLowerCase(word.text)) {
					auto &last = words.back().text;
					last.resize(last.size() - TrailingLineHyphenBytes(last));
				}
			}
			words.push_back({word.text, word.style, space_before});
		}
	}
	return words;
}

string PlainText(const std::vector<Span> &words) {
	string text;
	for (auto &word : words) {
		text += (word.space_before && !text.empty() ? " " : "") + word.text;
	}
	return text;
}

// Punctuation between two words in one style belongs to it; any other is plain.
void StylePunctuation(std::vector<Span> &words) {
	for (size_t i = 0; i < words.size(); i++) {
		if (HasLetterOrDigit(words[i].text)) {
			continue;
		}
		const bool between_same = i > 0 && i + 1 < words.size() && SameStyle(words[i - 1].style, words[i + 1].style);
		words[i].style = between_same ? words[i - 1].style : pdf_page::FontStyle();
	}
}

string StyledText(std::vector<Span> words) {
	StylePunctuation(words);
	std::vector<Span> spans;
	for (auto &word : words) {
		if (!spans.empty() && SameStyle(spans.back().style, word.style)) {
			spans.back().text += (word.space_before ? " " : "") + word.text;
		} else {
			spans.push_back(std::move(word));
		}
	}
	string out;
	for (auto &span : spans) {
		string mark, after;
		if (span.style.monospaced && spans.size() == 1 && !HasLetter(span.text)) {
			mark = ""; // a page number
		} else if (span.style.monospaced) {
			mark = span.text.find('`') == string::npos ? "`" : "";
		} else if (span.style.bold || span.style.italic) {
			mark = span.style.bold && span.style.italic ? "***" : span.style.bold ? "**" : "*";
		}
		// A word is one piece here, so a comma after the last bold one seems bold as well.
		while (!mark.empty() && spans.size() > 1 && span.text.size() > 1 && strchr(",.;:", span.text.back())) {
			after.insert(after.begin(), span.text.back());
			span.text.pop_back();
		}
		out += (span.space_before && !out.empty() ? " " : "") + mark + span.text + mark + after;
	}
	return out;
}

//===--------------------------------------------------------------------===//
// Blocks
//===--------------------------------------------------------------------===//

// The number of a page, "12" or "iv"; 0 for any other text.
int64_t PageNumber(const string &text) {
	if (text.empty() || text.size() > 6) {
		return 0;
	}
	if (text.find_first_not_of("0123456789") == string::npos) {
		return std::stoll(text);
	}
	static const string numerals = "ivxlc";
	static const int64_t values[] = {1, 5, 10, 50, 100};
	int64_t number = 0, previous = 0;
	for (auto c = text.rbegin(); c != text.rend(); ++c) {
		const auto at = numerals.find(*c);
		if (at == string::npos) {
			return 0;
		}
		number += values[at] < previous ? -values[at] : values[at];
		previous = MaxValue(previous, values[at]);
	}
	return number;
}

// The page numbers of a table of contents, which go up.
struct PageSequence {
	size_t numbered = 0, steps = 0;

	// Takes the number of the next entry. False when it does not go on from those before.
	bool Add(const string &text) {
		const auto number = PageNumber(text);
		const bool is_roman = !isdigit(static_cast<unsigned char>(text[0]));
		if (number <= 0 || (is_roman && !roman) || (is_roman == roman && number < previous)) {
			return false;
		}
		steps += number != previous;
		roman = is_roman;
		previous = number;
		numbered++;
		return true;
	}

private:
	int64_t previous = 0;
	bool roman = true; // the pages before the first chapter often count on their own
};

// Titles with page numbers that go up from the first row to the last. A table would make
// its first entry the heading of the others.
bool IsTableOfContents(const std::vector<std::vector<string>> &cells) {
	PageSequence pages;
	for (auto &row : cells) {
		if (row.size() != 2 || !HasLetterOrDigit(row[0])) {
			return false;
		}
		if (!row[1].empty() && !pages.Add(row[1])) {
			return false;
		}
	}
	return pages.steps >= 5 && pages.numbered * 2 > cells.size() && !cells.front()[1].empty();
}

// Marks the lines of a table of contents without dots: most end in the number of a page, and
// the numbers go up. A part's title among them may have none.
void MarkContentsEntries(std::vector<ElemLine> &lines) {
	for (size_t begin = 0; begin < lines.size();) {
		PageSequence pages;
		size_t last = begin, at = begin;
		for (; at < lines.size() && at - last <= 2; at++) {
			auto &line = lines[at];
			if (line.table >= 0 || (at > begin && line.reading_y0 <= lines[at - 1].reading_y0)) {
				break;
			}
			const auto &number = line.words.back().text;
			if (line.words.size() < 2 || !HasLetter(line.text) || PageNumber(number) <= 0) {
				if (at == begin) {
					break;
				}
				continue;
			}
			if (!pages.Add(number)) {
				break;
			}
			last = at;
		}
		const size_t end = last + 1;
		if (pages.steps < 5 || pages.numbered * 2 <= end - begin) {
			begin++;
			continue;
		}
		for (size_t i = begin; i < end; i++) {
			// An entry that goes on in the next line ends there.
			lines[i].is_contents_entry = i + 1 == end || PageNumber(lines[i].words.back().text) > 0 ||
			                             !StartsLowerCase(lines[i + 1].words.front().text);
		}
		begin = end;
	}
}

string TableToMarkdown(const std::vector<std::vector<string>> &cells) {
	string out;
	if (IsTableOfContents(cells)) {
		for (size_t row = 0; row < cells.size(); row++) {
			out += cells[row][0] + (cells[row][1].empty() ? "" : " " + cells[row][1]);
			out += row + 1 == cells.size() ? "\n" : "  \n"; // two spaces keep the line
		}
		return out;
	}
	for (size_t row = 0; row < cells.size(); row++) {
		out += "|";
		for (auto &cell : cells[row]) {
			out += StringUtil::Replace(cell, "|", "\\|") + "|";
		}
		out += "\n";
		if (row == 0) {
			out += "|" + StringUtil::Repeat("---|", cells[row].size()) + "\n";
		}
	}
	return out;
}

bool IsMonospaced(const ElemLine &line) {
	return std::all_of(line.words.begin(), line.words.end(),
	                   [](const ElemWord &word) { return word.style.monospaced; });
}

// The lines as they stand on the page, with spaces for the distances between their words.
string CodeToMarkdown(LineIterator begin, LineIterator end) {
	double left = begin->x0;
	for (auto line = begin; line != end; ++line) {
		left = MinValue(left, line->x0);
	}
	string code;
	for (auto line = begin; line != end; ++line) {
		auto &first = line->words.front();
		const double character =
		    MaxValue(1.0, (first.x1 - first.x0) / static_cast<double>(Utf8CodepointCount(first.text)));
		double reached = left;
		for (auto &word : line->words) {
			// Bounded, since a page may be far wider than its characters.
			const double spaces = MinValue(MaxValue(std::round((word.x0 - reached) / character), 0.0), 200.0);
			code += string(static_cast<size_t>(spaces), ' ') + word.text;
			reached = word.x1;
		}
		code += "\n";
	}
	string fence = "```";
	while (code.find(fence) != string::npos) {
		fence += "`";
	}
	return fence + "\n" + code + fence + "\n";
}

// "a)", "(iv)" or "(2)" in front of a line. Markdown has no such lists, so they become the
// text of a bullet.
bool StartsWithLetterMarker(const ElemLine &line) {
	string marker = line.words.front().text;
	if (line.words.size() < 2 || marker.back() != ')') {
		return false;
	}
	marker.pop_back();
	if (!marker.empty() && marker.front() == '(') {
		marker.erase(0, 1);
	}
	auto only = [&](const char *characters) {
		return marker.find_first_not_of(characters) == string::npos;
	};
	return !marker.empty() && ((marker.size() == 1 && islower(static_cast<unsigned char>(marker[0]))) ||
	                           (marker.size() <= 4 && only("ivx")) || (marker.size() <= 3 && only("0123456789")));
}

// Whether a line ends in a comma or a word that asks for another, as no paragraph does.
bool SentenceGoesOn(const ElemLine &line) {
	static const std::set<string> joining = {"a",  "an", "and", "at",  "by", "for", "from",
	                                         "in", "of", "or",  "the", "to", "with"};
	return line.text.back() == ',' || joining.count(line.words.back().text) > 0;
}

// Whether the start of `next` up to its first space had room at the end of `line`, which
// then ended for another reason than the width of the column.
bool HadRoomFor(const ElemLine &line, const ElemLine &next, double left, double right) {
	auto last = next.words.begin();
	while (last + 1 != next.words.end() && !(last + 1)->space_before) {
		++last;
	}
	double needed = last->x1 - next.words.front().x0 + 0.6 * (line.y1 - line.y0);
	if (!LayoutLinesNeedSpace(line.text, next.text)) {
		needed = 2.5 * next.words.front().font_size; // Chinese and Japanese break between any two letters
	}
	// Within a sentence the margin may just be a little narrower here than elsewhere.
	if (strchr(".:;!?", line.text.back()) == nullptr) {
		needed += 0.1 * (right - left);
	}
	return right - line.x1 > needed;
}

// The right edge that the lines of a block break at: the block's own when it is set
// narrower than its column, as an abstract or a quotation is.
double RightEdge(LineIterator begin, LineIterator end, double left) {
	double right = begin->x1;
	for (auto line = begin; line != end; ++line) {
		right = MaxValue(right, line->x1);
	}
	size_t breaks = 0, full = 0;
	for (auto line = begin; line + 1 != end; ++line) {
		breaks++;
		full += !HadRoomFor(*line, *(line + 1), left, right);
	}
	return breaks >= 2 && full * 10 >= breaks * 7 ? right : MaxValue(right, begin->column_x1);
}

bool IsBold(const ElemLine &line) {
	return std::all_of(line.words.begin(), line.words.end(),
	                   [](const ElemWord &word) { return word.style.bold || !HasLetterOrDigit(word.text); }) &&
	       HasLetterOrDigit(line.text);
}

// "2.1", "IV." or "B." in front of a section's title.
bool IsSectionNumber(const string &text) {
	return isupper(static_cast<unsigned char>(text[0])) != 0
	           ? text.back() == '.' && (text.size() == 2 || text.find_first_not_of("IVX.") == string::npos)
	           : isdigit(static_cast<unsigned char>(text[0])) &&
	                 text.find_first_not_of("0123456789.") == string::npos && text.find('.') != string::npos;
}

// Whether a line in bold type begins or ends between two lines, which parts a title from
// the text above and below it. Bold words within a sentence may fill a line as well.
bool TypeChanges(const ElemLine &line, const ElemLine &next) {
	const bool next_is_bold = IsBold(next);
	if (IsBold(line) == next_is_bold) {
		return false;
	}
	if (next_is_bold && next.words.size() > 1 && IsSectionNumber(next.words.front().text)) {
		return true;
	}
	return next_is_bold ? strchr(".:;!?", line.text.back()) != nullptr && !StartsLowerCase(next.words.front().text)
	                    : !next.words.front().style.bold && !StartsLowerCase(next.words.front().text);
}

// Whether the first line of a block is a numbered title that is a little larger than the text.
bool IsLargerTitle(const ElemLine &line, double text_size) {
	return line.words.size() > 1 && IsSectionNumber(line.words.front().text) && text_size > 0.0 &&
	       line.words[1].font_size >= 1.1 * text_size;
}

// Right-to-left lines start at the right. Their mirror image can be read like any other.
ElemLine Mirrored(ElemLine line) {
	auto mirror = [](double &x0, double &x1) {
		std::swap(x0, x1);
		x0 = -x0;
		x1 = -x1;
	};
	mirror(line.x0, line.x1);
	mirror(line.column_x0, line.column_x1);
	for (auto &word : line.words) {
		mirror(word.x0, word.x1);
	}
	return line;
}

bool IsRightToLeft(const ElemLine &line) {
	return line.words.back().right_to_left;
}

// How far in a line starts, from the side it is read from.
double StartOf(const ElemLine &line) {
	return IsRightToLeft(line) ? -line.x1 : line.x0;
}

// A title in capitals, or in small capitals: those are smaller, but a word starts in the
// size of the body.
bool IsInCapitals(const ElemLine &line, double body_size) {
	size_t letters = 0;
	double largest = 0.0;
	for (auto &word : line.words) {
		largest = MaxValue(largest, word.font_size);
	}
	for (unsigned char c : line.text) {
		if (islower(c)) {
			return false;
		}
		letters += isupper(c) != 0;
	}
	return letters >= 4 && letters * 2 > line.text.size() && largest >= 0.95 * body_size;
}

// Where the paragraphs of a block start. The block ends at a gap; many documents have none
// between paragraphs, but indent the first line or just end the last one early.
std::vector<LineIterator> ParagraphStarts(LineIterator begin, LineIterator end, bool is_item) {
	// Text that runs the other way is another paragraph.
	const bool right_to_left = IsRightToLeft(*begin);
	const auto turn =
	    std::find_if(begin, end, [&](const ElemLine &line) { return IsRightToLeft(line) != right_to_left; });
	if (turn != end) {
		auto starts = ParagraphStarts(begin, turn, is_item);
		const auto others = ParagraphStarts(turn, end, false);
		starts.insert(starts.end(), others.begin(), others.end());
		return starts;
	}
	if (right_to_left) {
		std::vector<ElemLine> mirrored;
		std::transform(begin, end, std::back_inserter(mirrored), Mirrored);
		for (auto &line : mirrored) {
			for (auto &word : line.words) {
				word.right_to_left = false;
			}
		}
		std::vector<LineIterator> starts;
		for (auto &start : ParagraphStarts(mirrored.begin(), mirrored.end(), is_item)) {
			starts.push_back(begin + (start - mirrored.cbegin()));
		}
		return starts;
	}
	std::vector<LineIterator> starts {begin};
	bool item_ended = false;
	for (auto column = begin; column != end;) {
		auto column_end = column + 1;
		double left = column->x0;
		while (column_end != end && column_end->reading_y0 > (column_end - 1)->reading_y0) {
			left = MinValue(left, column_end->x0);
			++column_end;
		}
		if (is_item && column == begin && column_end - column > 1) {
			// The lines after the first hang under its text and not under its marker.
			left = NumericLimits<double>::Maximum();
			for (auto line = column + 1; line != column_end; ++line) {
				left = MinValue(left, line->x0);
			}
		}
		if (column->words.front().rotation != 0) {
			column = column_end; // x does not run along these lines
			continue;
		}
		const double right = RightEdge(column, column_end, left);
		auto is_indented = [&](LineIterator line) {
			return line->x0 - left > 0.7 * (line->y1 - line->y0);
		};
		// An item ends where a line starts further out than its marker, or below the marker
		// after others hung below the text.
		auto leaves_item = [&](LineIterator line) {
			const double tolerance = 0.3 * (line->y1 - line->y0);
			return is_item && !item_ended && column == begin && begin->words.size() > 1 &&
			       (line->x0 < begin->x0 - tolerance || (line - 1 != begin && line->x0 < begin->x0 + tolerance &&
			                                             std::fabs((line - 1)->x0 - begin->words[1].x0) < tolerance));
		};
		for (auto line = column; line != column_end; ++line) {
			if (line == begin) {
				continue;
			}
			// A second indented line in a row is a hanging indent or centred text.
			bool starts_here = is_indented(line) && (line == column || !is_indented(line - 1)) &&
			                   (line + 1 == column_end || !is_indented(line + 1));
			if (line == column) {
				starts_here = starts_here || TypeChanges(*(line - 1), *line);
			} else {
				const bool goes_on = (line->is_contents_entry && (line - 1)->is_contents_entry) ||
				                     (StartsLowerCase(line->words.front().text) && !StartsWithLetterMarker(*line)) ||
				                     SentenceGoesOn(*(line - 1));
				starts_here =
				    !goes_on && TrailingLineHyphenBytes((line - 1)->text) == 0 &&
				    (starts_here || HadRoomFor(*(line - 1), *line, left, right) || TypeChanges(*(line - 1), *line) ||
				     IsLargerTitle(*(line - 1), line->words.back().font_size) ||
				     (IsInCapitals(*(line - 1), 0.0) && !IsInCapitals(*line, 0.0)));
			}
			if (leaves_item(line)) {
				starts_here = item_ended = true;
			}
			if (starts_here) {
				item_ended = item_ended ||
				             (begin->words.size() > 1 && line->x0 < begin->words[1].x0 - 0.3 * (line->y1 - line->y0));
				starts.push_back(line);
			}
		}
		column = column_end;
	}
	return starts;
}

// "Table 3" or "Fig. 2.1" or "Table:" starts a caption, which is no heading even in bold or
// larger type.
bool IsCaption(const std::vector<Span> &words) {
	static const std::set<string> names = {"table",  "tabelle", "tableau",   "tabla",   "figure", "fig.",
	                                       "figura", "abb.",    "abbildung", "diagram", "chart",  "graph"};
	if (words.size() < 2) {
		return false;
	}
	auto name = StringUtil::Lower(words[0].text);
	if (name.back() == ':') {
		name.pop_back();
		return names.count(name) > 0;
	}
	return names.count(name) > 0 && isdigit(static_cast<unsigned char>(words[1].text[0]));
}

// The authors under a title: several names, or a name with the mark of a footnote.
bool IsListOfNames(const string &text) {
	return std::count(text.begin(), text.end(), ',') >= 3 || text.find("\xE2\x80\xA0") != string::npos || // †
	       text.find("\xE2\x80\xA1") != string::npos ||                                                   // ‡
	       text.find("\xE2\x88\x97") != string::npos;                                                     // ∗
}

// "20% more": a result in large type, as on a poster.
bool StartsWithShare(const string &text) {
	const auto end = text.find_first_not_of("0123456789.,~");
	return end != string::npos && end > 0 && text[end] == '%';
}

// A line whose parts stand far apart, such as a college on the left and a course on the
// right, is the head of a page or a form.
bool HasWideGap(const ElemLine &line) {
	for (size_t i = 1; i < line.words.size(); i++) {
		if (line.words[i].rotation == 0 && line.words[i].x0 - line.words[i - 1].x1 > 4.0 * (line.y1 - line.y0)) {
			return true;
		}
	}
	return false;
}

static constexpr int64_t STYLED_HEADING_MAX_CHARS = 100;

// A short paragraph in the size of the body that is a heading by its style. A colon may end a
// heading, but not the number of an item: "1. Tools:" goes before a list of its own.
bool IsHeadingByStyle(LineIterator begin, LineIterator end, double body_size, bool is_item = false) {
	auto words = JoinLines(begin, end);
	const auto text = PlainText(words);
	if (end - begin > 2 || Utf8CodepointCount(text) >= STYLED_HEADING_MAX_CHARS || !HasLetter(text) ||
	    strchr(is_item ? ".,;:" : ".,;", text.back()) != nullptr || HasDottedLeader(text) || begin->is_contents_entry ||
	    IsCaption(words) || IsListOfNames(text)) {
		return false;
	}
	if (words.size() > 1 && isdigit(static_cast<unsigned char>(text[0])) && ElemIsListMarkerLine(text)) {
		words.front().style = words[1].style; // the number is often left in the type of the body
	}
	const bool bold = std::all_of(words.begin(), words.end(), [](const Span &word) { return word.style.bold; });
	const bool italic = std::all_of(words.begin(), words.end(), [](const Span &word) { return word.style.italic; });
	const bool numbered = words.size() > 1 && IsSectionNumber(words.front().text);
	const bool in_capitals = end - begin == 1 && IsInCapitals(*begin, body_size);
	return bold || (in_capitals && (numbered || words.size() < 6)) ||
	       (numbered && end - begin == 1 && (italic || IsLargerTitle(*begin, body_size)));
}

// "3. " in front of an element: an item of a list, or the number of a section.
bool StartsWithListNumber(const PdfElementRow &element) {
	return element.element_type == "list_item" && isdigit(static_cast<unsigned char>(element.text[0]));
}

// Whether two items stand below each other in one list: "2. " after "1. ".
bool IsNextItem(const PdfElementRow &item, const PdfElementRow &next) {
	return StartsWithListNumber(item) && StartsWithListNumber(next) &&
	       std::stoi(next.text) == std::stoi(item.text) + 1 &&
	       item.text[item.text.find_first_not_of("0123456789")] == next.text[next.text.find_first_not_of("0123456789")];
}

// A number alone in the type of a heading.
bool IsChapterNumber(const PdfElementRow &element) {
	return element.relative_size >= ELEM_HEADING_SIZE_RATIO && element.text.size() <= 3 &&
	       element.text.find_first_not_of("0123456789") == string::npos;
}

string ParagraphToMarkdown(LineIterator begin, LineIterator end) {
	string out = StartsWithLetterMarker(*begin) ? "- " : "";
	// Entries of a table of contents keep their lines, by two spaces at their ends.
	for (auto line = begin; line != end; ++line) {
		const bool last = line + 1 == end;
		if (last || HasDottedLeader(line->text) || line->is_contents_entry) {
			out += StyledText(JoinLines(begin, line + 1)) + (last ? "\n" : "  \n");
			begin = line + 1;
		}
	}
	return out;
}

string ListItemToMarkdown(LineIterator begin, LineIterator end) {
	auto words = JoinLines(begin, end);
	words.front().style = pdf_page::FontStyle(); // bold type must not enclose the marker
	return ElemMarkdownListLine(StyledText(std::move(words))) + "\n";
}

// How deep the items of a list are nested, from how far in their column they start.
class ListNesting {
public:
	size_t Depth(const ElemLine &line, bool list_goes_on) {
		if (!list_goes_on) {
			lefts.clear();
		}
		const double left = StartOf(line) - (IsRightToLeft(line) ? -line.column_x1 : line.column_x0);
		const double tolerance = 0.7 * (line.y1 - line.y0);
		while (!lefts.empty() && left < lefts.back() - tolerance) {
			lefts.pop_back();
		}
		if (lefts.empty() || left > lefts.back() + tolerance) {
			lefts.push_back(left);
		}
		return lefts.size() - 1;
	}

private:
	std::vector<double> lefts;
};

// How deep a section is by its number: 2 for "3.1 Method", 0 without a number.
size_t SectionDepth(const string &title) {
	const string number = title.substr(0, title.find(' '));
	if (number.size() == title.size() || !isdigit(static_cast<unsigned char>(number[0])) ||
	    number.find_first_not_of("0123456789.") != string::npos || number.find('.') == string::npos) {
		return 0;
	}
	return NumericCast<size_t>(std::count(number.begin(), number.end(), '.')) + (number.back() == '.' ? 0 : 1);
}

struct Heading {
	double relative_size; // 1 for one that differs from the body by its style only
	string title;
};

// The level of every heading, from the text sizes in use: the largest is level 1. Headings no
// larger than the body come below all of those. Among headings of one size, the numbers of the
// sections tell how deep each is, and a title without one above the first is the document's.
std::vector<size_t> HeadingLevels(const std::vector<Heading> &headings, bool is_ocr) {
	std::vector<double> all, sizes; // `sizes` holds the largest of each level
	for (auto &heading : headings) {
		if (heading.relative_size >= ELEM_HEADING_SIZE_RATIO) {
			all.push_back(heading.relative_size);
		}
	}
	std::sort(all.begin(), all.end(), std::greater<double>());
	// The height of a scanned line depends on its letters.
	const double same_size = is_ocr ? 0.8 : 0.96;
	for (double size : all) {
		if (sizes.empty() || size < same_size * sizes.back()) {
			sizes.push_back(size);
		}
	}
	struct Class {
		std::set<size_t> depths;
		size_t numbered = 0, others = 0;
		bool starts_with_title = false;
	};
	std::vector<Class> classes(sizes.size() + 1);
	std::vector<size_t> class_of;
	for (auto &heading : headings) {
		size_t at = 0;
		if (heading.relative_size < ELEM_HEADING_SIZE_RATIO) {
			at = sizes.size();
		} else {
			while (at + 1 < sizes.size() && heading.relative_size <= sizes[at + 1]) {
				at++;
			}
		}
		class_of.push_back(at);
		auto &of_size = classes[at];
		const auto depth = SectionDepth(heading.title);
		if (depth > 0) {
			of_size.depths.insert(depth);
			of_size.numbered++;
		} else {
			of_size.starts_with_title = of_size.starts_with_title || (at == 0 && class_of.size() == 1);
			of_size.others++;
		}
	}
	std::vector<size_t> first_level;
	size_t level = 1;
	for (auto &of_size : classes) {
		// A title may be the only heading without a number, or stand before "References".
		of_size.starts_with_title = of_size.starts_with_title && of_size.numbered >= 2;
		level += of_size.starts_with_title;
		first_level.push_back(level);
		level += MaxValue<size_t>(of_size.depths.size(), of_size.others > 0 ? 1 : 0);
	}
	std::vector<size_t> levels;
	for (size_t i = 0; i < headings.size(); i++) {
		auto &of_size = classes[class_of[i]];
		const auto depth = SectionDepth(headings[i].title);
		size_t own = first_level[class_of[i]];
		if (depth > 0) {
			own += NumericCast<size_t>(std::distance(of_size.depths.begin(), of_size.depths.find(depth)));
		} else if (i == 0 && of_size.starts_with_title) {
			own--;
		}
		levels.push_back(MinValue<size_t>(own, 6));
	}
	return levels;
}

// Whether most of the document is set in a typewriter font, which then says nothing.
bool IsTypewritten(const std::vector<PdfElementPage> &pages) {
	size_t all = 0, monospaced = 0;
	for (auto &page : pages) {
		for (auto &line : page.lines) {
			for (auto &word : line.words) {
				all += word.text.size();
				monospaced += word.style.monospaced ? word.text.size() : 0;
			}
		}
	}
	return monospaced * 2 > all;
}

// Lines that stand alone at the same height at the top or bottom of page after page:
// running titles and page numbers, which are no headings even in capitals or bold type.
class RunningLines {
public:
	RunningLines(const std::vector<PdfElementPage> &pages, const std::vector<PdfElementRow> &elements) {
		std::map<int, std::pair<const PdfElementRow *, const PdfElementRow *>> outermost;
		for (auto &element : elements) {
			auto &page = outermost.emplace(element.page_number, std::make_pair(&element, &element)).first->second;
			page.first = element.y0 < page.first->y0 ? &element : page.first;
			page.second = element.y0 > page.second->y0 ? &element : page.second;
		}
		for (auto &page : outermost) {
			for (auto element : {page.second.first, page.second.second}) {
				if (element->end_line - element->first_line == 1) {
					heights[Height(*element)]++;
					texts[element->text]++;
				}
			}
		}
		min_pages = MaxValue<size_t>(3, pages.size() / 3);
		// What stands around the text of the pages: a number, or the same words but for one.
		std::map<int, std::vector<const PdfElementRow *>> by_page;
		for (auto &element : elements) {
			by_page[element.page_number].push_back(&element);
		}
		auto for_each_outer = [&](const std::function<bool(const PdfElementRow &)> &function) {
			for (auto &page : by_page) {
				auto &rows = page.second;
				std::stable_sort(rows.begin(), rows.end(),
				                 [](const PdfElementRow *a, const PdfElementRow *b) { return a->y0 < b->y0; });
				const size_t per_side = MinValue<size_t>(3, rows.size());
				for (size_t i = 0; i < per_side && function(*rows[i]); i++) {
				}
				for (size_t i = 0; i < per_side && function(*rows[rows.size() - 1 - i]); i++) {
				}
			}
		};
		for_each_outer([&](const PdfElementRow &element) {
			wordings[Wording(element)].insert(element.page_number);
			return true;
		});
		for_each_outer([&](const PdfElementRow &element) {
			const bool is_page_number = PageNumber(element.text) > 0 && element.relative_size < ELEM_HEADING_SIZE_RATIO;
			const bool around =
			    element.end_line - element.first_line == 1 && (is_page_number || RepeatsNearby(element));
			if (around) {
				around_text.insert(&element);
			}
			return around;
		});
	}
	// Whether the element is no part of the text that goes on from page to page.
	bool StandsAroundText(const PdfElementRow &element) const {
		return around_text.count(&element) > 0;
	}
	bool Contains(const PdfElementRow &element) const {
		if (element.relative_size >= ELEM_HEADING_SIZE_RATIO) {
			// Larger type is good evidence of a heading, so its text must repeat as well.
			auto text = texts.find(element.text);
			return text != texts.end() && text->second >= 3;
		}
		auto height = heights.find(Height(element));
		// The first line of a page is always at the same height, so the words count as well.
		return height != heights.end() && height->second >= min_pages &&
		       (PageNumber(element.text) > 0 || RepeatsNearby(element));
	}

private:
	static int64_t Height(const PdfElementRow &element) {
		return std::llround(element.y0 / 2.0);
	}
	// Whether the words are there on the next page as well, or on the next left or right one. A
	// heading such as "Exercises" may come first on two pages too, but chapters apart.
	bool RepeatsNearby(const PdfElementRow &element) const {
		auto found = wordings.find(Wording(element));
		if (found == wordings.end()) {
			return false;
		}
		const auto &on = found->second;
		const int page = element.page_number;
		return on.count(page - 2) + on.count(page - 1) + on.count(page + 1) + on.count(page + 2) > 0;
	}
	static string Wording(const PdfElementRow &element) {
		string words = std::to_string(Height(element)) + " ";
		std::copy_if(element.text.begin(), element.text.end(), std::back_inserter(words),
		             [](unsigned char c) { return !isdigit(c); });
		return words;
	}
	std::map<string, std::set<int>> wordings; // the pages that have it at their edge
	std::set<const PdfElementRow *> around_text;
	std::map<int64_t, size_t> heights; // how many pages have such a line there
	std::map<string, size_t> texts;    // ...and with this text
	size_t min_pages;
};

// Text turned against the rest of its page: a stamp in the margin, a label of an axis.
bool IsTurned(const PdfElementPage &page, const ElemLine &line) {
	// Such lines come after the page's other text.
	auto &first = page.lines.front();
	return line.table < 0 && line.words.front().rotation != (first.table < 0 ? first.words.front().rotation : 0);
}

// "ﬁ" and its like are one sign for two letters, which no search for the word finds.
void SplitLigatures(string &text) {
	static const std::pair<const char *, const char *> ligatures[] = {
	    {"\xEF\xAC\x80", "ff"},  {"\xEF\xAC\x81", "fi"},  {"\xEF\xAC\x82", "fl"},
	    {"\xEF\xAC\x83", "ffi"}, {"\xEF\xAC\x84", "ffl"},
	};
	if (text.find("\xEF\xAC") != string::npos) {
		for (auto &ligature : ligatures) {
			text = StringUtil::Replace(text, ligature.first, ligature.second);
		}
	}
}

// Whether a line starts as a footnote does: with its number or sign, and then some words,
// unlike the labels of a drawing.
bool StartsWithNoteMark(const ElemLine &line) {
	const auto letters =
	    std::count_if(line.text.begin(), line.text.end(), [](unsigned char c) { return isalpha(c) || c >= 0x80; });
	if (line.words.size() < 3 || static_cast<size_t>(letters) * 2 < line.text.size()) {
		return false;
	}
	static const char *signs[] = {"*", "\xE2\x88\x97", "\xE2\x80\xA0", "\xE2\x80\xA1", "\xC2\xA7"}; // * ∗ † ‡ §
	return isdigit(static_cast<unsigned char>(line.text[0])) ||
	       std::any_of(std::begin(signs), std::end(signs),
	                   [&](const char *sign) { return StringUtil::StartsWith(line.text, sign); });
}

// Moves the footnotes and the page number under a column behind the text of all columns.
// The sentence above them goes on at the top of the next column.
void MoveFootnotes(PdfElementPage &page, double body_size) {
	auto is_smaller = [&](const ElemLine &line, double ratio) {
		return line.table < 0 && line.has_font && line.font_size < ratio * body_size;
	};
	// Whether the notes start with this line: in much smaller type, or a little smaller and
	// well below the text.
	auto stands_apart = [](LineIterator line) {
		return line->reading_y0 - (line - 1)->reading_y1 > 1.5 * (line->reading_y1 - line->reading_y0);
	};
	auto starts_notes = [&](LineIterator line) {
		return StartsWithNoteMark(*line) && line->reading_y0 > 0.4 * page.height &&
		       (is_smaller(*line, 0.93) || stands_apart(line));
	};
	std::vector<ElemLine> text, notes;
	for (auto column = page.lines.begin(); column != page.lines.end();) {
		auto end = column + 1;
		while (end != page.lines.end() && end->reading_y0 > (end - 1)->reading_y0) {
			++end;
		}
		auto note = end;
		if (end != page.lines.end()) {
			auto last = end;
			if (last - 1 != column && PageNumber((last - 1)->text) > 0 && stands_apart(last - 1) &&
			    (last - 1)->reading_y0 > 0.85 * page.height) {
				note = --last;
			}
			while (last - 1 != column && is_smaller(*(last - 1), 0.97)) {
				--last;
			}
			if (last != note && starts_notes(last)) {
				note = last;
			}
		}
		std::move(column, note, std::back_inserter(text));
		std::move(note, end, std::back_inserter(notes));
		column = end;
	}
	std::move(notes.begin(), notes.end(), std::back_inserter(text));
	page.lines = std::move(text);
}

// The first of the lines at the end of an element that are code: all of them, or at least two.
LineIterator StartOfCode(LineIterator begin, LineIterator end) {
	auto code = end;
	while (code != begin && IsMonospaced(*(code - 1))) {
		--code;
	}
	return code == begin || end - code >= 2 ? code : end;
}

// The end of the code that the lines start with, if that is two lines or more.
LineIterator EndOfCode(LineIterator begin, LineIterator end) {
	const auto code_end = std::find_if_not(begin, end, IsMonospaced);
	return code_end - begin >= 2 ? code_end : begin;
}

// Whether a paragraph that ends a page goes on in the first one of the next.
bool GoesOnInNextPage(const ElemLine &last, const ElemLine &next) {
	const double height = last.y1 - last.y0;
	if (IsRightToLeft(last) != IsRightToLeft(next) || StartsWithLetterMarker(next) ||
	    last.words.front().rotation != 0 || std::fabs(last.size_signal - next.size_signal) > 0.03 * last.size_signal ||
	    std::fabs((next.y1 - next.y0) - height) > 0.3 * height) {
		return false;
	}
	if (StartsLowerCase(next.words.front().text)) {
		return true;
	}
	static const char *ends[] = {
	    ".",        ":", ";", "!", "?", "\"", "\xE2\x80\x9D", "\xE3\x80\x82", "\xEF\xBC\x81", "\xEF\xBC\x9F",
	    "\xD8\x9F", ")"}; // ” 。 ！ ？ ؟
	const bool sentence_ends = std::any_of(std::begin(ends), std::end(ends),
	                                       [&](const char *end) { return StringUtil::EndsWith(last.text, end); });
	const auto first = IsRightToLeft(last) ? Mirrored(last) : last,
	           second = IsRightToLeft(next) ? Mirrored(next) : next;
	return !sentence_ends && !HadRoomFor(first, second, first.column_x0, first.column_x1);
}

// The Markdown of a document, block by block.
class MarkdownBlocks {
public:
	void Add(string text) {
		blocks.emplace_back();
		blocks.back().text = std::move(text);
	}
	void AddAroundText(string text) {
		Add(std::move(text));
		blocks.back().is_around_text = true;
	}
	void AddHeading(Heading heading) {
		Add("");
		blocks.back().heading = NumericCast<int>(headings.size());
		headings.push_back(std::move(heading));
	}
	void AddListItem(LineIterator begin, LineIterator end, int page) {
		page_of_text = page;
		const auto last = LastOfText();
		const bool list_goes_on = last && last->is_in_list;
		indent = string(4 * nesting.Depth(*begin, list_goes_on), ' ');
		Add(indent + ListItemToMarkdown(begin, end));
		blocks.back().is_tight = blocks.back().is_in_list = blocks.back().is_item = true;
		blocks.back().lines.assign(begin, end);
	}
	void AddParagraph(LineIterator begin, LineIterator end, int page, bool is_in_item) {
		auto last = LastOfText();
		if (last && !last->lines.empty() && page != page_of_text && !is_in_item &&
		    GoesOnInNextPage(last->lines.back(), *begin)) {
			last->lines.insert(last->lines.end(), begin, end);
			last->text = last->text.substr(0, last->text.find_first_not_of(' ')) +
			             (last->is_item ? ListItemToMarkdown(last->lines.cbegin(), last->lines.cend())
			                            : ParagraphToMarkdown(last->lines.cbegin(), last->lines.cend()));
			page_of_text = page;
			return;
		}
		page_of_text = page;
		Add((is_in_item ? indent + "    " : "") + ParagraphToMarkdown(begin, end));
		blocks.back().is_tight = StartsWithLetterMarker(*begin);
		blocks.back().is_in_list = is_in_item;
		blocks.back().lines.assign(begin, end);
	}
	string ToString(bool is_ocr) const {
		const auto levels = HeadingLevels(headings, is_ocr);
		string out;
		bool after_tight = false;
		for (auto &block : blocks) {
			out += out.empty() || (after_tight && block.is_tight) ? "" : "\n";
			if (block.heading >= 0) {
				const auto index = NumericCast<size_t>(block.heading);
				out += string(levels[index], '#') + " " + headings[index].title + "\n";
			} else {
				out += block.text;
			}
			after_tight = block.is_tight;
		}
		return out;
	}

private:
	struct Block {
		string text;
		std::vector<ElemLine> lines; // of a paragraph or an item, which may go on in the next page
		int heading = -1;            // its index in `headings`
		bool is_tight = false;       // no blank line between two of these
		bool is_item = false;        // starts with the marker of a list
		bool is_in_list = false;     // that, or a later paragraph of an item
		bool is_around_text = false; // a running head or a page number
	};
	Block *LastOfText() {
		for (auto block = blocks.rbegin(); block != blocks.rend(); ++block) {
			if (!block->is_around_text) {
				return &*block;
			}
		}
		return nullptr;
	}
	std::vector<Block> blocks;
	std::vector<Heading> headings;
	ListNesting nesting;
	string indent; // of the last item
	int page_of_text = 0;
};

string ToMarkdown(std::vector<PdfElementPage> &pages) {
	const double body_size = DocumentBodySize(pages);
	for (auto &page : pages) {
		if (!page.is_ocr && !page.lines.empty() && page.lines.front().words.front().rotation == 0) {
			MoveFootnotes(page, body_size);
		}
	}
	for (auto &page : pages) {
		for (auto &line : page.lines) {
			SplitLigatures(line.text);
			for (auto &word : line.words) {
				SplitLigatures(word.text);
			}
		}
		for (auto &table : page.tables) {
			for (auto &row : table.cells) {
				std::for_each(row.begin(), row.end(), SplitLigatures);
			}
		}
	}
	if (IsTypewritten(pages)) {
		for (auto &page : pages) {
			for (auto &line : page.lines) {
				for (auto &word : line.words) {
					word.style.monospaced = false;
				}
			}
		}
	}
	for (auto &page : pages) {
		MarkContentsEntries(page.lines);
	}
	const auto elements = ClassifyElements(pages);
	const RunningLines running_lines(pages, elements);
	auto page = pages.begin();
	// Which elements may hold a heading, and which are one by their size or their capitals.
	std::vector<bool> may_be_heading, is_heading;
	for (auto &element : elements) {
		while (page->page_number != element.page_number) {
			++page;
		}
		const auto begin = page->lines.begin() + element.first_line;
		may_be_heading.push_back(!running_lines.Contains(element) && !IsTurned(*page, *begin) &&
		                         HasLetter(element.text) && !HasWideGap(*begin) && !StartsWithShare(element.text) &&
		                         !IsCaption(JoinLines(begin, page->lines.begin() + element.end_line)));
		is_heading.push_back(element.element_type == "heading" && may_be_heading.back() &&
		                     !HasDottedLeader(begin->text) && !begin->is_contents_entry);
	}
	MarkdownBlocks blocks;
	string chapter; // the number of a chapter that stands on a line above its title
	auto add_heading = [&](double relative_size, LineIterator begin, LineIterator end) {
		blocks.AddHeading({relative_size, chapter + PlainText(JoinLines(begin, end))});
		chapter.clear();
	};
	page = pages.begin();
	for (auto element = elements.begin(); element != elements.end(); ++element) {
		while (page->page_number != element->page_number) {
			++page;
		}
		auto begin = page->lines.begin() + element->first_line;
		auto end = page->lines.begin() + element->end_line;
		const bool is_heading_by_size = element->relative_size >= ELEM_HEADING_SIZE_RATIO;
		const auto index = NumericCast<size_t>(element - elements.begin());
		const auto next = element + 1;
		const bool page_goes_on = next != elements.end() && next->page_number == element->page_number;
		if (begin->table >= 0) {
			blocks.Add(TableToMarkdown(page->tables[begin->table].cells));
			continue;
		}
		if (running_lines.StandsAroundText(*element)) {
			blocks.AddAroundText(ParagraphToMarkdown(begin, end));
			continue;
		}
		// Code may start with a line of brackets, but a lone sign in its font is a part of a figure.
		const bool has_letter =
		    HasLetter(element->text) ||
		    (page_goes_on && HasLetter(next->text) && IsMonospaced(*(end - 1)) &&
		     next->relative_size < ELEM_HEADING_SIZE_RATIO && IsMonospaced(page->lines[next->first_line]));
		LineIterator code = end; // the code at the end of the element starts here
		if (!is_heading_by_size && !is_heading[index] && has_letter) {
			// Code may go before a paragraph without a gap, or follow it.
			const auto after_code = EndOfCode(begin, end);
			if (after_code != begin && after_code != end) {
				blocks.Add(CodeToMarkdown(begin, after_code));
				begin += after_code - begin;
			}
			code = StartOfCode(begin, end);
		}
		auto add_code = [&]() {
			// Blank lines divide code into several elements.
			while (element + 1 != elements.end() && element[1].page_number == element->page_number &&
			       page->lines[element[1].first_line].table < 0 &&
			       std::all_of(end, page->lines.begin() + element[1].end_line, IsMonospaced)) {
				++element;
				end = page->lines.begin() + element->end_line;
			}
			blocks.Add(CodeToMarkdown(code, end));
		};
		if (code == begin) {
			add_code();
			continue;
		}
		if (IsChapterNumber(*element) && page_goes_on && is_heading[index + 1]) {
			const double gap = page->lines[next->first_line].reading_y0 - (end - 1)->reading_y1;
			if (gap > -0.5 * (begin->y1 - begin->y0) && gap < 2.0 * (begin->y1 - begin->y0)) {
				chapter = element->text + " ";
				continue;
			}
		}
		if (is_heading[index]) {
			add_heading(element->relative_size, begin, end);
			continue;
		}
		auto starts = ParagraphStarts(begin, code, element->element_type == "list_item");
		starts.push_back(code);
		const double body_size = element->font_size / element->relative_size;
		// A title with a number in front looks like an item of a list, but text follows it and not
		// the next item.
		const bool is_title = StartsWithListNumber(*element) && may_be_heading[index] &&
		                      !(next != elements.end() && IsNextItem(*element, *next)) &&
		                      IsHeadingByStyle(starts[0], starts[1], body_size, true);
		const bool is_list_item = element->element_type == "list_item" && !is_title;
		for (size_t i = 0; i + 1 < starts.size(); i++) {
			const auto from = starts[i], to = starts[i + 1];
			if (is_list_item && i == 0) {
				blocks.AddListItem(from, to, page->page_number);
			} else if ((is_title && i == 0) || (may_be_heading[index] && IsHeadingByStyle(from, to, body_size))) {
				add_heading(1.0, from, to);
			} else {
				// A paragraph set in from the marker belongs to its item.
				blocks.AddParagraph(from, to, page->page_number,
				                    is_list_item && IsRightToLeft(*from) == IsRightToLeft(*begin) &&
				                        StartOf(*from) - StartOf(*begin) > 0.7 * (begin->y1 - begin->y0));
			}
		}
		if (code != end) {
			add_code();
		}
	}
	return blocks.ToString(std::any_of(pages.begin(), pages.end(), [](const PdfElementPage &p) { return p.is_ocr; }));
}

} // namespace

string DocToMarkdown(ClientContext &context, const string &bytes, const string &name, const PdfOptions &opt) {
	PdfElementScan scan(context, bytes, name, opt);
	TaskExecutor executor(context);
	const auto pages = static_cast<idx_t>(scan.EndPage() - scan.FirstPage());
	const auto threads = NumericCast<idx_t>(TaskScheduler::GetScheduler(context).NumberOfThreads());
	for (idx_t i = 1; i < MinValue(pages, threads); i++) {
		executor.ScheduleTask(make_uniq<ReadMarkdownPages>(executor, context, scan, opt));
	}
	ReadMarkdownPages::Run(context, scan, opt);
	executor.WorkOnTasks();
	return ToMarkdown(scan.WaitForPages());
}

} // namespace pdf
} // namespace duckdb
