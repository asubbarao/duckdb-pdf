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
			bool space_before = i == 0 ? !words.empty() : word.space_before;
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
		string mark;
		if (span.style.monospaced) {
			mark = span.text.find('`') == string::npos ? "`" : "";
		} else if (span.style.bold || span.style.italic) {
			mark = span.style.bold && span.style.italic ? "***" : span.style.bold ? "**" : "*";
		}
		out += (span.space_before && !out.empty() ? " " : "") + mark + span.text + mark;
	}
	return out;
}

//===--------------------------------------------------------------------===//
// Blocks
//===--------------------------------------------------------------------===//

string TableToMarkdown(const std::vector<std::vector<string>> &cells) {
	string out;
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

// Whether the start of `next` up to its first space had room at the end of `line`, which
// then ended for another reason than the width of the column.
bool HadRoomFor(const ElemLine &line, const ElemLine &next, double left, double right) {
	auto last = next.words.begin();
	while (last + 1 != next.words.end() && !(last + 1)->space_before) {
		++last;
	}
	double needed = last->x1 - next.words.front().x0 + 0.6 * (line.y1 - line.y0);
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

// Where the paragraphs of a block start. The block ends at a gap; many documents have none
// between paragraphs, but indent the first line or just end the last one early.
std::vector<LineIterator> ParagraphStarts(LineIterator begin, LineIterator end) {
	std::vector<LineIterator> starts {begin};
	for (auto column = begin; column != end;) {
		auto column_end = column + 1;
		double left = column->x0;
		while (column_end != end && column_end->reading_y0 > (column_end - 1)->reading_y0) {
			left = MinValue(left, column_end->x0);
			++column_end;
		}
		if (column->words.front().rotation != 0) {
			column = column_end; // x does not run along these lines
			continue;
		}
		const double right = RightEdge(column, column_end, left);
		auto is_indented = [&](LineIterator line) {
			return line->x0 - left > 0.7 * (line->y1 - line->y0);
		};
		for (auto line = column; line != column_end; ++line) {
			if (line == begin) {
				continue;
			}
			// A second indented line in a row is a hanging indent or centred text.
			bool starts_here = is_indented(line) && (line == column || !is_indented(line - 1)) &&
			                   (line + 1 == column_end || !is_indented(line + 1));
			if (line != column) {
				const bool goes_on = StartsLowerCase(line->words.front().text) && !StartsWithLetterMarker(*line);
				starts_here = !goes_on && TrailingLineHyphenBytes((line - 1)->text) == 0 &&
				              (starts_here || HadRoomFor(*(line - 1), *line, left, right));
			}
			if (starts_here) {
				starts.push_back(line);
			}
		}
		column = column_end;
	}
	return starts;
}

bool HasLetter(const string &text) {
	return std::any_of(text.begin(), text.end(), [](unsigned char c) { return isalpha(c) || c >= 0x80; });
}

// "2.1", "IV." or "B." in front of a section's title.
bool IsSectionNumber(const string &text) {
	return isupper(static_cast<unsigned char>(text[0])) != 0
	           ? text.back() == '.' && (text.size() == 2 || text.find_first_not_of("IVX.") == string::npos)
	           : isdigit(static_cast<unsigned char>(text[0])) &&
	                 text.find_first_not_of("0123456789.") == string::npos && text.find('.') != string::npos;
}

// "Table 3" or "Fig. 2.1" starts a caption, which is no heading even in bold type.
bool IsCaption(const std::vector<Span> &words) {
	static const std::set<string> names = {"table", "tabelle", "tableau", "tabla",    "figure",
	                                       "fig.",  "figura",  "abb.",    "abbildung"};
	return words.size() > 1 && names.count(StringUtil::Lower(words[0].text)) > 0 &&
	       isdigit(static_cast<unsigned char>(words[1].text[0]));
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

static constexpr int64_t STYLED_HEADING_MAX_CHARS = 100;

// A short paragraph in the size of the body that is a heading by its style.
bool IsHeadingByStyle(LineIterator begin, LineIterator end, double body_size) {
	const auto words = JoinLines(begin, end);
	const auto text = PlainText(words);
	if (end - begin > 2 || Utf8CodepointCount(text) >= STYLED_HEADING_MAX_CHARS || !HasLetter(text) ||
	    strchr(".,;:", text.back()) != nullptr || HasDottedLeader(text) || IsCaption(words)) {
		return false;
	}
	const bool bold = std::all_of(words.begin(), words.end(), [](const Span &word) { return word.style.bold; });
	const bool italic = std::all_of(words.begin(), words.end(), [](const Span &word) { return word.style.italic; });
	const bool numbered = words.size() > 1 && IsSectionNumber(words.front().text);
	return bold || (numbered && end - begin == 1 && (italic || IsInCapitals(*begin, body_size)));
}

string ParagraphToMarkdown(LineIterator begin, LineIterator end) {
	string out = StartsWithLetterMarker(*begin) ? "- " : "";
	// Entries of a table of contents keep their lines, by two spaces at their ends.
	for (auto line = begin; line != end; ++line) {
		const bool last = line + 1 == end;
		if (last || HasDottedLeader(line->text)) {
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

// How deep the items of a list are nested, from where they start on the page.
class ListNesting {
public:
	size_t Depth(const ElemLine &line, int page_number) {
		if (page_number != page || line.reading_y0 < previous_y0) {
			lefts.clear();
		}
		page = page_number;
		previous_y0 = line.reading_y0;
		const double tolerance = 0.7 * (line.y1 - line.y0);
		while (!lefts.empty() && line.x0 < lefts.back() - tolerance) {
			lefts.pop_back();
		}
		if (lefts.empty() || line.x0 > lefts.back() + tolerance) {
			lefts.push_back(line.x0);
		}
		return lefts.size() - 1;
	}

private:
	std::vector<double> lefts;
	double previous_y0 = 0.0;
	int page = 0;
};

// Heading levels from the text sizes in use: the largest is level 1. Headings no larger
// than the body come below all of those.
class HeadingLevels {
public:
	HeadingLevels(const std::vector<PdfElementRow> &elements, bool is_ocr) {
		std::vector<double> all;
		for (auto &element : elements) {
			if (element.element_type == "heading" && element.relative_size >= ELEM_HEADING_SIZE_RATIO) {
				all.push_back(element.relative_size);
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
	}
	size_t Level(double relative_size) const {
		size_t level = 1;
		if (relative_size < ELEM_HEADING_SIZE_RATIO) {
			level += sizes.size();
		} else {
			while (level < sizes.size() && relative_size <= sizes[level]) {
				level++;
			}
		}
		return MinValue<size_t>(level, 6);
	}

private:
	std::vector<double> sizes; // the largest of each level
};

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
	}
	bool Contains(const PdfElementRow &element) const {
		if (element.relative_size >= ELEM_HEADING_SIZE_RATIO) {
			// Larger type is good evidence of a heading, so its text must repeat as well.
			auto text = texts.find(element.text);
			return text != texts.end() && text->second >= 3;
		}
		auto height = heights.find(Height(element));
		return height != heights.end() && height->second >= min_pages;
	}

private:
	static int64_t Height(const PdfElementRow &element) {
		return std::llround(element.y0 / 2.0);
	}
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

string ToMarkdown(std::vector<PdfElementPage> &pages) {
	if (IsTypewritten(pages)) {
		for (auto &page : pages) {
			for (auto &line : page.lines) {
				for (auto &word : line.words) {
					word.style.monospaced = false;
				}
			}
		}
	}
	const auto elements = ClassifyElements(pages);
	const RunningLines running_lines(pages, elements);
	const HeadingLevels levels(
	    elements, std::any_of(pages.begin(), pages.end(), [](const PdfElementPage &p) { return p.is_ocr; }));
	string out;
	ListNesting nesting;
	bool after_list_item = false;
	auto add = [&](const string &block, bool is_list_item) {
		out += (out.empty() || (after_list_item && is_list_item) ? "" : "\n") + block;
		after_list_item = is_list_item;
	};
	auto add_heading = [&](double relative_size, LineIterator begin, LineIterator end) {
		add(string(levels.Level(relative_size), '#') + " " + PlainText(JoinLines(begin, end)) + "\n", false);
	};
	auto page = pages.begin();
	for (auto element = elements.begin(); element != elements.end(); ++element) {
		while (page->page_number != element->page_number) {
			++page;
		}
		const auto begin = page->lines.begin() + element->first_line;
		auto end = page->lines.begin() + element->end_line;
		const bool is_heading_by_size = element->relative_size >= ELEM_HEADING_SIZE_RATIO;
		const bool may_be_heading =
		    !running_lines.Contains(*element) && !IsTurned(*page, *begin) && HasLetter(element->text);
		if (begin->table >= 0) {
			add(TableToMarkdown(page->tables[begin->table].cells), false);
			continue;
		}
		if (!is_heading_by_size && std::all_of(begin, end, IsMonospaced)) {
			// Blank lines divide code into several elements.
			while (element + 1 != elements.end() && element[1].page_number == element->page_number &&
			       page->lines[element[1].first_line].table < 0 &&
			       std::all_of(end, page->lines.begin() + element[1].end_line, IsMonospaced)) {
				++element;
				end = page->lines.begin() + element->end_line;
			}
			add(CodeToMarkdown(begin, end), false);
			continue;
		}
		if (element->element_type == "heading" && may_be_heading && !HasDottedLeader(begin->text)) {
			add_heading(element->relative_size, begin, end);
			continue;
		}
		auto starts = ParagraphStarts(begin, end);
		starts.push_back(end);
		const bool is_list_item = element->element_type == "list_item";
		const string indent = is_list_item ? string(4 * nesting.Depth(*begin, element->page_number), ' ') : "";
		for (size_t i = 0; i + 1 < starts.size(); i++) {
			const auto from = starts[i], to = starts[i + 1];
			if (is_list_item && i == 0) {
				add(indent + ListItemToMarkdown(from, to), true);
			} else if (may_be_heading && IsHeadingByStyle(from, to, element->font_size / element->relative_size)) {
				add_heading(1.0, from, to);
			} else {
				// A paragraph set in from the marker belongs to its item.
				const bool in_item = is_list_item && from->x0 - begin->x0 > 0.7 * (begin->y1 - begin->y0);
				add((in_item ? indent + "    " : "") + ParagraphToMarkdown(from, to), StartsWithLetterMarker(*from));
			}
		}
	}
	return out;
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
