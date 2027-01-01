// Table engine: words and ruling lines into grids of cells.
#include "pdf_table_grid.hpp"
#include "pdf_elements.hpp"
#include "pdf_ruled_tables.hpp"

#include <limits>
#include <numeric>
#include <set>

namespace duckdb {
namespace pdf {

// Some fonts, bullets most of all, claim several lines of height for each character. Boxes
// this much taller than the type size are cut to the character.
static constexpr double MAX_BOX_HEIGHT = 1.8;

std::vector<LayoutWord> TableWordsFromBoxes(const std::vector<pdf_page::Word> &boxes) {
	std::vector<LayoutWord> words;
	words.reserve(boxes.size());
	for (auto &box : boxes) {
		auto word = LayoutWordFromBox(box);
		if (box.rotation != 0 || box.y1 - box.y0 <= MAX_BOX_HEIGHT * word.font_size || word.font_size <= 0.0) {
			word.x0 = box.x0;
			word.y0 = box.y0;
			word.x1 = box.x1;
			word.y1 = box.y1;
		}
		words.push_back(std::move(word));
	}
	return words;
}

// A box as it lies when the page is turned until text with this many quarter turns is
// upright. `size` is at least the page's width and height, so that all positions stay positive.
static void TurnUpright(int rotation, double size, double &x0, double &y0, double &x1, double &y1) {
	const double left = x0, top = y0, right = x1, bottom = y1;
	if (rotation == 1) {
		x0 = top, y0 = size - right, x1 = bottom, y1 = size - left;
	} else if (rotation == 2) {
		x0 = size - right, y0 = size - bottom, x1 = size - left, y1 = size - top;
	} else if (rotation == 3) {
		x0 = size - bottom, y0 = left, x1 = size - top, y1 = right;
	}
}

static double PageExtent(const std::vector<LayoutWord> &words, const std::vector<pdf_page::Rule> &rules) {
	double size = 0.0;
	for (auto &word : words) {
		size = std::max({size, word.x1, word.y1});
	}
	for (auto &rule : rules) {
		size = std::max({size, rule.x1, rule.y1});
	}
	return size;
}

// A table without rules, as large as the words it is made of.
static PageTable TableAround(std::vector<std::vector<string>> cells, const std::vector<LayoutWord> &words) {
	PageTable table;
	table.cells = std::move(cells);
	table.x0 = words.front().x0;
	table.y0 = words.front().y0;
	table.x1 = words.front().x1;
	table.y1 = words.front().y1;
	for (auto &word : words) {
		table.x0 = std::min(table.x0, word.x0);
		table.y0 = std::min(table.y0, word.y0);
		table.x1 = std::max(table.x1, word.x1);
		table.y1 = std::max(table.y1, word.y1);
	}
	return table;
}

// Cluster 1-D positions that fall within `tol` of an existing cluster centroid.
// Returns sorted cluster centroids.
static std::vector<double> Cluster1D(std::vector<double> vals, double tol) {
	std::vector<double> centers;
	if (vals.empty()) {
		return centers;
	}
	std::sort(vals.begin(), vals.end());
	std::vector<double> bucket;
	for (double v : vals) {
		if (bucket.empty() || (v - bucket.back()) <= tol) {
			bucket.push_back(v);
		} else {
			centers.push_back(Median(bucket));
			bucket.clear();
			bucket.push_back(v);
		}
	}
	if (!bucket.empty()) {
		centers.push_back(Median(bucket));
	}
	return centers;
}

// Words further apart than this many characters stand in different cells.
constexpr double CELL_GAP_IN_CHARACTERS = 1.8;

static uint32_t Utf8Next(const string &text, size_t &position);

// Chinese, Japanese and Korean characters are as wide as two Latin ones.
static size_t WidthInCharacters(const string &text) {
	size_t width = 0;
	for (size_t i = 0; i < text.size();) {
		const uint32_t c = Utf8Next(text, i);
		width += (c >= 0x2E80 && c < 0xD7B0) || (c >= 0xF900 && c < 0xFB00) || (c >= 0xFF00 && c < 0xFF61) ? 2 : 1;
	}
	return width;
}

static double MedianCharacterWidth(const std::vector<LayoutWord> &words) {
	std::vector<double> widths;
	for (auto &word : words) {
		const size_t characters = WidthInCharacters(word.text);
		if (word.x1 > word.x0 && characters > 0 && word.rotation % 2 == 0) {
			widths.push_back((word.x1 - word.x0) / static_cast<double>(characters));
		}
	}
	return Median(widths);
}

// Sizes measured on the words of a page or of one table.
struct TextMetrics {
	double line_height = 0.0;
	double character_width = 0.0;

