// Table engine: words and ruling lines into grids of cells.
#include "pdf_table_grid.hpp"
#include "pdf_elements.hpp"
#include "pdf_ruled_tables.hpp"

#include <limits>
#include <numeric>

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

static double MedianCharacterWidth(const std::vector<LayoutWord> &words) {
	std::vector<double> widths;
	for (auto &word : words) {
		const size_t characters = Utf8CodepointCount(word.text);
		if (word.x1 > word.x0 && characters > 0) {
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

bool HasDottedLeader(const string &text) {
	int run = 0;
	for (char c : text) {
		run = c == '.' ? run + 1 : c == ' ' ? run : 0;
		if (run >= 5) {
			return true;
		}
	}
	return false;
}

// A value rather than words: it has more digits and signs than letters.
static bool IsValue(const string &text) {
	size_t letters = 0, others = 0;
	for (unsigned char c : text) {
		letters += std::isalpha(c) != 0;
		others += c != ' ' && !std::isalpha(c);
	}
	return others > letters;
}

static bool IsNumber(const string &text) {
	return IsValue(text) && std::any_of(text.begin(), text.end(), [](unsigned char c) { return std::isdigit(c); });
}

// The number of a footnote, as in "1,800 (1)", and the time after a date belong to the
// value before them.
static bool CompletesValue(const string &text) {
	return (text.size() <= 4 && text.front() == '(' && text.back() == ')') || text.find(':') != string::npos;
}

// Two numbers do not form a phrase, so a smaller gap than between words separates them.
constexpr double NUMBER_GAP_SHARE = 0.5;

// Whether two neighbouring words of a line stand in different cells: the gap is wide,
// the first is dots that lead to a value, or both are values and a gutter runs between.
static bool CellEndsBetween(const LayoutWord &word, const LayoutWord &next, double gap_tol,
                            const std::vector<double> &gutters) {
	const double gap = next.x0 - word.x1;
	if (gap > gap_tol || HasDottedLeader(word.text)) {
		return true;
	}
	if (gap > NUMBER_GAP_SHARE * gap_tol && IsNumber(word.text) && IsNumber(next.text) && !CompletesValue(next.text)) {
		return true;
	}
	const auto gutter = std::lower_bound(gutters.begin(), gutters.end(), word.x1 - 1.0);
	return gutter != gutters.end() && *gutter <= next.x0 + 1.0 && IsValue(word.text) && IsValue(next.text);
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
	auto text_until = [&](size_t end) {
		return LineText(
		    {row.begin() + static_cast<std::ptrdiff_t>(first), row.begin() + static_cast<std::ptrdiff_t>(end)});
	};
	for (size_t i = 1; i < row.size(); ++i) {
		if (!CellEndsBetween(row[i - 1], row[i], gap_tol, gutters)) {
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

static void MergeContinuationCells(std::vector<std::vector<ProvCell>> &grid) {
	if (grid.size() < 2) {
		return;
	}
	std::vector<double> right_edges(grid.front().size(), 0.0);
	for (auto &row : grid) {
		for (size_t c = 0; c < row.size(); c++) {
			if (!row[c].text.empty()) {
				right_edges[c] = std::max(right_edges[c], row[c].x1);
			}
		}
	}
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
		    cur.front().text.empty() &&
		    std::none_of(cur.begin(), cur.end(), [](const ProvCell &cell) { return IsValue(cell.text); });
		for (size_t c = 0; c < cur.size(); ++c) {
			bool pc = !prev[c].text.empty();
			bool cc = !cur[c].text.empty();
			filled_prev += pc;
			filled_cur += cc;
			wrapped += pc && cc && (words_only || Wraps(prev[c], cur[c], right_edges[c]));
		}
		bool is_cont = filled_cur > 0 && filled_cur < filled_prev && wrapped == filled_cur;
		if (!is_cont) {
			out.push_back(cur);
			continue;
		}
		for (size_t c = 0; c < cur.size(); ++c) {
			if (cur[c].text.empty()) {
				continue;
			}
			if (!out.back()[c].text.empty()) {
				out.back()[c].text.push_back(' ');
			}
			out.back()[c].text += cur[c].text;
			out.back()[c].x0 = std::min(out.back()[c].x0, cur[c].x0);
			out.back()[c].x1 = std::max(out.back()[c].x1, cur[c].x1);
			out.back()[c].y0 = std::min(out.back()[c].y0, cur[c].y0);
			out.back()[c].y1 = std::max(out.back()[c].y1, cur[c].y1);
			out.back()[c].starts_with_bullet = out.back()[c].starts_with_bullet || cur[c].starts_with_bullet;
		}
	}
	grid = std::move(out);
}

// Two or three columns of prose line up like a table, but their cells are parts of
// sentences.
static bool IsRunningText(const std::vector<std::vector<string>> &grid) {
	size_t cells = 0, sentences = 0;
	for (auto &row : grid) {
		for (auto &cell : row) {
			cells += !cell.empty();
			sentences += std::count(cell.begin(), cell.end(), ' ') >= 3;
		}
	}
	return sentences * 100 > cells * 60;
}

// Bullets beside their items, perhaps with headings between them. A bullet from a symbol
// font can be any character, but it is the same one each time.
static bool IsBulletList(const std::vector<std::vector<string>> &grid) {
	if (grid.front().size() != 2) {
		return false;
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
		size_t entries = 0, continued = 0, full = 0;
		for (auto &row : grid) {
			const auto &text = row[c].text;
			if (text.empty()) {
				continue;
			}
			entries++;
			continued +=
			    std::count(text.begin(), text.end(), ' ') >= 5 && std::islower(static_cast<unsigned char>(text[0]));
			full += row[c].x1 > right - 0.1 * (right - left);
		}
		if (continued >= 3 && continued * 2 > entries && full * 3 > entries * 2) {
			return true;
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
	return entries * 2 > grid.size();
}

// A stream table repeats geometry and typography across rows; cards repeat those
// properties only inside each independent stack, so their assembled rows diverge.
static bool PassesTabularGate(const std::vector<std::vector<string>> &grid,
                              const std::vector<std::vector<ProvCell>> *evidence, double edge_tol, bool lattice) {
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
		if (density < 0.4 && HasBlankColumns(grid)) {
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

	if (HasStrayColumns(grid) || IsRunningText(grid) || IsTableOfContents(grid) || IsBulletList(grid) ||
	    HasProseColumn(*evidence)) {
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
			if (cell.starts_with_bullet) {
				return false;
			}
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
	double bottom = 0.0;
	for (auto &line : WordLines(std::move(words))) {
		double top = line.front().y0;
		for (auto &word : line) {
			top = std::min(top, word.y0);
		}
		if (bottom > 0.0) {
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

// Put rows of words that stand apart into the columns the gutters between them show.
static std::vector<std::vector<string>> ReconstructWhitespaceGrid(const std::vector<std::vector<LayoutWord>> &rows,
                                                                  double gap_tol, double col_tol, bool force) {
	std::vector<std::vector<string>> grid;
	std::vector<std::vector<ProvCell>> row_cells;
	for (auto &row : rows) {
		row_cells.push_back(GroupRowIntoCells(row, gap_tol, row_cells.size()));
	}
	const auto columns = FindColumns(row_cells);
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
	std::vector<std::vector<ProvCell>> cell_grid;
	for (auto &cells : row_cells) {
		std::vector<ProvCell> line(columns.size());
		for (auto &cell : cells) {
			auto &target = line[ColumnOf(cell, columns)];
			if (target.text.empty()) {
				target = cell;
				continue;
			}
			target.text += ' ' + cell.text;
			target.x0 = std::min(target.x0, cell.x0);
			target.x1 = std::max(target.x1, cell.x1);
			target.y0 = std::min(target.y0, cell.y0);
			target.y1 = std::max(target.y1, cell.y1);
			target.starts_with_bullet = target.starts_with_bullet || cell.starts_with_bullet;
		}
		cell_grid.push_back(std::move(line));
	}

	MergeContinuationCells(cell_grid);
	for (const auto &cells : cell_grid) {
		std::vector<string> line;
		line.reserve(cells.size());
		for (const auto &cell : cells) {
			line.push_back(cell.text);
		}
		grid.push_back(std::move(line));
	}
	if (!force && !PassesTabularGate(grid, &cell_grid, col_tol * 1.5, /*lattice=*/false)) {
		grid.clear();
	}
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

// One table from its words alone; empty when they do not form one (prose, a single column
// or row, irregular rows).
static std::vector<std::vector<string>> ReconstructPageGrid(std::vector<LayoutWord> page_words, bool force) {
	const TextMetrics metrics(page_words);
	const auto rows = RowsOfWords(std::move(page_words), metrics);
	if (rows.size() < 2) {
		return {};
	}
	return ReconstructWhitespaceGrid(rows, metrics.CellGap(), metrics.EdgeTolerance(), force);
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
		// A section heading can have a large gap but is narrower than the table
		// header immediately below it; do not let it seed the table region.
		if (start + 1 < row_cells.size() && row_cells[start + 1].size() >= row_cells[start].size() + 2) {
			start++;
			continue;
		}
		size_t end = start + 1;
		while (end < row_cells.size()) {
			if (IsTabularRow(row_cells[end], clear_gap_tol) ||
			    IsTableContinuationRow(row_cells[end], row_cells, start, end, col_tol, clear_gap_tol)) {
				end++;
				continue;
			}
			break;
		}
		if (end - start >= 3) {
			std::vector<LayoutWord> region_words;
			for (size_t r = start; r < end; ++r) {
				region_words.insert(region_words.end(), word_rows[r].begin(), word_rows[r].end());
			}
			auto grid = ReconstructPageGrid(region_words, force);
			if (!grid.empty()) {
				tables.push_back(TableAround(std::move(grid), region_words));
			}
		}
		start = end;
	}
	// A page whose whole layout is one table (a calendar month) has no prose to
	// separate it from, so region segmentation can miss it; keep the whole-page
	// reading as a floor so segmentation only ever adds tables.
	if (tables.empty()) {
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
			table.cells = ReconstructPageGrid(std::move(inside), force);
			if (!table.cells.empty() && !LeavesOutLabels(table, page_words)) {
				page_words.erase(std::remove_if(page_words.begin(), page_words.end(), contains), page_words.end());
				tables.push_back(std::move(table));
			}
			first = last;
		}
	}
	return tables;
}

std::vector<PageTable> ReconstructTableGrids(std::vector<LayoutWord> page_words,
                                             const std::vector<pdf_page::Rule> &rules, bool force) {
	std::vector<PageTable> tables;
	std::vector<LayoutWord> outside;
	for (auto &ruled : FindRuledGrids(rules)) {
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
		tables.push_back(
		    {std::move(grid), ruled.x.front(), ruled.y.front(), ruled.x.back(), ruled.y.back(), /*is_ruled=*/true});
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

} // namespace pdf
} // namespace duckdb
