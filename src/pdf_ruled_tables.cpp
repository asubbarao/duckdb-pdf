// Tables drawn with ruling lines: rules into grids of cells, some of them merged.
#include "pdf_ruled_tables.hpp"

#include <algorithm>
#include <cmath>
#include <map>
#include <numeric>

namespace duckdb {
namespace pdf {

namespace {

// Rules closer than this are one rule: a double line, or the two edges of a thin bar.
constexpr double SAME_RULE_DISTANCE = 3.0;
// Rules that miss each other by no more than this still meet.
constexpr double TOUCH_DISTANCE = 3.0;
// Shorter rules are tick marks, check boxes and parts of drawings.
constexpr double MIN_RULE_LENGTH = 8.0;
// Tables of two or more columns are at least this wide.
constexpr double MIN_STACK_WIDTH = 72.0;
// A border separates two cells when rules cover this share of the side they share.
constexpr double MIN_BORDER_SHARE = 0.5;

// A drawing or hatching can cross thousands of lines; no page holds a table that large.
constexpr size_t MAX_CELLS = 50000;
constexpr size_t MAX_LINES = 5000;

// A rule along one axis: a horizontal rule is at `at` = y and runs along x.
struct Line {
	double at;
	double from;
	double to;
};

// Values that lie close together, each group replaced by its mean.
std::vector<double> Cluster(std::vector<double> values, double distance) {
	std::vector<double> centers;
	std::sort(values.begin(), values.end());
	for (size_t start = 0; start < values.size();) {
		size_t end = start + 1;
		while (end < values.size() && values[end] - values[end - 1] <= distance) {
			end++;
		}
		centers.push_back(std::accumulate(values.begin() + start, values.begin() + end, 0.0) / (end - start));
		start = end;
	}
	return centers;
}

double Nearest(const std::vector<double> &sorted, double value) {
	auto above = std::lower_bound(sorted.begin(), sorted.end(), value);
	if (above == sorted.begin()) {
		return *above;
	}
	if (above == sorted.end() || value - *(above - 1) < *above - value) {
		return *(above - 1);
	}
	return *above;
}

// Put the rules of one direction on common positions and join the pieces that touch.
std::vector<Line> JoinLines(std::vector<Line> pieces) {
	std::vector<double> positions;
	for (auto &piece : pieces) {
		positions.push_back(piece.at);
	}
	positions = Cluster(std::move(positions), 1.0);
	for (auto &piece : pieces) {
		piece.at = Nearest(positions, piece.at);
	}
	std::sort(pieces.begin(), pieces.end(),
	          [](const Line &a, const Line &b) { return a.at != b.at ? a.at < b.at : a.from < b.from; });
	std::vector<Line> lines;
	for (auto &piece : pieces) {
		if (!lines.empty() && lines.back().at == piece.at && piece.from <= lines.back().to + TOUCH_DISTANCE) {
			lines.back().to = std::max(lines.back().to, piece.to);
		} else {
			lines.push_back(piece);
		}
	}
	lines.erase(std::remove_if(lines.begin(), lines.end(),
	                           [](const Line &line) { return line.to - line.from < MIN_RULE_LENGTH; }),
	            lines.end());
	return lines;
}

// Groups of things that were found to belong together.
class Groups {
public:
	explicit Groups(size_t count) : parent(count) {
		std::iota(parent.begin(), parent.end(), size_t(0));
	}
	size_t First(size_t i) {
		while (parent[i] != i) {
			i = parent[i] = parent[parent[i]];
		}
		return i;
	}
	void Join(size_t a, size_t b) {
		a = First(a);
		b = First(b);
		parent[std::max(a, b)] = std::min(a, b);
	}

private:
	std::vector<size_t> parent;
};

// Whether a rule at `at` covers most of the stretch between `from` and `to`. The lines are
// sorted by position.
bool HasBorder(const std::vector<Line> &lines, double at, double from, double to) {
	double covered = 0.0;
	auto line = std::lower_bound(lines.begin(), lines.end(), at - SAME_RULE_DISTANCE,
	                             [](const Line &l, double position) { return l.at < position; });
	for (; line != lines.end() && line->at <= at + SAME_RULE_DISTANCE; ++line) {
		covered = std::max(covered, std::min(line->to, to) - std::max(line->from, from));
	}
	return covered >= MIN_BORDER_SHARE * (to - from);
}

RuledGrid MakeGrid(const std::vector<Line> &across, const std::vector<Line> &down) {
	RuledGrid grid;
	// The ends of the rules are boundaries too: many tables have no line at the sides.
	for (auto &line : down) {
		grid.x.push_back(line.at);
	}
	for (auto &line : across) {
		grid.y.push_back(line.at);
	}
	auto add_ends = [](std::vector<double> &boundaries, const std::vector<Line> &lines) {
		double first = lines.front().from, last = lines.front().to;
		for (auto &line : lines) {
			first = std::min(first, line.from);
			last = std::max(last, line.to);
		}
		boundaries.push_back(first);
		boundaries.push_back(last);
	};
	add_ends(grid.x, across);
	add_ends(grid.y, down);
	grid.x = Cluster(std::move(grid.x), SAME_RULE_DISTANCE);
	grid.y = Cluster(std::move(grid.y), SAME_RULE_DISTANCE);
	if (grid.x.size() < 2 || grid.y.size() < 2) {
		return RuledGrid();
	}
	const size_t columns = grid.Columns(), rows = grid.Rows();
	if (rows * columns > MAX_CELLS) {
		return RuledGrid();
	}
	Groups cells(rows * columns);
	for (size_t r = 0; r < rows; r++) {
		for (size_t c = 0; c < columns; c++) {
			if (c + 1 < columns && !HasBorder(down, grid.x[c + 1], grid.y[r], grid.y[r + 1])) {
				cells.Join(r * columns + c, r * columns + c + 1);
			}
			if (r + 1 < rows && !HasBorder(across, grid.y[r + 1], grid.x[c], grid.x[c + 1])) {
				cells.Join(r * columns + c, (r + 1) * columns + c);
			}
		}
	}
	for (size_t i = 0; i < rows * columns; i++) {
		grid.merged.push_back(cells.First(i));
	}
	return grid;
}

// The grids of the rules that `use` accepts.
template <class USE>
std::vector<RuledGrid> GridsFrom(const std::vector<pdf_page::Rule> &rules, USE use) {
	std::vector<Line> across, down;
	for (auto &rule : rules) {
		if (!use(rule)) {
			continue;
		}
		if (rule.Horizontal()) {
			across.push_back({rule.y0, rule.x0, rule.x1});
		} else {
			down.push_back({rule.x0, rule.y0, rule.y1});
		}
	}
	across = JoinLines(std::move(across));
	down = JoinLines(std::move(down));

	if (across.size() > MAX_LINES || down.size() > MAX_LINES) {
		return {};
	}
	Groups groups(across.size() + down.size());
	for (size_t a = 0; a < across.size(); a++) {
		for (size_t d = 0; d < down.size(); d++) {
			if (across[a].at >= down[d].from - TOUCH_DISTANCE && across[a].at <= down[d].to + TOUCH_DISTANCE &&
			    down[d].at >= across[a].from - TOUCH_DISTANCE && down[d].at <= across[a].to + TOUCH_DISTANCE) {
				groups.Join(a, across.size() + d);
			}
		}
	}
	std::map<size_t, std::pair<std::vector<Line>, std::vector<Line>>> touching;
	for (size_t a = 0; a < across.size(); a++) {
		touching[groups.First(a)].first.push_back(across[a]);
	}
	for (size_t d = 0; d < down.size(); d++) {
		touching[groups.First(across.size() + d)].second.push_back(down[d]);
	}
	std::vector<RuledGrid> grids;
	for (auto &group : touching) {
		if (group.second.first.empty() || group.second.second.empty()) {
			continue;
		}
		auto grid = MakeGrid(group.second.first, group.second.second);
		if (!grid.merged.empty()) {
			grids.push_back(std::move(grid));
		}
	}
	return grids;
}

// Many tables shade every other row. Join the bands that divide the same width into the same
// columns; the rows between them are the ones left white. `grids` are in order from the top.
void JoinShadedBands(std::vector<RuledGrid> &grids) {
	constexpr double MOST_WHITE_ROWS = 1.6;
	const auto same_columns = [](const RuledGrid &a, const RuledGrid &b) {
		return a.x.size() == b.x.size() && std::equal(a.x.begin(), a.x.end(), b.x.begin(), [](double l, double r) {
			       return std::fabs(l - r) <= TOUCH_DISTANCE;
		       });
	};
	for (size_t i = 0; i < grids.size(); i++) {
		for (size_t next = i + 1; next < grids.size();) {
			auto &band = grids[i];
			const auto &below = grids[next];
			const double white = below.y.front() - band.y.back();
			const double height = std::max(band.y.back() - band.y[band.y.size() - 2], below.y[1] - below.y.front());
			if (band.Columns() < 2 || !same_columns(band, below) || white <= 0 || white > MOST_WHITE_ROWS * height) {
				next++;
				continue;
			}
			// The white row, or only a gap between two shaded ones.
			const size_t columns = band.Columns();
			if (white > SAME_RULE_DISTANCE) {
				for (size_t c = 0; c < columns; c++) {
					band.merged.push_back(band.merged.size());
				}
				band.y.push_back(below.y.front());
			}
			const size_t offset = band.merged.size();
			for (size_t cell : below.merged) {
				band.merged.push_back(offset + cell);
			}
			band.y.insert(band.y.end(), below.y.begin() + 1, below.y.end());
			band.is_shaded_in_turns = true;
			grids.erase(grids.begin() + static_cast<std::ptrdiff_t>(next));
		}
	}
}

} // namespace

size_t RuledGrid::Band(const std::vector<double> &boundaries, double position) {
	auto above = std::upper_bound(boundaries.begin(), boundaries.end(), position);
	if (above == boundaries.begin() || above == boundaries.end()) {
		return boundaries.size() - 1;
	}
	return static_cast<size_t>(above - boundaries.begin()) - 1;
}

void RuledGrid::SplitColumn(double position) {
	const size_t columns = Columns(), split = Band(x, position);
	if (split >= columns) {
		return;
	}
	auto moved = [&](size_t cell) {
		const size_t row = cell / columns, column = cell % columns;
		return row * (columns + 1) + column + (column > split);
	};
	std::vector<size_t> wider;
	for (size_t cell = 0; cell < merged.size(); cell++) {
		wider.push_back(moved(merged[cell]));
		if (cell % columns == split) {
			wider.push_back(wider.back());
		}
	}
	merged = std::move(wider);
	x.insert(x.begin() + split + 1, position);
}

void RuledGrid::AddRow(bool above, double height) {
	const size_t columns = Columns();
	if (above) {
		for (size_t &cell : merged) {
			cell += columns;
		}
		std::vector<size_t> row(columns);
		std::iota(row.begin(), row.end(), size_t(0));
		merged.insert(merged.begin(), row.begin(), row.end());
		y.insert(y.begin(), y.front() - height);
		return;
	}
	for (size_t c = 0; c < columns; c++) {
		merged.push_back(merged.size());
	}
	y.push_back(y.back() + height);
}

void RuledGrid::AddFirstColumn(double left) {
	const size_t columns = Columns();
	std::vector<size_t> wider;
	for (size_t cell = 0; cell < merged.size(); cell++) {
		if (cell % columns == 0) {
			wider.push_back(wider.size());
		}
		wider.push_back(merged[cell] + merged[cell] / columns + 1);
	}
	merged = std::move(wider);
	x.insert(x.begin(), left);
}

std::vector<RuleStack> FindRuleStacks(const std::vector<pdf_page::Rule> &rules) {
	std::vector<Line> across;
	for (auto &rule : rules) {
		if (rule.Horizontal() && !rule.is_fill_edge) {
			across.push_back({rule.y0, rule.x0, rule.x1});
		}
	}
	std::vector<RuleStack> stacks;
	for (auto &line : JoinLines(std::move(across))) {
		if (line.to - line.from < MIN_STACK_WIDTH) {
			continue;
		}
		auto stack = std::find_if(stacks.begin(), stacks.end(), [&](const RuleStack &s) {
			return std::fabs(s.x0 - line.from) <= TOUCH_DISTANCE && std::fabs(s.x1 - line.to) <= TOUCH_DISTANCE;
		});
		if (stack == stacks.end()) {
			stacks.push_back({line.from, line.to, {line.at}});
		} else if (line.at - stack->y.back() > SAME_RULE_DISTANCE) {
			stack->y.push_back(line.at);
		}
	}
	stacks.erase(std::remove_if(stacks.begin(), stacks.end(), [](const RuleStack &s) { return s.y.size() < 2; }),
	             stacks.end());
	return stacks;
}

std::vector<RuledGrid> FindRuledGrids(const std::vector<pdf_page::Rule> &rules) {
	auto grids = GridsFrom(rules, [](const pdf_page::Rule &rule) { return !rule.is_fill_edge; });
	grids.erase(std::remove_if(
	                grids.begin(), grids.end(),
	                [](const RuledGrid &grid) { return grid.Rows() < 2 || (grid.Columns() < 2 && grid.Rows() < 3); }),
	            grids.end());
	// Shading often follows the lines of text rather than the cells, so it only counts
	// where no lines draw a table.
	const size_t drawn = grids.size();
	auto shaded = GridsFrom(rules, [&](const pdf_page::Rule &rule) {
		const double x = 0.5 * (rule.x0 + rule.x1), y = 0.5 * (rule.y0 + rule.y1);
		for (size_t i = 0; i < drawn; i++) {
			if (RuledGrid::Band(grids[i].x, x) < grids[i].Columns() &&
			    RuledGrid::Band(grids[i].y, y) < grids[i].Rows()) {
				return false;
			}
		}
		return true;
	});
	std::sort(shaded.begin(), shaded.end(),
	          [](const RuledGrid &a, const RuledGrid &b) { return a.y.front() < b.y.front(); });
	JoinShadedBands(shaded);
	for (auto &grid : shaded) {
		const bool overlaps_drawn =
		    std::any_of(grids.begin(), grids.begin() + static_cast<std::ptrdiff_t>(drawn), [&](const RuledGrid &other) {
			    const double width =
			        std::min(grid.x.back(), other.x.back()) - std::max(grid.x.front(), other.x.front());
			    const double height =
			        std::min(grid.y.back(), other.y.back()) - std::max(grid.y.front(), other.y.front());
			    return width > MIN_RULE_LENGTH && height > MIN_RULE_LENGTH;
		    });
		if (grid.Columns() >= 2 && grid.Rows() >= 2 && !overlaps_drawn) {
			grids.push_back(std::move(grid));
		}
	}
	std::sort(grids.begin(), grids.end(),
	          [](const RuledGrid &a, const RuledGrid &b) { return a.y.front() < b.y.front(); });
	return grids;
}

} // namespace pdf
} // namespace duckdb