	explicit TextMetrics(const std::vector<LayoutWord> &words) {
		std::vector<double> heights;
		for (auto &word : words) {
			if (word.y1 > word.y0) {
				heights.push_back(word.y1 - word.y0);
			}
		}
		line_height = Median(std::move(heights));
		line_height = line_height > 0 ? line_height : 10.0;
		character_width = MedianCharacterWidth(words);
		character_width = character_width > 0 ? character_width : 0.5 * line_height;
	}
	double CellGap() const {
		return CELL_GAP_IN_CHARACTERS * character_width;
	}
	double EdgeTolerance() const {
		return 1.5 * character_width;
	}
};

struct ProvCell {
	double x0 = 0, x1 = 0, y0 = 0, y1 = 0;
	double baseline = 0;
	double font_size = 0;
	string text;
	size_t row = 0;
	size_t baseline_count = 0;
	size_t font_count = 0;
	bool starts_with_bullet = false;
};

// A font can draw its leader dots without saying which character they are.
static const string UNKNOWN_CHARACTER = "\xEF\xBF\xBD";

// The number of characters at the end of the text that only lead to the next column, and
// where they start.
static size_t TrailingLeader(const string &text, size_t &start) {
	size_t dots = 0;
	start = text.size();
	while (start > 0) {
		if (text[start - 1] == '.' || text[start - 1] == ' ') {
			dots += text[--start] == '.';
		} else if (start >= UNKNOWN_CHARACTER.size() &&
		           text.compare(start - UNKNOWN_CHARACTER.size(), UNKNOWN_CHARACTER.size(), UNKNOWN_CHARACTER) == 0) {
			start -= UNKNOWN_CHARACTER.size();
			dots++;
		} else {
			break;
		}
	}
	return dots;
}

bool HasDottedLeader(const string &text) {
	int run = 0;
	for (size_t i = 0; i < text.size(); i++) {
		if (text.compare(i, UNKNOWN_CHARACTER.size(), UNKNOWN_CHARACTER) == 0) {
			run++;
			i += UNKNOWN_CHARACTER.size() - 1;
		} else {
			run = text[i] == '.' ? run + 1 : text[i] == ' ' ? run : 0;
		}
		if (run >= 5) {
			return true;
		}
	}
	return false;
}

// The character at `position`, which moves on to the next one.
static uint32_t Utf8Next(const string &text, size_t &position) {
	const auto first = static_cast<unsigned char>(text[position++]);
	const int more = first >= 0xF0 ? 3 : first >= 0xE0 ? 2 : first >= 0xC0 ? 1 : 0;
	uint32_t c = more == 0 ? first : first & (0x3F >> more);
	for (int i = 0; i < more && position < text.size(); i++) {
		c = (c << 6) | (static_cast<unsigned char>(text[position++]) & 0x3F);
	}
	return c;
}

enum class CharacterKind { LETTER, DIGIT, SIGN };

static CharacterKind KindOf(uint32_t c) {
	if (c < 0x80) {
		return std::isalpha(static_cast<int>(c))   ? CharacterKind::LETTER
		       : std::isdigit(static_cast<int>(c)) ? CharacterKind::DIGIT
		                                           : CharacterKind::SIGN;
	}
	// Arabic, Persian, Devanagari, Bengali, Thai and full-width digits.
	for (uint32_t zero : {0x660, 0x6F0, 0x966, 0x9E6, 0xE50, 0xFF10}) {
		if (c >= zero && c < zero + 10) {
			return CharacterKind::DIGIT;
		}
	}
	// Latin-1 signs, the blocks of punctuation, currencies, arrows and shapes, and the
	// punctuation of East Asian text.
	const bool is_sign = c < 0xC0 || (c >= 0x2000 && c < 0x2C00) || (c >= 0x3000 && c < 0x3040) ||
	                     (c >= 0xE000 && c < 0xF900) || (c >= 0xFF00 && c < 0xFF21);
	return is_sign ? CharacterKind::SIGN : CharacterKind::LETTER;
}

// A value rather than words: it has more digits and signs than letters.
static bool IsValue(const string &text) {
	size_t letters = 0, others = 0;
	for (size_t i = 0; i < text.size();) {
		const uint32_t c = Utf8Next(text, i);
		if (c != ' ') {
			const bool is_letter = KindOf(c) == CharacterKind::LETTER;
			letters += is_letter;
			others += !is_letter;
		}
	}
	return others > letters;
}

static bool HasDigit(const string &text) {
	for (size_t i = 0; i < text.size();) {
		if (KindOf(Utf8Next(text, i)) == CharacterKind::DIGIT) {
			return true;
		}
	}
	return false;
}

static bool IsNumber(const string &text) {
	return IsValue(text) && HasDigit(text);
}

// A single word with a digit, such as the "C2" or "A-14" of a list of codes, is an entry of
// its own and not the rest of a sentence.
static bool IsCode(const string &text) {
	return text.find(' ') == string::npos && HasDigit(text);
}

// The number of a footnote, as in "1,800 (1)", and the time after a date belong to the
// value before them.
static bool CompletesValue(const string &text) {
	return (text.size() <= 4 && text.front() == '(' && text.back() == ')') || text.find(':') != string::npos;
}

// A number written out with its separators, as "1,364,492" or "12.75%", is complete. The
// parts of "1 364 492" are not.
static bool IsCompleteNumber(const string &text) {
	if (text.size() >= 2 && text.back() == '%') {
		return IsNumber(text);
	}
	return text.size() >= 4 && std::isdigit(static_cast<unsigned char>(text.front())) &&
	       std::isdigit(static_cast<unsigned char>(text.back())) &&
	       text.find_first_not_of("0123456789.,") == string::npos && text.find_first_of(".,") != string::npos;
}

// Two numbers do not form a phrase, so a smaller gap than between words separates them.
constexpr double NUMBER_GAP_SHARE = 0.5;

// Whether two neighbouring words of a line stand in different cells: the gap is wide,
// the first is dots that lead to a value, or both are values and a gutter runs between.
static bool CellEndsBetween(const LayoutWord &word, const LayoutWord &next, double gap_tol,
                            const std::vector<double> &gutters) {
	const double gap = next.x0 - word.x1;
	if (gap > gap_tol || HasDottedLeader(word.text) || (IsCompleteNumber(word.text) && IsCompleteNumber(next.text))) {
		return true;
	}
	if (gap > NUMBER_GAP_SHARE * gap_tol && IsNumber(word.text) && IsNumber(next.text) && !CompletesValue(next.text)) {
		return true;
	}
	const auto gutter = std::lower_bound(gutters.begin(), gutters.end(), word.x1 - 1.0);
	return gutter != gutters.end() && *gutter <= next.x0 + 1.0 && IsValue(word.text) &&
	       (IsValue(next.text) || IsCode(next.text));
}

static bool IsCurrencySign(const string &text) {
	return text == "$" || text == "US$" || text == "\u20AC" || text == "\u00A3" || text == "\u00A5";
}

// In "Salaries  $  1,310 $  1,266" the signs stand before their values, in a column of their
// own that can come close to the value before it. In "1.310 € 1.266 €" they stand behind.
static bool HasLeadingSigns(const std::vector<LayoutWord> &row) {
	size_t signs = 0;
	for (auto &word : row) {
		if (IsCurrencySign(word.text)) {
			signs++;
		} else if (signs == 0 && IsNumber(word.text)) {
			return false;
		}
	}
	return signs >= 2;
}

// The words of one cell and line, given from left to right, as text.
static string LineText(const std::vector<LayoutWord> &line) {
	std::vector<size_t> order(line.size());
	std::iota(order.begin(), order.end(), size_t(0));
	LayoutTurnLine(line, order);
	string text;
	for (const size_t i : order) {
		if (!text.empty()) {
			text.push_back(' ');
		}
		text += line[i].text;
	}
	return text;
}

// Group words of one geometric row into provisional cells by small x-gaps.
static std::vector<ProvCell> GroupRowIntoCells(std::vector<LayoutWord> row, double gap_tol, size_t row_idx,
                                               const std::vector<double> &gutters = {}) {
	std::vector<ProvCell> cells;
	if (row.empty()) {
		return cells;
	}
	std::sort(row.begin(), row.end(), [](const LayoutWord &a, const LayoutWord &b) { return a.x0 < b.x0; });
	ProvCell cur;
	cur.x0 = row[0].x0;
	cur.x1 = row[0].x1;
	cur.y0 = row[0].y0;
	cur.y1 = row[0].y1;
	cur.baseline = row[0].y1;
	cur.baseline_count = 1;
	if (row[0].font_size > 0) {
		cur.font_size = row[0].font_size;
		cur.font_count = 1;
	}
	cur.row = row_idx;
	size_t first = 0; // word of the cell
	const bool leading_signs = HasLeadingSigns(row);
	auto text_until = [&](size_t end) {
		return LineText(
		    {row.begin() + static_cast<std::ptrdiff_t>(first), row.begin() + static_cast<std::ptrdiff_t>(end)});
	};
	for (size_t i = 1; i < row.size(); ++i) {
		const bool starts_value = leading_signs && IsCurrencySign(row[i].text) && IsNumber(row[i - 1].text);
		if (!starts_value && !CellEndsBetween(row[i - 1], row[i], gap_tol, gutters)) {
			cur.x1 = std::max(cur.x1, row[i].x1);
			cur.x0 = std::min(cur.x0, row[i].x0);
			cur.y0 = std::min(cur.y0, row[i].y0);
			cur.y1 = std::max(cur.y1, row[i].y1);
			cur.baseline = (cur.baseline * static_cast<double>(cur.baseline_count) + row[i].y1) /
			               static_cast<double>(cur.baseline_count + 1);
			cur.baseline_count++;
			if (row[i].font_size > 0) {
				cur.font_size = (cur.font_size * static_cast<double>(cur.font_count) + row[i].font_size) /
				                static_cast<double>(cur.font_count + 1);
				cur.font_count++;
			}
		} else {
			cur.text = text_until(i);
			cur.starts_with_bullet = ElemIsListMarkerLine(cur.text);
			cells.push_back(std::move(cur));
			cur = ProvCell {};
			first = i;
			cur.x0 = row[i].x0;
			cur.x1 = row[i].x1;
			cur.y0 = row[i].y0;
			cur.y1 = row[i].y1;
			cur.baseline = row[i].y1;
			cur.baseline_count = 1;
			if (row[i].font_size > 0) {
				cur.font_size = row[i].font_size;
				cur.font_count = 1;
			}
			cur.row = row_idx;
		}
	}
	cur.text = text_until(row.size());
	cur.starts_with_bullet = ElemIsListMarkerLine(cur.text);
	cells.push_back(std::move(cur));
	return cells;
}

// A column of a table without rules: a stretch of the page between two gutters.
struct ColumnBand {
	double from = 0.0;
	double to = 0.0;
};

static bool HasCentredCell(const ColumnBand &column, const std::vector<std::vector<ProvCell>> &row_cells) {
	return std::any_of(row_cells.begin(), row_cells.end(), [&](const std::vector<ProvCell> &cells) {
		return std::any_of(cells.begin(), cells.end(), [&](const ProvCell &cell) {
			const double center = 0.5 * (cell.x0 + cell.x1);
			return cells.size() >= 2 && center >= column.from && center <= column.to;
		});
	});
}

// Whether a cell stands in the gutter between two columns that its own line leaves empty.
static bool IsCentredOverColumns(const ProvCell &cell, const std::vector<ProvCell> &line,
                                 const std::vector<ColumnBand> &columns) {
	const auto right =
	    std::find_if(columns.begin(), columns.end(), [&](const ColumnBand &column) { return column.from >= cell.x1; });
	if (right == columns.begin() || right == columns.end() || (right - 1)->to > cell.x0) {
		return false;
	}
	return std::none_of(line.begin(), line.end(), [&](const ProvCell &other) {
		return (other.x0 < right->to && other.x1 > right->from) ||
		       (other.x0 < (right - 1)->to && other.x1 > (right - 1)->from);
	});
}

// Find the columns by looking down the page: a gutter is a stretch that hardly any row
// writes in. A heading that spans columns crosses gutters, so a few rows may.
static std::vector<ColumnBand> FindColumns(const std::vector<std::vector<ProvCell>> &row_cells) {
	std::vector<std::pair<double, int>> edges;
	int tabular_rows = 0;
	for (auto &cells : row_cells) {
		if (cells.size() < 2) {
			continue;
		}
		tabular_rows++;
		for (auto &cell : cells) {
			edges.emplace_back(cell.x0, 1);
			edges.emplace_back(cell.x1, -1);
		}
	}
	std::sort(edges.begin(), edges.end());
	const int crossing = tabular_rows < 4 ? 0 : std::max(1, tabular_rows / 8);
	std::vector<ColumnBand> columns;
	int rows_here = 0;
	for (auto &edge : edges) {
		const int before = rows_here;
		rows_here += edge.second;
		if (before <= crossing && rows_here > crossing) {
			columns.push_back({edge.first, edge.first});
		} else if (before > crossing && rows_here <= crossing) {
			columns.back().to = edge.first;
		}
	}
	// Where a wide heading and a wide cell happen to overlap is not a column: no cell is
	// centred there.
	columns.erase(std::remove_if(columns.begin(), columns.end(),
	                             [&](const ColumnBand &column) { return !HasCentredCell(column, row_cells); }),
	              columns.end());
	// Cells that stand where few rows write are a sparse column of their own, but a heading
	// centred over several columns is not: it has no neighbours in its line.
	const std::vector<ColumnBand> dense = columns;
	for (auto &cells : row_cells) {
		for (auto &cell : cells) {
			bool in_column = cells.size() < 2 || IsCentredOverColumns(cell, cells, dense);
			for (auto &column : columns) {
				in_column = in_column || (cell.x0 < column.to && cell.x1 > column.from);
			}
			if (!in_column) {
				columns.push_back({cell.x0, cell.x1});
			}
		}
	}
	std::sort(columns.begin(), columns.end(), [](const ColumnBand &l, const ColumnBand &r) { return l.from < r.from; });
	return columns;
}

// Typewritten lists set their columns no further apart than words. There, an entry begins at
// the same place in nearly every row, or ends there, while the entry on its other side
// ends or begins anywhere. Cuts each column where that is so.
static void CutAtSharedEdges(std::vector<ColumnBand> &columns, const std::vector<std::vector<LayoutWord>> &rows) {
	constexpr double SAME_EDGE = 1.0;
	constexpr size_t FEWEST_ROWS = 5;
	struct Gap {
		double from, to;
		size_t row;
	};
	std::vector<Gap> gaps;
	std::vector<std::vector<LayoutWord>> lines = rows;
	for (size_t r = 0; r < lines.size(); r++) {
		auto &line = lines[r];
		std::sort(line.begin(), line.end(), [](const LayoutWord &a, const LayoutWord &b) { return a.x0 < b.x0; });
		for (size_t i = 1; i < line.size(); i++) {
			if (line[i].x0 > line[i - 1].x1) {
				gaps.push_back({line[i - 1].x1, line[i].x0, r});
			}
		}
	}
	// Whether the gaps that share one edge at `at` vary at the other one.
	const auto is_edge = [&](double at, bool begins) {
		std::set<size_t> sharing;
		std::vector<double> others;
		for (auto &gap : gaps) {
			if (std::fabs((begins ? gap.to : gap.from) - at) <= SAME_EDGE && sharing.insert(gap.row).second) {
				others.push_back(begins ? gap.from : gap.to);
			}
		}
		size_t reaching = 0, crossing = 0;
		for (auto &line : lines) {
			reaching += line.front().x0 < at - SAME_EDGE && line.back().x1 > at + SAME_EDGE;
			crossing += std::any_of(line.begin(), line.end(), [&](const LayoutWord &word) {
				return word.x0 < at - SAME_EDGE && word.x1 > at + SAME_EDGE;
			});
		}
		if (sharing.size() < FEWEST_ROWS || sharing.size() * 5 < reaching * 4 || crossing * 8 > reaching) {
			return false;
		}
		const double usual = Median(others);
		const auto elsewhere = std::count_if(others.begin(), others.end(),
		                                     [&](double other) { return std::fabs(other - usual) > SAME_EDGE; });
		return static_cast<size_t>(elsewhere) * 3 >= others.size();
	};
	std::vector<ColumnBand> parts;
	for (auto column : columns) {
		std::vector<double> begins, ends;
		for (auto &gap : gaps) {
			if (gap.to > column.from + SAME_EDGE && gap.to < column.to - SAME_EDGE) {
				begins.push_back(gap.to);
			}
			if (gap.from > column.from + SAME_EDGE && gap.from < column.to - SAME_EDGE) {
				ends.push_back(gap.from);
			}
		}
		std::vector<std::pair<double, bool>> edges;
		for (double at : Cluster1D(begins, 0.5)) {
			if (is_edge(at, true)) {
				edges.emplace_back(at, true);
			}
		}
		for (double at : Cluster1D(ends, 0.5)) {
			if (is_edge(at, false)) {
				edges.emplace_back(at, false);
			}
		}
		std::sort(edges.begin(), edges.end());
		for (auto &edge : edges) {
			// One gap can have a shared edge on both sides.
			const double space = TextMetrics(rows.front()).character_width;
			const double left_end = edge.second ? edge.first - 0.2 * space : edge.first;
			const double right_start = edge.second ? edge.first : edge.first + 0.2 * space;
			if (left_end <= column.from + space) {
				continue;
			}
			parts.push_back({column.from, left_end});
			column.from = right_start;
		}
		parts.push_back(column);
	}
	columns = std::move(parts);
}

// The first column a cell reaches into, or the nearest one.
static size_t ColumnOf(const ProvCell &cell, const std::vector<ColumnBand> &columns) {
	size_t nearest = 0;
	double nearest_distance = 1e300;
	for (size_t c = 0; c < columns.size(); c++) {
		const double distance = std::max(columns[c].from - cell.x1, cell.x0 - columns[c].to);
		// A cell that only brushes a column belongs to the next.
		if (distance < 0 && -distance >= 0.25 * std::min(cell.x1 - cell.x0, columns[c].to - columns[c].from)) {
			return c;
		}
		if (distance < nearest_distance) {
			nearest_distance = distance;
			nearest = c;
		}
	}
	return nearest;
}

// Whether `next` can be the rest of `cell` on a new line: a line breaks where the next
// word does not fit before the column's right edge.
static bool Wraps(const ProvCell &cell, const ProvCell &next, double right_edge) {
	if (IsValue(cell.text) && IsValue(next.text)) {
		return false;
	}
	const size_t characters = Utf8CodepointCount(next.text);
	const size_t first_word = Utf8CodepointCount(next.text.substr(0, next.text.find(' ')));
	const double width = (next.x1 - next.x0) * static_cast<double>(first_word) / static_cast<double>(characters);
	const double column_width = right_edge - cell.x0;
	return cell.x1 + width > right_edge - 0.05 * column_width && cell.x1 - cell.x0 > 0.7 * column_width;
}

static void AppendCell(ProvCell &cell, const ProvCell &next) {
	if (cell.text.empty()) {
		cell = next;
		return;
	}
	cell.text += ' ' + next.text;
	cell.x0 = std::min(cell.x0, next.x0);
	cell.x1 = std::max(cell.x1, next.x1);
	cell.y0 = std::min(cell.y0, next.y0);
	cell.y1 = std::max(cell.y1, next.y1);
	cell.starts_with_bullet = cell.starts_with_bullet || next.starts_with_bullet;
}

static size_t FilledCells(const std::vector<ProvCell> &row) {
	return static_cast<size_t>(
	    std::count_if(row.begin(), row.end(), [](const ProvCell &cell) { return !cell.text.empty(); }));
}

// Where rows are set apart by rules or by more space than the lines of one cell, those show
// which lines form a row. `starts` says for each line whether it begins such a group. The
// groups are rows when their lines are wrapped text: no value stands under another, and
// nearly every line ends where the next word would not have fitted.
static bool AreRowsOfWrappedLines(const std::vector<std::vector<ProvCell>> &grid, const std::vector<bool> &starts) {
	const size_t columns = grid.front().size();
	std::vector<double> right_edges(columns, 0.0);
	for (auto &row : grid) {
		for (size_t c = 0; c < columns && FilledCells(row) >= 2; c++) {
			right_edges[c] = std::max(right_edges[c], row[c].x1);
		}
	}
	size_t groups = 1, below = 0, wrapped = 0;
	std::vector<const ProvCell *> above(columns, nullptr);
	for (size_t r = 0; r < grid.size(); r++) {
		if (r > 0 && starts[r]) {
			groups++;
			std::fill(above.begin(), above.end(), nullptr);
		}
		for (size_t c = 0; c < columns; c++) {
			const auto &cell = grid[r][c];
			if (cell.text.empty()) {
				continue;
			}
			if (above[c]) {
				if (IsValue(above[c]->text) && IsValue(cell.text)) {
					return false;
				}
				const auto characters = static_cast<double>(Utf8CodepointCount(cell.text));
				const auto first_word =
				    static_cast<double>(Utf8CodepointCount(cell.text.substr(0, cell.text.find(' '))));
				below++;
				wrapped += above[c]->x1 + (cell.x1 - cell.x0) * (first_word + 0.5) / characters > right_edges[c] - 1.0;
			}
			above[c] = &cell;
		}
	}
	return groups >= 3 && wrapped * 5 >= below * 4;
}

// Lines that a rule parts from the line above.
static std::vector<bool> StartsBelowRules(const std::vector<std::vector<ProvCell>> &grid,
                                          const std::vector<double> &rules) {
	std::vector<bool> starts(grid.size(), true);
	const auto middle = [&](size_t r) {
		const auto cell =
		    std::find_if(grid[r].begin(), grid[r].end(), [](const ProvCell &c) { return !c.text.empty(); });
		return cell == grid[r].end() ? 0.0 : 0.5 * (cell->y0 + cell->y1);
	};
	for (size_t r = 1; r < grid.size(); r++) {
		starts[r] = RuledGrid::Band(rules, middle(r)) != RuledGrid::Band(rules, middle(r - 1));
	}
	return starts;
}

// Lines that stand clearly further from the line above than the closest lines do.
static std::vector<bool> StartsBelowGaps(const std::vector<std::vector<ProvCell>> &grid) {
	std::vector<double> gaps(1, 0.0), heights;
	double bottom = 0.0;
	for (size_t r = 0; r < grid.size(); r++) {
		double top = std::numeric_limits<double>::max(), row_bottom = 0.0;
		for (auto &cell : grid[r]) {
			if (!cell.text.empty()) {
				top = std::min(top, cell.y0);
				row_bottom = std::max(row_bottom, cell.y1);
				heights.push_back(cell.y1 - cell.y0);
			}
		}
		if (r > 0) {
			gaps.push_back(top - bottom);
		}
		bottom = row_bottom;
	}
	const double closest = *std::min_element(gaps.begin() + 1, gaps.end());
	std::vector<bool> starts;
	for (double gap : gaps) {
		starts.push_back(starts.empty() || gap > closest + 0.2 * Median(heights));
	}
	return starts;
}

static void JoinGroups(std::vector<std::vector<ProvCell>> &grid, const std::vector<bool> &starts) {
	std::vector<std::vector<ProvCell>> out;
	for (size_t r = 0; r < grid.size(); r++) {
		if (out.empty() || starts[r]) {
			out.push_back(std::move(grid[r]));
			continue;
		}
		for (size_t c = 0; c < grid[r].size(); c++) {
			if (!grid[r][c].text.empty()) {
				AppendCell(out.back()[c], grid[r][c]);
			}
		}
	}
	grid = std::move(out);
}

// Whether a line that holds only a label goes on with the label above: it begins in the
// middle of a phrase, and the label below is not set in under it as under a heading.
static bool ContinuesLabel(const std::vector<std::vector<ProvCell>> &grid, size_t r, const ProvCell &above) {
	const auto &label = grid[r].front();
	if (label.text.empty() || above.text.empty() || FilledCells(grid[r]) != 1 || IsNumber(label.text)) {
		return false;
	}
	const auto first = static_cast<unsigned char>(label.text.front());
	return (std::islower(first) || first == '(') && label.y0 - above.y1 < 0.6 * (label.y1 - label.y0);
}

static bool IsHeadingOfIndentedLabels(const std::vector<std::vector<ProvCell>> &grid, size_t r) {
	const auto &label = grid[r].front();
	return FilledCells(grid[r]) == 1 && !label.text.empty() && r + 1 < grid.size() &&
	       !grid[r + 1].front().text.empty() && grid[r + 1].front().x0 > label.x0 + 0.3 * (label.y1 - label.y0);
}

// Whether two lines are set the same way in one cell: to the left, to the right or centred.
static bool SharesEdge(const ProvCell &cell, const ProvCell &below) {
	constexpr double SAME_EDGE = 1.0;
	return std::fabs(cell.x0 - below.x0) <= SAME_EDGE || std::fabs(cell.x1 - below.x1) <= SAME_EDGE ||
	       std::fabs(cell.x0 + cell.x1 - below.x0 - below.x1) <= 2.0 * SAME_EDGE;
}

// A name over a group of columns is a row of its own, although it belongs to the same
// heading as the names below it.
static void KeepNamesOfGroups(const std::vector<std::vector<ProvCell>> &grid, std::vector<bool> &starts) {
	for (size_t r = 1; r < grid.size() && !starts[r]; r++) {
		for (size_t c = 1; c < grid[r].size(); c++) {
			const auto &name = grid[r - 1][c], &below = grid[r][c];
			if (!name.text.empty() && !below.text.empty() && !SharesEdge(name, below)) {
				starts[r] = true;
				return;
			}
		}
	}
}

// Names of several lines often end at the height of the last one, so that the first lines
// stand above most columns with nothing below. Join them when each line stands on the next
// line of its own column. A name over a group of columns does not.
static void JoinNamesThatEndTogether(std::vector<std::vector<ProvCell>> &grid) {
	size_t last = 0;
	while (last < grid.size() && grid[last].front().text.empty()) {
		last++;
	}
	const auto has_value = [](const std::vector<ProvCell> &row) {
		return std::any_of(row.begin(), row.end(), [](const ProvCell &cell) { return IsValue(cell.text); });
	};
	last -= last > 0 && (last == grid.size() || has_value(grid[last]));
	if (last == 0) {
		return;
	}
	for (size_t c = 0; c < grid.front().size(); c++) {
		const ProvCell *below = nullptr;
		for (size_t r = last + 1; r-- > 0;) {
			const auto &cell = grid[r][c];
			if (cell.text.empty()) {
				if (below == nullptr && r < last) {
					continue;
				}
				if (below != nullptr) {
					// Nothing may stand higher up over a gap.
					for (size_t higher = 0; higher < r; higher++) {
						if (!grid[higher][c].text.empty()) {
							return;
						}
					}
					break;
				}
				continue;
			}
			if ((below == nullptr && r < last) || (below != nullptr && !SharesEdge(cell, *below)) ||
			    IsValue(cell.text) || (below != nullptr && below->y0 - cell.y1 > 0.6 * (cell.y1 - cell.y0))) {
				return;
			}
			below = &cell;
		}
	}
	std::vector<bool> starts(grid.size(), true);
	std::fill(starts.begin() + 1, starts.begin() + static_cast<std::ptrdiff_t>(last) + 1, false);
	JoinGroups(grid, starts);
}

// Join the lines of each row. Returns whether rules or space showed what the rows are.
// `rules` are the positions of the rules that run across the whole table.
static bool MergeContinuationCells(std::vector<std::vector<ProvCell>> &grid, const std::vector<double> &rules) {
	if (grid.size() < 2) {
		return false;
	}
	for (auto starts : {StartsBelowRules(grid, rules), StartsBelowGaps(grid)}) {
		KeepNamesOfGroups(grid, starts);
		const auto groups = static_cast<size_t>(std::count(starts.begin(), starts.end(), true));
		if (groups < grid.size() && AreRowsOfWrappedLines(grid, starts)) {
			JoinGroups(grid, starts);
			return true;
		}
	}
	JoinNamesThatEndTogether(grid);
	std::vector<double> right_edges(grid.front().size(), 0.0);
	// The columns as the rows with several cells show them.
	std::vector<ColumnBand> columns(grid.front().size(), {std::numeric_limits<double>::max(), 0.0});
	for (auto &row : grid) {
		const auto filled =
		    std::count_if(row.begin(), row.end(), [](const ProvCell &cell) { return !cell.text.empty(); });
		for (size_t c = 0; c < row.size(); c++) {
			if (!row[c].text.empty()) {
				right_edges[c] = std::max(right_edges[c], row[c].x1);
				if (filled >= 2) {
					columns[c].from = std::min(columns[c].from, row[c].x0);
					columns[c].to = std::max(columns[c].to, row[c].x1);
				}
			}
		}
	}
	// A heading over a group of rows is centred on the table and wider than the value above it.
	const auto is_heading_below_value = [&](const ProvCell &value, const ProvCell &cell, size_t c) {
		return IsValue(value.text) && (cell.x0 < columns[c].from - 1.0 || cell.x1 > columns[c].to + 1.0);
	};
	// When labels stand alone below rows whose label leaves room for more, or at the top,
	// labels alone are the headings of the rows below them.
	const auto starts_in_lower_case = [](const ProvCell &cell) {
		return std::islower(static_cast<unsigned char>(cell.text.front())) != 0;
	};
	size_t headings = 0, wrapped_labels = 0;
	for (size_t i = 1; i < grid.size(); i++) {
		const auto &label = grid[i].front(), &above = grid[i - 1].front();
		if (FilledCells(grid[i]) == 1 && !label.text.empty()) {
			const bool wraps =
			    !above.text.empty() && (starts_in_lower_case(label) || Wraps(above, label, right_edges.front()));
			(wraps ? wrapped_labels : headings)++;
		}
	}
	const bool labels_alone_are_headings = headings >= 2 && headings >= wrapped_labels;
	std::vector<std::vector<ProvCell>> out;
	out.reserve(grid.size());
	out.push_back(grid[0]);
	for (size_t i = 1; i < grid.size(); ++i) {
		const auto &prev = out.back();
		const auto &cur = grid[i];
		if (prev.size() != cur.size() || cur.empty()) {
			out.push_back(cur);
			continue;
		}
		int filled_cur = 0, filled_prev = 0;
		int wrapped = 0;
		// Words without a label in the first column cannot be a row of their own. A label
		// without anything else can: it is the heading of the rows below.
		const bool words_only =
		    cur.front().text.empty() && std::none_of(cur.begin(), cur.end(), [](const ProvCell &cell) {
			    return IsValue(cell.text) || IsCode(cell.text);
		    });
		for (size_t c = 0; c < cur.size(); ++c) {
			bool pc = !prev[c].text.empty();
			bool cc = !cur[c].text.empty();
			filled_prev += pc;
			filled_cur += cc;
			wrapped += pc && cc && !is_heading_below_value(prev[c], cur[c], c) &&
			           (words_only || Wraps(prev[c], cur[c], right_edges[c]));
		}
		const bool is_heading =
		    IsHeadingOfIndentedLabels(grid, i) || (labels_alone_are_headings && filled_cur == 1 &&
		                                           !cur.front().text.empty() && !starts_in_lower_case(cur.front()));
		const bool is_cont = !is_heading && ((filled_cur > 0 && filled_cur < filled_prev && wrapped == filled_cur) ||
		                                     ContinuesLabel(grid, i, prev.front()));
		if (!is_cont) {
			out.push_back(cur);
			continue;
		}
		for (size_t c = 0; c < cur.size(); ++c) {
			if (cur[c].text.empty()) {
				continue;
			}
			AppendCell(out.back()[c], cur[c]);
		}
	}
	grid = std::move(out);
	return false;
}

// Two or three columns of prose line up like a table, but their cells are parts of
// sentences.
static bool IsRunningText(const std::vector<std::vector<string>> &grid) {
	size_t cells = 0, sentences = 0, paragraphs = 0;
	for (auto &row : grid) {
		for (auto &cell : row) {
			cells += !cell.empty();
			sentences += std::count(cell.begin(), cell.end(), ' ') >= 3;
			paragraphs += std::count(cell.begin(), cell.end(), ' ') >= 20;
		}
	}
	return sentences * 100 > cells * 60 || paragraphs * 5 > cells;
}

// Sentences are a table when their rows begin in all columns at once, below short names of
// the columns. The paragraphs of two columns of prose do neither.
static bool IsTableOfSentences(const std::vector<std::vector<string>> &grid) {
	const auto &names = grid.front();
	const auto full = std::count_if(grid.begin(), grid.end(), [](const std::vector<string> &row) {
		return std::none_of(row.begin(), row.end(), [](const string &cell) { return cell.empty(); });
	});
	return grid.size() >= 4 && static_cast<size_t>(full) * 5 >= grid.size() * 4 &&
	       std::all_of(names.begin(), names.end(), [](const string &name) {
		       return !name.empty() && std::count(name.begin(), name.end(), ' ') < 5 && name.back() != '.' &&
		              name.back() != ',';
	       });
}

// Bullets beside their items, perhaps with headings between them. A bullet from a symbol
// font can be any character, but it is the same one each time.
static bool IsBulletList(const std::vector<std::vector<string>> &grid) {
	if (grid.front().size() != 2) {
		return false;
	}
	// The numbers of a list of references, perhaps with its heading.
	const auto references = std::count_if(grid.begin(), grid.end(), [](const std::vector<string> &row) {
		const auto &mark = row.front();
		return mark.size() >= 3 && mark.front() == '[' && mark.back() == ']';
	});
	if (static_cast<size_t>(references) * 4 >= grid.size() * 3) {
		return true;
	}
	string bullet;
	size_t bullets = 0, headings = 0;
	for (auto &row : grid) {
		const auto &mark = row.front();
		if (mark.empty()) {
			continue;
		}
		if (Utf8CodepointCount(mark) != 1 && row.back().empty()) {
			headings++;
			continue;
		}
		if (Utf8CodepointCount(mark) != 1 || std::isalnum(static_cast<unsigned char>(mark[0])) ||
		    (!bullet.empty() && mark != bullet)) {
			return false;
		}
		bullet = mark;
		bullets++;
	}
	return bullets > headings;
}

// Prose beside a chart or a list lines up with it like a column. Most of its lines go on
// with a sentence that began above, and reach the right edge, as descriptions do not.
static bool HasProseColumn(const std::vector<std::vector<ProvCell>> &grid) {
	for (size_t c = 0; c < grid.front().size(); c++) {
		double left = std::numeric_limits<double>::max(), right = 0.0;
		for (auto &row : grid) {
			if (!row[c].text.empty()) {
				left = std::min(left, row[c].x0);
				right = std::max(right, row[c].x1);
			}
		}
		const auto lines = std::count_if(grid.begin(), grid.end(),
		                                 [c](const std::vector<ProvCell> &row) { return !row[c].text.empty(); });
		// The lines of a narrow column hold fewer words, so more of them must agree.
		const auto fewest_spaces = lines >= 10 ? 3 : 5;
		size_t entries = 0, continued = 0, full = 0;
		for (auto &row : grid) {
			const auto &text = row[c].text;
			if (text.empty()) {
				continue;
			}
			entries++;
			continued += std::count(text.begin(), text.end(), ' ') >= fewest_spaces &&
			             std::islower(static_cast<unsigned char>(text[0]));
			full += row[c].x1 > right - 0.1 * (right - left);
		}
		if (continued >= 3 && continued * 2 > entries && full * 3 > entries * 2) {
			return true;
		}
	}
	return false;
}

// The two blocks of lines at the head of a letter stand side by side, but only by chance does a
// line of one belong to a line of the other.
static bool IsPairOfBlocks(const std::vector<std::vector<string>> &grid) {
	const auto phrases = std::count_if(
	    grid.begin(), grid.end(), [](const std::vector<string> &row) { return row.front().find(' ') != string::npos; });
	return grid.front().size() == 2 && grid.size() <= 4 && static_cast<size_t>(phrases) * 2 > grid.size() &&
	       static_cast<size_t>(std::count_if(grid.begin(), grid.end(),
	                                         [](const std::vector<string> &row) { return IsNumber(row.back()); })) *
	               2 <
	           grid.size();
}

// The parts of formulas, which begin or end at an equals sign, without any plain number.
static bool IsFormula(const std::vector<std::vector<string>> &grid) {
	size_t relations = 0;
	for (auto &row : grid) {
		relations += std::any_of(row.begin(), row.end(), [](const string &cell) {
			return !cell.empty() && (cell.compare(0, 2, "= ") == 0 || cell.back() == '=');
		});
		if (std::any_of(row.begin(), row.end(), [](const string &cell) {
			    return HasDigit(cell) && cell.find_first_not_of("0123456789.,%-+$() ") == string::npos;
		    })) {
			return false;
		}
	}
	return relations > 0 && (grid.size() <= 4 || relations * 3 >= grid.size());
}

// The numbers along the axis of a chart go down by the same step from line to line, and the
// grid lines beside them hold little.
static bool HasChartAxis(const std::vector<std::vector<string>> &grid) {
	constexpr size_t FEWEST_LABELS = 5, FEWEST_LABELS_TO_ONE = 4;
	for (size_t c = 0; c < grid.front().size(); c++) {
		std::vector<double> numbers;
		for (auto &row : grid) {
			for (auto &label : StringUtil::Split(row[c], ' ')) {
				if (!label.empty() && label.size() <= 7 && label.find_first_not_of("0123456789.") == string::npos &&
				    std::isdigit(static_cast<unsigned char>(label[0]))) {
					numbers.push_back(std::strtod(label.c_str(), nullptr));
				}
			}
		}
		for (size_t first = 0; first + FEWEST_LABELS_TO_ONE <= numbers.size(); first++) {
			for (size_t second = first + 1; second < std::min(numbers.size(), first + 4); second++) {
				const double step = numbers[first] - numbers[second];
				size_t labels = 2;
				double last = numbers[second];
				for (size_t i = second + 1; i < numbers.size() && step > 0; i++) {
					if (std::fabs(numbers[i] - (last - step)) < 1e-6) {
						labels++;
						last = numbers[i];
					}
				}
				// Years go down by one as well, but not to one or zero.
				if (std::fabs(step - 1.0) < 1e-6 ? labels >= FEWEST_LABELS_TO_ONE && last <= 1.0
				                                 : labels >= FEWEST_LABELS) {
					return true;
				}
			}
		}
	}
	return false;
}

// The labels of a drawing and the parts of a formula leave columns with one entry each.
static bool HasStrayColumns(const std::vector<std::vector<string>> &grid) {
	size_t stray = 0;
	for (size_t c = 0; c < grid.front().size(); c++) {
		size_t entries = 0;
		for (auto &row : grid) {
			entries += !row[c].empty();
		}
		stray += entries < 2;
	}
	return stray * 4 > grid.front().size();
}

// The boxes of a diagram form a grid whose lanes between the boxes stay blank from top to
// bottom. Even the empty columns of a form to fill in have a heading.
static bool HasBlankColumns(const std::vector<std::vector<string>> &grid) {
	size_t blank = 0;
	for (size_t c = 0; c < grid.front().size(); c++) {
		blank += std::all_of(grid.begin(), grid.end(), [c](const std::vector<string> &row) { return row[c].empty(); });
	}
	return blank * 4 > grid.front().size();
}

// Narrow strips between double rules, and gutters that only a heading crosses, hold nothing.
static void DropBlankColumns(std::vector<std::vector<string>> &grid) {
	for (size_t c = grid.empty() ? 0 : grid.front().size(); c-- > 0;) {
		if (std::all_of(grid.begin(), grid.end(), [c](const std::vector<string> &row) { return row[c].empty(); })) {
			for (auto &row : grid) {
				row.erase(row.begin() + static_cast<std::ptrdiff_t>(c));
			}
		}
	}
}

// Dots lead the eye from a label to its value, and typewritten tables draw their rules with
// dashes. Neither is part of a cell.
static void DropFiller(std::vector<std::vector<string>> &grid) {
	for (auto &row : grid) {
		for (auto &cell : row) {
			size_t leader = 0;
			if (TrailingLeader(cell, leader) >= 5) {
				cell.resize(leader);
			}
		}
	}
	grid.erase(std::remove_if(grid.begin(), grid.end(),
	                          [](const std::vector<string> &row) {
		                          size_t dashes = 0;
		                          for (auto &cell : row) {
			                          if (cell.find_first_not_of("-=_ ") != string::npos) {
				                          return false;
			                          }
			                          dashes += cell.size();
		                          }
		                          return dashes >= 5 * row.size() || dashes == 0;
	                          }),
	           grid.end());
	DropBlankColumns(grid);
}

// Titles in one column and numbers in the other that only go up.
static bool HasPageNumbers(const std::vector<std::vector<string>> &grid) {
	if (grid.front().size() != 2) {
		return false;
	}
	long previous = 0;
	size_t numbers = 0;
	for (auto &row : grid) {
		const auto &number = row.back();
		if (number.empty() || number.find_first_not_of("ivxlc") == string::npos) {
			continue;
		}
		if (number.size() > 4 || number.find_first_not_of("0123456789") != string::npos || IsValue(row.front())) {
			return false;
		}
		const long page = std::stol(number);
		if (page < previous) {
			return false;
		}
		numbers += page > previous;
		previous = page;
	}
	return numbers >= 5 && numbers * 2 > grid.size();
}

// Titles, dots and page numbers.
static bool IsTableOfContents(const std::vector<std::vector<string>> &grid) {
	size_t entries = 0;
	for (auto &row : grid) {
		string line;
		size_t texts = 0;
		for (auto &cell : row) {
			line += cell + " ";
			texts += cell.find_first_not_of(" .") != string::npos;
		}
		entries += texts <= 2 && HasDottedLeader(line);
	}
	return entries * 2 > grid.size() || HasPageNumbers(grid);
}

// The grid lines of a chart hold numbers here and there; a table with few cells says in
// words what they are.
static bool HasWords(const std::vector<std::vector<string>> &grid) {
	return std::any_of(grid.begin(), grid.end(), [](const std::vector<string> &row) {
		return std::any_of(row.begin(), row.end(), [](const string &cell) { return !cell.empty() && !IsValue(cell); });
	});
}

// Column names, and rows that hold nothing but their label.
static bool IsFormToFillIn(const std::vector<std::vector<string>> &grid) {
	const auto filled = [](const std::vector<string> &row) {
		return std::count_if(row.begin(), row.end(), [](const string &cell) { return !cell.empty(); });
	};
	const auto &names = grid.front();
	if (grid.size() < 4 || filled(names) < 2 ||
	    std::any_of(names.begin() + 1, names.end(), [](const string &name) { return name.empty(); })) {
		return false;
	}
	return std::all_of(grid.begin() + 1, grid.end(), [&](const std::vector<string> &row) {
		return filled(row) == 1 && !row.front().empty() && std::count(row.front().begin(), row.front().end(), ' ') < 8;
	});
}

// The one row of values that some journals set under the column names, with rules between.
static bool IsNamedRow(const std::vector<std::vector<string>> &grid) {
	return grid.size() == 2 && grid.front().size() >= 3 &&
	       std::none_of(
	           grid.begin(), grid.end(),
	           [](const std::vector<string> &row) { return std::count(row.begin(), row.end(), string()) > 0; }) &&
	       std::none_of(grid[0].begin(), grid[0].end(), IsValue) &&
	       static_cast<size_t>(std::count_if(grid[1].begin(), grid[1].end(), IsValue)) * 2 >= grid[1].size();
}

// Notes under a table: a mark such as "(1)", "(:)" or "Source:" and what it stands for.
static bool IsNotes(const std::vector<std::vector<string>> &grid) {
	size_t marks = 0;
	for (auto &row : grid) {
		const auto &mark = row.front();
		marks += (mark.size() <= 4 && mark.size() >= 3 && mark.front() == '(' && mark.back() == ')') ||
		         mark == "Source:" || mark == "Sources:" || mark == "Note:" || mark == "Notes:" || mark == "NB:";
	}
	return grid.front().size() == 2 && marks * 2 > grid.size();
}

// A list with a rule under each entry. A frame around a paragraph has fewer rows and longer ones.
static bool IsRuledList(const std::vector<std::vector<string>> &grid) {
	return grid.size() >= 3 && grid.front().size() == 1 &&
	       std::all_of(grid.begin(), grid.end(), [](const std::vector<string> &row) {
		       return !row.front().empty() && std::count(row.front().begin(), row.front().end(), ' ') < 12;
	       });
}

// A stream table repeats geometry and typography across rows; cards repeat those
// properties only inside each independent stack, so their assembled rows diverge.
static bool PassesTabularGate(const std::vector<std::vector<string>> &grid,
                              const std::vector<std::vector<ProvCell>> *evidence, double edge_tol, bool lattice,
                              bool rows_are_set_apart = false) {
	if (lattice && !grid.empty() && IsRuledList(grid)) {
		return true;
	}
	if (grid.size() < (lattice ? 2 : 3) || grid.front().size() < 2) {
		return false;
	}
	std::vector<int> filled_per_row;
	filled_per_row.reserve(grid.size());
	int total_filled = 0;
	for (const auto &row : grid) {
		int filled = 0;
		for (const auto &cell : row) {
			if (!cell.empty()) {
				filled++;
			}
		}
		filled_per_row.push_back(filled);
		total_filled += filled;
	}
	int modal_filled = 0;
	int modal_count = 0;
	for (size_t i = 0; i < filled_per_row.size(); ++i) {
		int c = 0;
		for (size_t j = 0; j < filled_per_row.size(); ++j) {
			if (filled_per_row[j] == filled_per_row[i]) {
				c++;
			}
		}
		if (c > modal_count) {
			modal_count = c;
			modal_filled = filled_per_row[i];
		}
	}
	// Near-modal: rows whose filled count is within 1 of modal (spanning/merged cells)
	int near_modal = 0;
	for (int f : filled_per_row) {
		if (std::abs(f - modal_filled) <= 1 && f >= 2) {
			near_modal++;
		}
	}
	double modal_fraction = static_cast<double>(modal_count) / static_cast<double>(grid.size());
	double near_fraction = static_cast<double>(near_modal) / static_cast<double>(grid.size());
	double density = static_cast<double>(total_filled) / static_cast<double>(grid.size() * grid.front().size());

	if (lattice) {
		// Rules prove structure, but frames, chart grids and page layouts have them too:
		// some rows must hold more than one cell.
		const auto shared_rows =
		    std::count_if(filled_per_row.begin(), filled_per_row.end(), [](int n) { return n >= 2; });
		if (IsFormToFillIn(grid)) {
			return true;
		}
		if ((density < 0.4 && HasBlankColumns(grid)) || (density < 0.5 && (!HasWords(grid) || HasChartAxis(grid)))) {
			return false;
		}
		return density >= 0.15 && shared_rows >= 2 && static_cast<size_t>(shared_rows) * 3 >= grid.size();
	}
	if (!evidence || evidence->size() != grid.size() || modal_filled < 2) {
		return false;
	}
	// Real tables keep a stable number of populated cells, with only a minority
	// of rows needing the one-cell tolerance for sparse continuations.
	if (density < 0.5) {
		return false;
	}

	// The labels along the axis of a chart pair up by chance in a line or two.
	if (std::count_if(filled_per_row.begin(), filled_per_row.end(), [](int n) { return n >= 2; }) < 3) {
		return false;
	}

	const bool begins_together = rows_are_set_apart && IsTableOfSentences(grid);
	if (HasStrayColumns(grid) || IsTableOfContents(grid) || IsBulletList(grid) || IsNotes(grid) ||
	    IsPairOfBlocks(grid) || IsFormula(grid) ||
	    (!begins_together && (IsRunningText(grid) || HasProseColumn(*evidence)))) {
		return false;
	}

	std::vector<double> cell_heights;
	std::vector<double> font_sizes;
	for (const auto &row : *evidence) {
		for (const auto &cell : row) {
			if (cell.text.empty()) {
				continue;
			}
			cell_heights.push_back(cell.y1 - cell.y0);
			if (cell.font_count > 0) {
				font_sizes.push_back(cell.font_size);
			}
		}
		// "1. Agriculture" with values beside it is a row, and "- 38" beside a label is a value.
		// One number beside "1. Introduction" can be its page.
		int values = 0;
		for (auto cell = row.rbegin(); cell != row.rend(); ++cell) {
			const bool is_first = std::all_of(cell + 1, row.rend(), [](const ProvCell &c) { return c.text.empty(); });
			if (cell->starts_with_bullet && values < 2 && (is_first || !IsValue(cell->text))) {
				return false;
			}
			values += IsNumber(cell->text);
		}
	}
	// 0.35 of the type size covers Poppler baseline jitter while separating card pitches.
	const double baseline_tol = std::max(2.0, 0.35 * (font_sizes.empty() ? Median(cell_heights) : Median(font_sizes)));
	int baseline_rows = 0;
	int baseline_matches = 0;
	for (const auto &row : *evidence) {
		std::vector<double> baselines;
		for (const auto &cell : row) {
			if (!cell.text.empty()) {
				baselines.push_back(cell.baseline);
			}
		}
		if (baselines.size() < 2) {
			continue;
		}
		baseline_rows++;
		if (*std::max_element(baselines.begin(), baselines.end()) -
		        *std::min_element(baselines.begin(), baselines.end()) <=
		    baseline_tol) {
			baseline_matches++;
		}
	}
	// Three rows and 75% agreement distinguish a repeated table baseline from coincidental overlaps.
	bool baseline_bad = baseline_rows < 3 || baseline_matches * 4 < baseline_rows * 3;

	// At least three rows must support a repeated left or right edge for each
	// column; this excludes accidental columns assembled from unrelated blocks.
	// 40% support keeps sparse month columns while requiring repeated geometry in ordinary tables.
	const int min_edge_support = std::max(2, static_cast<int>(std::ceil(0.4 * grid.size())));
	int recurring_columns = 0;
	int center_recurring_columns = 0;
	for (size_t c = 0; c < grid.front().size(); ++c) {
		std::vector<double> left_edges, right_edges, centers;
		for (const auto &row : *evidence) {
			if (!row[c].text.empty()) {
				left_edges.push_back(row[c].x0);
				right_edges.push_back(row[c].x1);
				centers.push_back(0.5 * (row[c].x0 + row[c].x1));
			}
		}
		if (static_cast<int>(left_edges.size()) < min_edge_support) {
			continue;
		}
		auto recurring = [&](const std::vector<double> &edges) {
			double anchor = Median(edges);
			int matches = 0;
			for (double edge : edges) {
				matches += std::fabs(edge - anchor) <= edge_tol;
			}
			// 70% recurrence tolerates a wrapped or sparse cell without accepting random edges.
			return matches >= static_cast<int>(std::ceil(0.7 * static_cast<double>(edges.size())));
		};
		bool left_recurring = recurring(left_edges);
		bool right_recurring = recurring(right_edges);
		bool center_recurring = recurring(centers);
		if (left_recurring || right_recurring || center_recurring) {
			recurring_columns++;
		}
		center_recurring_columns += center_recurring;
	}
	// A majority of recurring columns is enough when one column is a spanning label.
	if (recurring_columns < std::max(2, static_cast<int>(std::ceil(0.6 * grid.front().size()))) &&
	    center_recurring_columns < std::max(2, static_cast<int>(std::ceil(0.4 * grid.front().size())))) {
		return false;
	}
	// Centered month cells need only two stable lanes because adjacent prose occupies one lane.
	bool centered_grid =
	    center_recurring_columns >= std::max(2, static_cast<int>(std::ceil(0.4 * grid.front().size())));
	if (baseline_bad && !centered_grid) {
		return false;
	}
	// 60% exact or 80% near-modal rows reject irregular assembled stacks.
	if (!centered_grid && modal_fraction < 0.6 && near_fraction < 0.8) {
		return false;
	}

	// A header may differ from the body by row, but cells in one row should
	// share a type size; 14pt card headings beside 10pt bullets must fail.
	int font_rows = 0;
	int uniform_font_rows = 0;
	for (const auto &row : *evidence) {
		std::vector<double> row_fonts;
		for (const auto &cell : row) {
			if (!cell.text.empty() && cell.font_count > 0) {
				row_fonts.push_back(cell.font_size);
			}
		}
		if (row_fonts.size() < 2) {
			continue;
		}
		font_rows++;
		double min_font = *std::min_element(row_fonts.begin(), row_fonts.end());
		double max_font = *std::max_element(row_fonts.begin(), row_fonts.end());
		uniform_font_rows += min_font > 0 && max_font / min_font <= 1.2;
	}
	// 20% size spread and 75% row agreement separate 14pt card headings from 10pt bullets.
	if (font_rows > 0 && uniform_font_rows * 4 < font_rows * 3 && !centered_grid) {
		return false;
	}
	return true;
}

// Sort words into lines: words belong to one line while they overlap half of its height.
static std::vector<std::vector<LayoutWord>> WordLines(std::vector<LayoutWord> words) {
	std::sort(words.begin(), words.end(), [](const LayoutWord &a, const LayoutWord &b) { return a.y0 < b.y0; });
	std::vector<std::vector<LayoutWord>> lines;
	for (auto &word : words) {
		if (lines.empty() || word.y0 > 0.5 * (lines.back().front().y0 + lines.back().front().y1)) {
			lines.emplace_back();
		}
		lines.back().push_back(std::move(word));
	}
	for (auto &line : lines) {
		std::sort(line.begin(), line.end(), [](const LayoutWord &a, const LayoutWord &b) { return a.x0 < b.x0; });
	}
	return lines;
}

// The names of narrow columns are often set sideways. Such a heading becomes one word that
// holds its text in reading order.
static void JoinSidewaysHeading(std::vector<LayoutWord> &words) {
	const int rotation = words.empty() ? 0 : words.front().rotation;
	if (rotation == 0 ||
	    std::any_of(words.begin(), words.end(), [&](const LayoutWord &word) { return word.rotation != rotation; })) {
		return;
	}
	LayoutWord heading = words.front();
	const double size = PageExtent(words, {});
	for (auto &word : words) {
		heading.x0 = std::min(heading.x0, word.x0);
		heading.y0 = std::min(heading.y0, word.y0);
		heading.x1 = std::max(heading.x1, word.x1);
		heading.y1 = std::max(heading.y1, word.y1);
		TurnUpright(rotation, size, word.x0, word.y0, word.x1, word.y1);
	}
	heading.text.clear();
	for (auto &line : WordLines(std::move(words))) {
		heading.text += (heading.text.empty() ? "" : " ") + LineText(line);
	}
	words = {std::move(heading)};
}

// Many tables rule off the header and the body but not the rows of the body. Such a band
// holds several values under each other in at least two of its columns, where a wrapped
// text would hold words. Returns where to cut the band into rows, which is between all of
// its lines when the caller knows that they are rows.
static std::vector<double> RowCuts(const std::vector<std::vector<std::vector<LayoutWord>>> &cells, bool every_line) {
	int value_columns = every_line ? 2 : 0;
	std::vector<LayoutWord> words;
	for (auto &lines : cells) {
		size_t values = 0;
		for (auto &line : lines) {
			values += IsValue(LineText(line));
			words.insert(words.end(), line.begin(), line.end());
		}
		value_columns += values >= 2 && values * 3 >= lines.size() * 2;
	}
	std::vector<double> cuts;
	if (value_columns < 2) {
		return cuts;
	}
	double first_column_end = 0.0;
	for (auto &line : cells.front()) {
		first_column_end = std::max(first_column_end, line.back().x1);
	}
	const auto stands_in_first_column = [&](const LayoutWord &word) {
		return word.x0 < first_column_end;
	};
	double bottom = 0.0;
	for (auto &line : WordLines(std::move(words))) {
		double top = line.front().y0;
		for (auto &word : line) {
			top = std::min(top, word.y0);
		}
		// Words without a label in the first column go on with the row above.
		const bool goes_on = !every_line && std::none_of(line.begin(), line.end(), [&](const LayoutWord &word) {
			return IsValue(word.text) || stands_in_first_column(word);
		});
		if (bottom > 0.0 && !goes_on) {
			cuts.push_back(0.5 * (bottom + top));
		}
		for (auto &word : line) {
			bottom = std::max(bottom, word.y1);
		}
	}
	return cuts;
}

// Other tables only leave a blank line between their rows. Returns where to cut a band whose
// lines stop in all columns at once, when each part begins with a label in the first column
// and at least two columns go on below a cut. A label centred beside a heading does not.
static std::vector<double> BlankLineCuts(const std::vector<std::vector<std::vector<LayoutWord>>> &cells) {
	std::vector<LayoutWord> words;
	for (auto &lines : cells) {
		for (auto &line : lines) {
			words.insert(words.end(), line.begin(), line.end());
		}
	}
	const double line_height = TextMetrics(words).line_height;
	std::sort(words.begin(), words.end(), [](const LayoutWord &a, const LayoutWord &b) { return a.y0 < b.y0; });
	auto starts_with_label = [&](double top) {
		return std::any_of(cells.front().begin(), cells.front().end(), [&](const std::vector<LayoutWord> &line) {
			return std::fabs(line.front().y0 - top) < 0.5 * line_height;
		});
	};
	std::vector<double> cuts;
	if (words.empty() || !starts_with_label(words.front().y0)) {
		return cuts;
	}
	double bottom = words.front().y1;
	for (auto &word : words) {
		if (word.y0 - bottom > 0.8 * line_height) {
			if (!starts_with_label(word.y0)) {
				return {};
			}
			cuts.push_back(0.5 * (bottom + word.y0));
		}
		bottom = std::max(bottom, word.y1);
	}
	const auto goes_on =
	    std::count_if(cells.begin(), cells.end(), [&](const std::vector<std::vector<LayoutWord>> &lines) {
		    return std::any_of(cuts.begin(), cuts.end(), [&](double cut) {
			    return !lines.empty() && lines.front().front().y0 < cut && lines.back().front().y0 > cut;
		    });
	    });
	return goes_on >= 2 ? cuts : std::vector<double>();
}

// Some tables rule off groups of columns but not the columns of a group. Split a ruled
// column where a gutter runs down between values, or between labels and their values.
static void SplitUnruledColumns(RuledGrid &ruled, const std::vector<LayoutWord> &words, double gap_tol) {
	std::vector<double> cuts;
	for (size_t c = 0; c < ruled.Columns(); c++) {
		std::vector<LayoutWord> in_column;
		for (auto &word : words) {
			if (RuledGrid::Band(ruled.x, 0.5 * (word.x0 + word.x1)) == c) {
				in_column.push_back(word);
			}
		}
		std::vector<std::vector<ProvCell>> rows;
		size_t split_rows = 0;
		for (auto &line : WordLines(std::move(in_column))) {
			rows.push_back(GroupRowIntoCells(std::move(line), gap_tol, rows.size()));
			split_rows +=
			    rows.back().size() >= 2 && std::all_of(rows.back().begin() + 1, rows.back().end(),
			                                           [](const ProvCell &cell) { return IsValue(cell.text); });
		}
		if (split_rows < 3 || split_rows * 2 < rows.size()) {
			continue;
		}
		const auto parts = FindColumns(rows);
		for (size_t i = 1; i < parts.size(); i++) {
			cuts.push_back(0.5 * (parts[i - 1].to + parts[i].from));
		}
	}
	for (double cut : cuts) {
		ruled.SplitColumn(cut);
	}
}

// Some tables rule off their values but not the labels beside them, which then look like
// one tall cell. Its lines are labels when each stands in a row of its own and hardly any
// row is without one.
static bool HoldsRowLabels(const std::vector<std::vector<LayoutWord>> &lines, const std::vector<double> &row_boundaries,
                           size_t spanned_rows) {
	if (lines.size() < 4 || lines.size() * 4 < spanned_rows * 3) {
		return false;
	}
	size_t previous = row_boundaries.size();
	for (auto &line : lines) {
		const size_t row = RuledGrid::Band(row_boundaries, 0.5 * (line.front().y0 + line.front().y1));
		if (row == previous) {
			return false;
		}
		previous = row;
	}
	return true;
}

// Put the words inside a ruled grid into its cells. The text of a merged cell stands in
// the first of the cells it covers, and the others are empty.
static std::vector<std::vector<string>> FillRuledGrid(RuledGrid ruled, const std::vector<LayoutWord> &words) {
	const double gap_tol = CELL_GAP_IN_CHARACTERS * MedianCharacterWidth(words);
	SplitUnruledColumns(ruled, words, gap_tol);
	const size_t columns = ruled.Columns(), rows = ruled.Rows();
	std::vector<std::vector<LayoutWord>> merged_words(rows * columns);
	for (auto &word : words) {
		const size_t row = RuledGrid::Band(ruled.y, 0.5 * (word.y0 + word.y1));
		const size_t column = RuledGrid::Band(ruled.x, 0.5 * (word.x0 + word.x1));
		if (row < rows && column < columns) {
			merged_words[ruled.merged[row * columns + column]].push_back(word);
		}
	}
	// The lines of each cell. Where one cell seems to cover several columns but a line in
	// it has wide gaps, the borders are just missing, and its parts go to their columns.
	std::vector<std::vector<std::vector<LayoutWord>>> cell_lines(rows * columns);
	// A band where one line runs across the columns that the next line fills one by one
	// has a heading above its column names.
	std::vector<bool> has_heading(rows, false);
	for (size_t cell = 0; cell < merged_words.size(); cell++) {
		size_t whole_lines = 0, split_lines = 0;
		bool split_last = false;
		JoinSidewaysHeading(merged_words[cell]);
		const auto lines = WordLines(std::move(merged_words[cell]));
		const auto spanned = static_cast<size_t>(std::count(ruled.merged.begin(), ruled.merged.end(), cell));
		if (HoldsRowLabels(lines, ruled.y, spanned)) {
			for (auto &line : lines) {
				const size_t row = RuledGrid::Band(ruled.y, 0.5 * (line.front().y0 + line.front().y1));
				cell_lines[row * columns + cell % columns].push_back(line);
			}
			continue;
		}
		for (auto &line : lines) {
			size_t part_start = 0, target = cell;
			for (size_t i = 1; i <= line.size(); i++) {
				if (i < line.size() && !CellEndsBetween(line[i - 1], line[i], gap_tol, ruled.x)) {
					continue;
				}
				const size_t column = RuledGrid::Band(ruled.x, 0.5 * (line[part_start].x0 + line[part_start].x1));
				// Below a line that was split, a line continues the part it stands under.
				const bool whole_line = part_start == 0 && i == line.size() && split_lines == 0;
				const size_t part_cell = whole_line ? cell : cell / columns * columns + column;
				if (part_start == 0 || part_cell != target) {
					target = part_cell;
					cell_lines[target].emplace_back();
				}
				auto &part = cell_lines[target].back();
				part.insert(part.end(), line.begin() + part_start, line.begin() + i);
				part_start = i;
				whole_lines += whole_line;
				split_lines += !whole_line && i == line.size();
				split_last = !whole_line;
			}
		}
		if (whole_lines == 1 && split_lines == 1 && split_last) {
			has_heading[cell / columns] = true;
		}
	}
	std::vector<std::vector<string>> grid;
	for (size_t r = 0; r < rows; r++) {
		const std::vector<std::vector<std::vector<LayoutWord>>> cells(cell_lines.begin() + r * columns,
		                                                              cell_lines.begin() + (r + 1) * columns);
		auto cuts = RowCuts(cells, has_heading[r]);
		if (cuts.empty()) {
			cuts = BlankLineCuts(cells);
		}
		std::vector<std::vector<string>> band(cuts.size() + 1, std::vector<string>(columns));
		for (size_t c = 0; c < columns; c++) {
			for (auto &line : cells[c]) {
				const double middle = 0.5 * (line.front().y0 + line.front().y1);
				auto &text = band[std::upper_bound(cuts.begin(), cuts.end(), middle) - cuts.begin()][c];
				text += (text.empty() ? "" : " ") + LineText(line);
			}
		}
		for (auto &line : band) {
			if (std::any_of(line.begin(), line.end(), [](const string &text) { return !text.empty(); })) {
				grid.push_back(std::move(line));
			}
		}
	}
	return grid;
}

// The edge or centre that the cells of a column have in common.
struct ColumnAlignment {
	static constexpr double SAME_EDGE = 1.0;
	double left = 0.0, right = 0.0, center = 0.0;
	bool same_left = false, same_right = false, same_center = false;

	ColumnAlignment(const ColumnBand &column, const std::vector<ColumnBand> &columns,
	                const std::vector<std::vector<ProvCell>> &row_cells) {
		std::vector<double> lefts, rights, centers;
		for (auto &cells : row_cells) {
			for (auto &cell : cells) {
				const auto reached = std::count_if(columns.begin(), columns.end(), [&](const ColumnBand &other) {
					return cell.x0 < other.to && cell.x1 > other.from;
				});
				if (cells.size() > 1 && reached == 1 && cell.x0 < column.to && cell.x1 > column.from) {
					lefts.push_back(cell.x0);
					rights.push_back(cell.x1);
					centers.push_back(0.5 * (cell.x0 + cell.x1));
				}
			}
		}
		left = Median(lefts), right = Median(rights), center = Median(centers);
		const auto agree = [](const std::vector<double> &edges, double edge) {
			const auto same = std::count_if(edges.begin(), edges.end(),
			                                [&](double other) { return std::fabs(other - edge) <= SAME_EDGE; });
			return edges.size() >= 2 && static_cast<size_t>(same) * 5 >= edges.size() * 4;
		};
		same_left = agree(lefts, left), same_right = agree(rights, right), same_center = agree(centers, center);
	}
	bool Fits(double x0, double x1) const {
		return (same_left && std::fabs(x0 - left) <= SAME_EDGE) || (same_right && std::fabs(x1 - right) <= SAME_EDGE) ||
		       (same_center && std::fabs(0.5 * (x0 + x1) - center) <= SAME_EDGE);
	}
};

// Cut the words from `first` on into one group for each of the columns from `column` on, so
// that each group stands where its column does. Returns the start of each further group.
static bool CutIntoColumns(const std::vector<LayoutWord> &words, size_t first,
                           const std::vector<ColumnAlignment> &alignments, size_t column, size_t last_column,
                           std::vector<size_t> &cuts) {
	if (column == last_column) {
		return alignments[column].Fits(words[first].x0, words.back().x1);
	}
	// The widest gaps first: "Winding" could end the first column of "Winding key 66.70%" too.
	std::vector<size_t> places(words.size() - first - 1);
	std::iota(places.begin(), places.end(), first + 1);
	std::stable_sort(places.begin(), places.end(),
	                 [&](size_t a, size_t b) { return words[a].x0 - words[a - 1].x1 > words[b].x0 - words[b - 1].x1; });
	for (size_t next : places) {
		if (!alignments[column].Fits(words[first].x0, words[next - 1].x1)) {
			continue;
		}
		cuts.push_back(next);
		if (CutIntoColumns(words, next, alignments, column + 1, last_column, cuts)) {
			return true;
		}
		cuts.pop_back();
	}
	return false;
}

// The entries of narrow columns, their names most of all, can stand as close together as the
// words of a sentence. Cut a cell that reaches into several columns when its words stand
// exactly where the entries of these columns do.
static void SplitTightCells(const std::vector<std::vector<LayoutWord>> &rows, const std::vector<ColumnBand> &columns,
                            std::vector<std::vector<ProvCell>> &row_cells) {
	std::vector<ColumnAlignment> alignments;
	for (auto &column : columns) {
		alignments.emplace_back(column, columns, row_cells);
	}
	for (size_t r = 0; r < rows.size(); r++) {
		std::vector<ProvCell> cells;
		for (auto &cell : row_cells[r]) {
			size_t first = columns.size(), last = 0;
			for (size_t c = 0; c < columns.size(); c++) {
				if (cell.x0 < columns[c].to && cell.x1 > columns[c].from) {
					first = std::min(first, c);
					last = c;
				}
			}
			std::vector<LayoutWord> words;
			for (auto &word : rows[r]) {
				if (word.x0 >= cell.x0 - 0.01 && word.x1 <= cell.x1 + 0.01) {
					words.push_back(word);
				}
			}
			std::sort(words.begin(), words.end(), [](const LayoutWord &a, const LayoutWord &b) { return a.x0 < b.x0; });
			std::vector<size_t> cuts;
			if (first >= last || words.size() <= last - first ||
			    !CutIntoColumns(words, 0, alignments, first, last, cuts)) {
				cells.push_back(cell);
				continue;
			}
			cuts.insert(cuts.begin(), 0);
			cuts.push_back(words.size());
			for (size_t i = 0; i + 1 < cuts.size(); i++) {
				const std::vector<LayoutWord> part(words.begin() + static_cast<std::ptrdiff_t>(cuts[i]),
				                                   words.begin() + static_cast<std::ptrdiff_t>(cuts[i + 1]));
				cells.push_back(GroupRowIntoCells(part, std::numeric_limits<double>::max(), r).front());
			}
		}
		row_cells[r] = std::move(cells);
	}
}

// Put rows of words that stand apart into the columns the gutters between them show.
static std::vector<std::vector<string>> ReconstructWhitespaceGrid(const std::vector<std::vector<LayoutWord>> &rows,
                                                                  double gap_tol, double col_tol, bool force,
                                                                  const std::vector<double> &rules) {
	std::vector<std::vector<string>> grid;
	std::vector<std::vector<ProvCell>> row_cells;
	for (auto &row : rows) {
		row_cells.push_back(GroupRowIntoCells(row, gap_tol, row_cells.size()));
	}
	auto columns = FindColumns(row_cells);
	CutAtSharedEdges(columns, rows);
	if (columns.size() < 2) {
		return grid;
	}
	std::vector<double> gutters;
	for (size_t c = 1; c < columns.size(); c++) {
		gutters.push_back(0.5 * (columns[c - 1].to + columns[c].from));
	}
	for (size_t r = 0; r < rows.size(); r++) {
		row_cells[r] = GroupRowIntoCells(rows[r], gap_tol, r, gutters);
	}
	SplitTightCells(rows, columns, row_cells);
	std::vector<std::vector<ProvCell>> cell_grid;
	for (auto &cells : row_cells) {
		std::vector<ProvCell> line(columns.size());
		for (auto &cell : cells) {
			AppendCell(line[ColumnOf(cell, columns)], cell);
		}
		cell_grid.push_back(std::move(line));
	}

	const bool rows_are_set_apart = MergeContinuationCells(cell_grid, rules);
	for (const auto &cells : cell_grid) {
		std::vector<string> line;
		line.reserve(cells.size());
		for (const auto &cell : cells) {
			line.push_back(cell.text);
		}
		grid.push_back(std::move(line));
	}
	// Rules above and below are enough evidence for tables that are too small or too empty to
	// show a pattern.
	if (rules.size() >= 3 && (IsNamedRow(grid) || IsFormToFillIn(grid))) {
		return grid;
	}
	if (!force && !PassesTabularGate(grid, &cell_grid, col_tol * 1.5, /*lattice=*/false, rows_are_set_apart)) {
		grid.clear();
	}
	DropFiller(grid);
	return grid;
}

// A label of two lines often stands beside values centred between them. Join it to one
// word in the row of its values.
static void JoinLabelsAroundValues(std::vector<std::vector<LayoutWord>> &rows, const TextMetrics &metrics) {
	for (size_t r = 1; r + 1 < rows.size(); r++) {
		auto &values = rows[r];
		const auto above = GroupRowIntoCells(rows[r - 1], metrics.CellGap(), 0);
		const auto below = GroupRowIntoCells(rows[r + 1], metrics.CellGap(), 0);
		if (above.size() != 1 || below.size() != 1) {
			continue;
		}
		const auto &first = *std::min_element(values.begin(), values.end(),
		                                      [](const LayoutWord &a, const LayoutWord &b) { return a.x0 < b.x0; });
		const double top = first.y0, bottom = first.y1, reach = 0.9 * metrics.line_height;
		if (!IsValue(first.text) || above[0].x1 >= first.x0 || below[0].x1 >= first.x0 ||
		    std::fabs(above[0].x0 - below[0].x0) > metrics.EdgeTolerance() * 2 || top - above[0].y0 > reach ||
		    below[0].y0 - top > reach) {
			continue;
		}
		LayoutWord label;
		label.x0 = std::min(above[0].x0, below[0].x0);
		label.x1 = std::max(above[0].x1, below[0].x1);
		label.y0 = top;
		label.y1 = bottom;
		label.font_size = above[0].font_size;
		label.text = above[0].text + " " + below[0].text;
		values.push_back(std::move(label));
		rows.erase(rows.begin() + r + 1);
		rows.erase(rows.begin() + r - 1);
	}
}

// Words whose tops are at one height, from the top of the page down.
static std::vector<std::vector<LayoutWord>> RowsOfWords(std::vector<LayoutWord> words, const TextMetrics &metrics) {
	std::sort(words.begin(), words.end(), [](const LayoutWord &a, const LayoutWord &b) { return a.y0 < b.y0; });
	std::vector<std::vector<LayoutWord>> rows;
	double row_top = 0.0;
	for (auto &word : words) {
		if (rows.empty() || word.y0 - row_top > 0.5 * metrics.line_height) {
			rows.emplace_back();
			row_top = word.y0;
		}
		rows.back().push_back(std::move(word));
	}
	JoinLabelsAroundValues(rows, metrics);
	return rows;
}

// "Table 5: Outlay ... (in thousands)" is the title of the table below it, whose unit often
// stands apart at the right edge.
static bool IsNumberedCaption(std::vector<LayoutWord> row) {
	static const std::set<string> names = {"table", "tabelle", "tableau", "tabla", "tabela", "tabella"};
	std::sort(row.begin(), row.end(), [](const LayoutWord &a, const LayoutWord &b) { return a.x0 < b.x0; });
	string name = row.front().text;
	name.erase(name.find_last_not_of(":.") + 1);
	std::transform(name.begin(), name.end(), name.begin(), [](unsigned char c) { return std::tolower(c); });
	return row.size() >= 3 && names.count(name) > 0 && HasDigit(row[1].text);
}

// One table from its words alone; empty when they do not form one (prose, a single column
// or row, irregular rows). `rules` are the rules across the whole table, if it has any.
static std::vector<std::vector<string>> ReconstructPageGrid(std::vector<LayoutWord> page_words, bool force,
                                                            const std::vector<double> &rules = {}) {
	const TextMetrics metrics(page_words);
	auto rows = RowsOfWords(std::move(page_words), metrics);
	if (rows.size() > 2 && IsNumberedCaption(rows.front())) {
		rows.erase(rows.begin());
	}
	if (rows.size() < 2) {
		return {};
	}
	return ReconstructWhitespaceGrid(rows, metrics.CellGap(), metrics.EdgeTolerance(), force, rules);
}

// A row whose cells stand this far apart is part of a table, not a loosely set line.
static double ClearGap(double cell_gap) {
	return std::max(10.0, 1.5 * cell_gap);
}

static bool IsTabularRow(const std::vector<ProvCell> &row, double clear_gap_tol) {
	if (row.size() < 2) {
		return false;
	}
	double largest_gap = 0.0;
	for (size_t c = 1; c < row.size(); ++c) {
		largest_gap = std::max(largest_gap, row[c].x0 - row[c - 1].x1);
	}
	return largest_gap >= clear_gap_tol;
}

static bool IsTableContinuationRow(const std::vector<ProvCell> &row, const std::vector<std::vector<ProvCell>> &rows,
                                   size_t region_start, size_t row_idx, double col_tol, double clear_gap_tol) {
	if (row.empty() || IsTabularRow(row, clear_gap_tol) || row_idx == region_start) {
		return false;
	}
	const auto &cell = row.front();
	bool matches_nonfirst_column = false;
	size_t tabular_rows = 0;
	for (size_t r = region_start; r < row_idx; ++r) {
		if (!IsTabularRow(rows[r], clear_gap_tol)) {
			continue;
		}
		tabular_rows++;
		if (tabular_rows < 2) {
			continue;
		}
		for (size_t c = 1; c < rows[r].size(); ++c) {
			const auto &table_cell = rows[r][c];
			if (std::fabs(cell.x0 - table_cell.x0) <= col_tol * 2.0) {
				matches_nonfirst_column = true;
				break;
			}
		}
		if (matches_nonfirst_column) {
			break;
		}
	}
	if (matches_nonfirst_column) {
		return true;
	}
	// A sparse line between two full rows can wrap the first column as well.
	return row_idx + 1 < rows.size() && IsTabularRow(rows[row_idx - 1], clear_gap_tol) &&
	       IsTabularRow(rows[row_idx + 1], clear_gap_tol);
}

// Whether no gap between two rows is much larger than the others: a page with one is not a
// single table from top to bottom.
static bool AreEvenlySpaced(const std::vector<std::vector<LayoutWord>> &rows) {
	std::vector<double> pitches;
	for (size_t r = 1; r < rows.size(); r++) {
		pitches.push_back(rows[r].front().y0 - rows[r - 1].front().y0);
	}
	return pitches.empty() || *std::max_element(pitches.begin(), pitches.end()) <= 6.0 * Median(pitches);
}

// Whether each cell of a line stands exactly above a cell of the next one.
static bool StandsOnCells(const std::vector<ProvCell> &names, const std::vector<ProvCell> &below) {
	constexpr double SAME_EDGE = 1.0;
	return std::all_of(names.begin(), names.end(), [&](const ProvCell &name) {
		return std::any_of(below.begin(), below.end(), [&](const ProvCell &cell) {
			return std::fabs(name.x0 - cell.x0) <= SAME_EDGE || std::fabs(name.x1 - cell.x1) <= SAME_EDGE;
		});
	});
}

// How many lines from `row` on only go on with the label of the row above, which wraps in a
// narrow first column, before the next row of the table.
static size_t WrappedLabelLines(const std::vector<std::vector<ProvCell>> &rows, size_t region_start, size_t row,
                                double col_tol, double clear_gap_tol, double line_height) {
	constexpr size_t MOST_LINES = 4;
	double second_column = std::numeric_limits<double>::max();
	for (size_t r = region_start; r < row; r++) {
		if (rows[r].size() >= 2) {
			second_column = std::min(second_column, rows[r][1].x0);
		}
	}
	for (size_t r = row; r < rows.size() && r <= row + MOST_LINES; r++) {
		if (IsTabularRow(rows[r], clear_gap_tol)) {
			return r - row;
		}
		const auto &label = rows[r].front();
		if (rows[r].size() != 1 || std::fabs(label.x0 - rows[region_start].front().x0) > col_tol ||
		    label.x1 >= second_column || label.y0 - rows[r - 1].front().y0 > 2.0 * line_height) {
			return 0;
		}
	}
	return 0;
}

// The names of narrow columns can run together like a sentence above the rows. Adds the
// lines just above a table when they turn out to name nearly all of its columns.
static void AddNamesAbove(std::vector<std::vector<string>> &grid, std::vector<LayoutWord> &words,
                          const std::vector<std::vector<LayoutWord>> &lines_above, bool force,
                          const std::vector<double> &rules = {}) {
	constexpr size_t MOST_LINES = 3;
	const size_t columns = grid.empty() ? 0 : grid.front().size();
	if (columns < 3) {
		return;
	}
	const double line_height = TextMetrics(words).line_height;
	std::vector<double> gaps;
	const auto lines = WordLines(words);
	for (size_t i = 1; i < lines.size(); i++) {
		gaps.push_back(lines[i].front().y0 - lines[i - 1].front().y1);
	}
	const double largest_gap = 1.5 * std::max(line_height, Median(gaps));
	auto table = TableAround({}, words);
	auto with_names = words;
	for (size_t i = 0; i < std::min(MOST_LINES, lines_above.size()); i++) {
		const auto &line = lines_above[lines_above.size() - 1 - i];
		const auto area = TableAround({}, line);
		if (table.y0 - area.y1 > largest_gap || area.x0 < table.x0 - line_height || area.x1 > table.x1 + line_height) {
			return;
		}
		const bool is_close = table.y0 - area.y1 < 0.4 * line_height;
		table.y0 = area.y0;
		with_names.insert(with_names.end(), line.begin(), line.end());
		auto larger = ReconstructPageGrid(with_names, force, rules);
		if (larger.size() == grid.size() + 1 && larger.front().size() == columns &&
		    static_cast<size_t>(std::count(larger.front().begin(), larger.front().end(), string())) <= 1) {
			grid = std::move(larger);
			words = std::move(with_names);
			return;
		}
		// Or the line is the first one of the names that the table has already.
		double text_width = 0;
		for (auto &word : line) {
			text_width += word.x1 - word.x0;
		}
		const bool completes_names =
		    is_close && text_width < 0.5 * (table.x1 - table.x0) && larger.size() == grid.size() &&
		    larger.front().size() == columns && std::equal(grid.begin() + 1, grid.end(), larger.begin() + 1) &&
		    std::equal(grid.front().begin(), grid.front().end(), larger.front().begin(),
		               [](const string &name, const string &whole) { return StringUtil::EndsWith(whole, name); });
		if (completes_names) {
			grid = std::move(larger);
			words = with_names;
		}
	}
}

// The dates and numbers at the head of an invoice stand in two columns above its items, so that
// both look like one table. The names of a wider table below a clear space begin another one.
// Returns where, or `end`.
static size_t StartOfWiderTable(const std::vector<std::vector<ProvCell>> &rows, size_t start, size_t end,
                                double clear_gap_tol, double line_height) {
	std::vector<double> pitches;
	for (size_t r = start + 1; r < end; r++) {
		pitches.push_back(rows[r].front().y0 - rows[r - 1].front().y0);
	}
	const double clear_space = std::max(1.5 * Median(pitches), 1.6 * line_height);
	size_t widest = rows[start].size();
	for (size_t r = start + 1; r + 2 < end; r++) {
		const size_t wide = widest + 2;
		const bool is_wide_below =
		    rows[r + 1].size() >= wide &&
		    std::count_if(rows.begin() + static_cast<std::ptrdiff_t>(r),
		                  rows.begin() + static_cast<std::ptrdiff_t>(end),
		                  [&](const std::vector<ProvCell> &row) { return row.size() >= wide; }) >= 3;
		if (rows[r].size() >= wide && is_wide_below && IsTabularRow(rows[r], clear_gap_tol) &&
		    rows[r].front().y0 - rows[r - 1].front().y0 > clear_space) {
			return r;
		}
		widest = std::max(widest, rows[r].size());
	}
	return end;
}

// Tables without rules: runs of rows whose cells stand apart.
static std::vector<PageTable> FindWhitespaceTables(std::vector<LayoutWord> page_words, bool force) {
	std::vector<PageTable> tables;
	if (page_words.size() < 2) {
		return tables;
	}

	const TextMetrics metrics(page_words);
	const double col_tol = metrics.EdgeTolerance();
	const double cell_gap_tol = metrics.CellGap();
	const double clear_gap_tol = ClearGap(cell_gap_tol);
	const auto word_rows = RowsOfWords(page_words, metrics);

	std::vector<std::vector<ProvCell>> row_cells;
	row_cells.reserve(word_rows.size());
	for (size_t r = 0; r < word_rows.size(); ++r) {
		row_cells.push_back(GroupRowIntoCells(word_rows[r], cell_gap_tol, r));
	}

	for (size_t start = 0; start < row_cells.size();) {
		if (!IsTabularRow(row_cells[start], clear_gap_tol)) {
			start++;
			continue;
		}
		if (IsNumberedCaption(word_rows[start])) {
			start++;
			continue;
		}
		// A section heading can have a large gap but is narrower than the table
		// header immediately below it; do not let it seed the table region.
		if (start + 1 < row_cells.size() && row_cells[start + 1].size() >= row_cells[start].size() + 2 &&
		    (row_cells[start].front().x0 <= row_cells[start + 1].front().x1 ||
		     !StandsOnCells(row_cells[start], row_cells[start + 1]))) {
			start++;
			continue;
		}
		size_t end = start + 1;
		while (end < row_cells.size() &&
		       row_cells[end].front().y0 - row_cells[end - 1].front().y0 < 8.0 * metrics.line_height) {
			if (IsTabularRow(row_cells[end], clear_gap_tol) ||
			    IsTableContinuationRow(row_cells[end], row_cells, start, end, col_tol, clear_gap_tol)) {
				end++;
				continue;
			}
			const size_t wrapped =
			    WrappedLabelLines(row_cells, start, end, col_tol, clear_gap_tol, metrics.line_height);
			if (wrapped > 0) {
				end += wrapped;
				continue;
			}
			break;
		}
		end = StartOfWiderTable(row_cells, start, end, clear_gap_tol, metrics.line_height);
		// The running head of the page has two parts as well, but stands far above the table.
		if (end - start >= 4) {
			std::vector<double> pitches;
			size_t wider = 0;
			for (size_t r = start + 1; r < end; r++) {
				wider += row_cells[r].size() > row_cells[start].size();
				if (r + 1 < end) {
					pitches.push_back(row_cells[r + 1].front().y0 - row_cells[r].front().y0);
				}
			}
			const double gap = row_cells[start + 1].front().y0 - row_cells[start].front().y0;
			start += wider * 2 > end - start - 1 && gap > 2.2 * Median(pitches) && gap > 2.2 * metrics.line_height;
		}
		if (end - start >= 3) {
			std::vector<LayoutWord> region_words;
			for (size_t r = start; r < end; ++r) {
				region_words.insert(region_words.end(), word_rows[r].begin(), word_rows[r].end());
			}
			auto grid = ReconstructPageGrid(region_words, force);
			AddNamesAbove(grid, region_words,
			              {word_rows.begin(), word_rows.begin() + static_cast<std::ptrdiff_t>(start)}, force);
			if (!grid.empty()) {
				tables.push_back(TableAround(std::move(grid), region_words));
			}
		}
		start = end;
	}
	// A page whose whole layout is one table (a calendar month) has no prose to
	// separate it from, so region segmentation can miss it; keep the whole-page
	// reading as a floor so segmentation only ever adds tables.
	if (tables.empty() && AreEvenlySpaced(word_rows)) {
		auto grid = ReconstructPageGrid(page_words, force);
		if (!grid.empty()) {
			tables.push_back(TableAround(std::move(grid), page_words));
		}
	}
	return tables;
}

// Whether the words between two rules are rows of a table that is `width` wide. A caption, a
// note or prose is made of long lines without separate cells.
static bool AreTableRows(const std::vector<LayoutWord> &words, double width) {
	const double gap_tol = TextMetrics(words).CellGap();
	size_t rows = 0, long_lines = 0;
	for (auto &line : WordLines(words)) {
		const auto cells = GroupRowIntoCells(line, gap_tol, 0);
		rows += IsTabularRow(cells, ClearGap(gap_tol));
		long_lines += cells.size() == 1 && cells[0].x1 - cells[0].x0 > 0.5 * width;
	}
	return rows > long_lines;
}

// Whether the words below the rule under `names` are labels in the first column, with the
// other columns left empty to be filled in.
static bool AreLabelsOnly(const std::vector<LayoutWord> &names, const std::vector<LayoutWord> &below) {
	const TextMetrics metrics(names);
	const auto name_lines = WordLines(names);
	if (name_lines.empty()) {
		return false;
	}
	const auto name_cells = GroupRowIntoCells(name_lines.front(), metrics.CellGap(), 0);
	const auto lines = WordLines(below);
	return name_cells.size() >= 2 && lines.size() >= 3 &&
	       std::all_of(lines.begin(), lines.end(), [&](const std::vector<LayoutWord> &line) {
		       return line.back().x1 < name_cells[1].x0 &&
		              std::fabs(line.front().x0 - name_cells[0].x0) <= metrics.EdgeTolerance();
	       });
}

// Whether two strips hold one line each and the same number of cells, at least three.
static bool IsRowUnderNames(const std::vector<LayoutWord> &names, const std::vector<LayoutWord> &values) {
	const auto name_lines = WordLines(names), value_lines = WordLines(values);
	if (name_lines.size() != 1 || value_lines.size() != 1) {
		return false;
	}
	const double gap_tol = TextMetrics(names).CellGap();
	const size_t cells = GroupRowIntoCells(name_lines.front(), gap_tol, 0).size();
	return cells >= 3 && GroupRowIntoCells(value_lines.front(), gap_tol, 0).size() == cells;
}

// Where a table begins whose first full rule is at `top`: some tables have only that one
// rule at the head, below the column names.
static double TopOfHeading(const std::vector<LayoutWord> &page_words, const RuleStack &stack, double top) {
	std::vector<LayoutWord> above;
	for (auto &word : page_words) {
		if (word.x0 >= stack.x0 - 1.0 && word.x1 <= stack.x1 + 1.0 && 0.5 * (word.y0 + word.y1) < top) {
			above.push_back(word);
		}
	}
	const auto lines = WordLines(std::move(above));
	for (auto line = lines.rbegin(); line != lines.rend(); ++line) {
		const TextMetrics metrics(*line);
		const auto &word = line->front();
		const auto cells = GroupRowIntoCells(*line, metrics.CellGap(), 0);
		if (top - word.y1 > metrics.line_height || cells.size() < 3 ||
		    !IsTabularRow(cells, ClearGap(metrics.CellGap()))) {
			break;
		}
		top = word.y0 - 1.0;
	}
	return top;
}

// Whether the rules run above the values only and the labels stand to the left of them: the
// table starts with numbers, and most of its lines have words before it.
static bool LeavesOutLabels(const PageTable &table, const std::vector<LayoutWord> &page_words) {
	const auto numbers = std::count_if(table.cells.begin(), table.cells.end(),
	                                   [](const std::vector<string> &row) { return IsValue(row.front()); });
	std::vector<LayoutWord> before;
	for (auto &word : page_words) {
		const double middle = 0.5 * (word.y0 + word.y1);
		if (word.x1 < table.x0 && middle > table.y0 && middle < table.y1) {
			before.push_back(word);
		}
	}
	const size_t rows = table.cells.size();
	return static_cast<size_t>(numbers) * 2 > rows && WordLines(std::move(before)).size() * 2 > rows;
}

// Tables between horizontal rules, which show where such a table starts and ends. The words
// of the tables found are taken from `page_words`.
static std::vector<PageTable> TakeTablesBetweenRules(std::vector<LayoutWord> &page_words,
                                                     const std::vector<pdf_page::Rule> &rules, bool force) {
	std::vector<PageTable> tables;
	for (auto &stack : FindRuleStacks(rules)) {
		std::vector<std::vector<LayoutWord>> strips(stack.y.size() - 1);
		for (auto &word : page_words) {
			const double x = 0.5 * (word.x0 + word.x1), y = 0.5 * (word.y0 + word.y1);
			const size_t strip = RuledGrid::Band(stack.y, y);
			if (strip < strips.size() && x >= stack.x0 && x <= stack.x1) {
				strips[strip].push_back(word);
			}
		}
		for (size_t first = 0; first < strips.size(); first++) {
			size_t last = first;
			while (last < strips.size() && AreTableRows(strips[last], stack.x1 - stack.x0)) {
				last++;
			}
			if (last == first + 1 && last < strips.size() && AreLabelsOnly(strips[first], strips[last])) {
				last++;
			}
			if (last < first + 2 && first + 1 < strips.size() && IsRowUnderNames(strips[first], strips[first + 1])) {
				last = first + 2;
			}
			if (last == first) {
				continue;
			}
			PageTable table;
			table.x0 = stack.x0;
			table.y0 = TopOfHeading(page_words, stack, stack.y[first]);
			table.x1 = stack.x1;
			table.y1 = stack.y[last];
			auto contains = [&](const LayoutWord &word) {
				return table.Contains(word.x0, word.y0, word.x1, word.y1);
			};
			std::vector<LayoutWord> inside;
			std::copy_if(page_words.begin(), page_words.end(), std::back_inserter(inside), contains);
			const std::vector<double> rules_inside(stack.y.begin() + static_cast<std::ptrdiff_t>(first),
			                                       stack.y.begin() + static_cast<std::ptrdiff_t>(last) + 1);
			table.cells = ReconstructPageGrid(inside, force, rules_inside);
			// Of the lines above the first rule, only the last one can be the names, and only
			// when it is no wider than the rules.
			std::vector<LayoutWord> above;
			std::copy_if(page_words.begin(), page_words.end(), std::back_inserter(above), [&](const LayoutWord &word) {
				const double y = 0.5 * (word.y0 + word.y1);
				return y < stack.y[first] && !contains(word) &&
				       (first == 0 || (y > stack.y[first - 1] && word.x0 >= stack.x0 && word.x1 <= stack.x1));
			});
			auto lines_above = WordLines(std::move(above));
			if (first == 0 && !lines_above.empty()) {
				lines_above.erase(lines_above.begin(), lines_above.end() - 1);
				const auto &line = lines_above.front();
				if (line.front().x0 < stack.x0 - 1.0 || line.back().x1 > stack.x1 + 1.0) {
					lines_above.clear();
				}
			}
			AddNamesAbove(table.cells, inside, lines_above, force, rules_inside);
			table.y0 = std::min(table.y0, inside.empty() ? table.y0 : TableAround({}, inside).y0);
			if (!table.cells.empty() && !LeavesOutLabels(table, page_words)) {
				page_words.erase(std::remove_if(page_words.begin(), page_words.end(), contains), page_words.end());
				tables.push_back(std::move(table));
			}
			first = last;
		}
	}
	return tables;
}

static bool IsInside(const RuledGrid &grid, const LayoutWord &word) {
	const double x = 0.5 * (word.x0 + word.x1), y = 0.5 * (word.y0 + word.y1);
	return x >= grid.x.front() && x <= grid.x.back() && y >= grid.y.front() && y <= grid.y.back();
}

static bool IsInsideCell(const RuledGrid &inner, const RuledGrid &outer) {
	const size_t left = RuledGrid::Band(outer.x, inner.x.front()), right = RuledGrid::Band(outer.x, inner.x.back());
	const size_t top = RuledGrid::Band(outer.y, inner.y.front()), bottom = RuledGrid::Band(outer.y, inner.y.back());
	const size_t columns = outer.Columns(), rows = outer.Rows();
	return left < columns && right < columns && top < rows && bottom < rows &&
	       outer.merged[top * columns + left] == outer.merged[bottom * columns + right];
}

static PageTable RuledTable(const RuledGrid &ruled, std::vector<std::vector<string>> cells) {
	DropFiller(cells);
	return {std::move(cells), ruled.x.front(), ruled.y.front(), ruled.x.back(), ruled.y.back(), /*is_ruled=*/true};
}

// Some tables draw a grid around their values and leave the labels to the left of it. When
// nearly every row of values has one such label close by, the grid gets a column for them.
static void AddLabelsBeside(RuledGrid &ruled, const std::vector<LayoutWord> &page_words) {
	const size_t rows = ruled.Rows();
	std::vector<bool> has_value(rows, false);
	std::vector<LayoutWord> before;
	for (auto &word : page_words) {
		const size_t row = RuledGrid::Band(ruled.y, 0.5 * (word.y0 + word.y1));
		if (row >= rows) {
			continue;
		}
		if (word.x1 <= ruled.x.front() + 1.0) {
			before.push_back(word);
		} else if (word.x0 < ruled.x[1] && IsNumber(word.text)) {
			has_value[row] = true;
		}
	}
	const auto value_rows = static_cast<size_t>(std::count(has_value.begin(), has_value.end(), true));
	if (value_rows < 3 || before.empty()) {
		return;
	}
	const TextMetrics metrics(before);
	double left = ruled.x.front();
	size_t labels = 0;
	std::vector<bool> has_label(rows, false);
	for (auto &line : WordLines(std::move(before))) {
		const auto cells = GroupRowIntoCells(line, metrics.CellGap(), 0);
		const auto &label = cells.back();
		const size_t row = RuledGrid::Band(ruled.y, 0.5 * (label.y0 + label.y1));
		if (row >= rows || !has_value[row] || has_label[row] || IsValue(label.text)) {
			return;
		}
		has_label[row] = true;
		labels++;
		left = std::min(left, label.x0);
	}
	if (labels * 4 >= value_rows * 3) {
		ruled.AddFirstColumn(left - 1.0);
	}
}

// A table that shades every other row can begin or end with a white one, which no shading
// shows. Its words stand in the columns of the table, in at least two of them.
static void AddWhiteRows(RuledGrid &ruled, const std::vector<LayoutWord> &page_words) {
	if (!ruled.is_shaded_in_turns) {
		return;
	}
	const size_t rows = ruled.Rows();
	std::vector<double> heights;
	for (size_t r = 0; r < rows; r++) {
		heights.push_back(ruled.y[r + 1] - ruled.y[r]);
	}
	const double height = Median(heights);
	for (const bool above : {true, false}) {
		const double top = above ? ruled.y.front() - height : ruled.y.back();
		std::set<size_t> filled;
		bool fits = true;
		for (auto &word : page_words) {
			const double middle = 0.5 * (word.y0 + word.y1);
			if (middle <= top || middle >= top + height || word.x1 < ruled.x.front() || word.x0 > ruled.x.back()) {
				continue;
			}
			const size_t column = RuledGrid::Band(ruled.x, 0.5 * (word.x0 + word.x1));
			fits = fits && column < ruled.Columns() && word.x0 >= ruled.x[column] - 1.0 &&
			       word.x1 <= ruled.x[column + 1] + 1.0 && word.y0 >= top - 1.0 && word.y1 <= top + height + 1.0;
			filled.insert(column);
		}
		if (fits && filled.size() >= 2 && filled.size() * 2 >= ruled.Columns()) {
			ruled.AddRow(above, height);
		}
	}
}

static std::vector<PageTable> FindUprightTables(std::vector<LayoutWord> page_words,
                                                const std::vector<pdf_page::Rule> &rules, bool force) {
	std::vector<PageTable> tables;
	auto grids = FindRuledGrids(rules);
	// A table inside a cell of another is read first, so that its words do not end up in
	// the text of that cell.
	for (size_t i = grids.size(); i-- > 0;) {
		if (std::none_of(grids.begin(), grids.end(),
		                 [&](const RuledGrid &outer) { return IsInsideCell(grids[i], outer); })) {
			continue;
		}
		std::vector<LayoutWord> inside, rest;
		for (auto &word : page_words) {
			(IsInside(grids[i], word) ? inside : rest).push_back(word);
		}
		auto grid = FillRuledGrid(grids[i], inside);
		if (PassesTabularGate(grid, nullptr, 0.0, /*lattice=*/true)) {
			tables.push_back(RuledTable(grids[i], std::move(grid)));
			page_words = std::move(rest);
		}
		grids.erase(grids.begin() + static_cast<std::ptrdiff_t>(i));
	}
	for (auto &ruled : grids) {
		AddLabelsBeside(ruled, page_words);
		AddWhiteRows(ruled, page_words);
		std::vector<LayoutWord> above, inside, rest;
		for (auto &word : page_words) {
			const double x = 0.5 * (word.x0 + word.x1), y = 0.5 * (word.y0 + word.y1);
			if (y < ruled.y.front()) {
				above.push_back(std::move(word));
			} else if (y <= ruled.y.back() && x >= ruled.x.front() && x <= ruled.x.back()) {
				inside.push_back(std::move(word));
			} else {
				rest.push_back(std::move(word));
			}
		}
		auto grid = FillRuledGrid(ruled, inside);
		if (!PassesTabularGate(grid, nullptr, 0.0, /*lattice=*/true)) {
			page_words = std::move(above);
			page_words.insert(page_words.end(), inside.begin(), inside.end());
			page_words.insert(page_words.end(), rest.begin(), rest.end());
			continue;
		}
		for (auto &found : FindWhitespaceTables(std::move(above), force)) {
			tables.push_back(std::move(found));
		}
		tables.push_back(RuledTable(ruled, std::move(grid)));
		page_words = std::move(rest);
	}
	auto between_rules = TakeTablesBetweenRules(page_words, rules, force);
	std::move(between_rules.begin(), between_rules.end(), std::back_inserter(tables));
	if (between_rules.empty() || !page_words.empty()) {
		for (auto &found : FindWhitespaceTables(std::move(page_words), force)) {
			tables.push_back(std::move(found));
		}
	}
	std::stable_sort(tables.begin(), tables.end(), [](const PageTable &a, const PageTable &b) { return a.y0 < b.y0; });
	return tables;
}

// Wide tables are often set sideways on an upright page. Takes the words of such a table, with
// everything between them, out of the page and reads them as if the page were turned.
static std::vector<PageTable> TakeTurnedTables(std::vector<LayoutWord> &page_words,
                                               const std::vector<pdf_page::Rule> &rules, int rotation, bool force) {
	std::vector<LayoutWord> turned;
	for (auto &word : page_words) {
		if (word.rotation == rotation) {
			turned.push_back(word);
		}
	}
	if (turned.size() < 6) {
		return {};
	}
	const PageTable area = TableAround({}, turned);
	auto inside = [&](const LayoutWord &word) {
		return area.Contains(word.x0, word.y0, word.x1, word.y1);
	};
	const auto words_inside = static_cast<size_t>(std::count_if(page_words.begin(), page_words.end(), inside));
	// Sideways column names above upright values are part of an upright table.
	if (turned.size() * 2 < words_inside) {
		return {};
	}
	const double size = PageExtent(page_words, rules);
	std::vector<LayoutWord> words;
	std::copy_if(page_words.begin(), page_words.end(), std::back_inserter(words), inside);
	for (auto &word : words) {
		TurnUpright(rotation, size, word.x0, word.y0, word.x1, word.y1);
		word.rotation = (word.rotation - rotation + 4) % 4;
	}
	auto turned_rules = rules;
	for (auto &rule : turned_rules) {
		TurnUpright(rotation, size, rule.x0, rule.y0, rule.x1, rule.y1);
	}
	auto tables = FindUprightTables(std::move(words), turned_rules, force);
	for (auto &table : tables) {
		TurnUpright((4 - rotation) % 4, size, table.x0, table.y0, table.x1, table.y1);
	}
	if (!tables.empty()) {
		page_words.erase(std::remove_if(page_words.begin(), page_words.end(), inside), page_words.end());
	}
	return tables;
}

std::vector<PageTable> ReconstructTableGrids(std::vector<LayoutWord> page_words,
                                             const std::vector<pdf_page::Rule> &rules, bool force) {
	std::vector<PageTable> tables;
	for (int rotation = 1; rotation < 4; rotation++) {
		for (auto &found : TakeTurnedTables(page_words, rules, rotation, force)) {
			tables.push_back(std::move(found));
		}
	}
	for (auto &found : FindUprightTables(std::move(page_words), rules, force)) {
		tables.push_back(std::move(found));
	}
	std::stable_sort(tables.begin(), tables.end(), [](const PageTable &a, const PageTable &b) { return a.y0 < b.y0; });
	return tables;
}

} // namespace pdf
} // namespace duckdb
