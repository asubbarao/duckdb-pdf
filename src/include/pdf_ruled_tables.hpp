// Tables drawn with ruling lines: rules into grids of cells, some of them merged.
//
// Standard types only, so it can be read and tested without DuckDB or Poppler.
#pragma once

#include "page_reader.hpp"

#include <cstddef>
#include <vector>

namespace duckdb {
namespace pdf {

// A group of rules that touch each other. Rows and columns are the bands between
// neighbouring boundaries; cells with no rule between them are one merged cell.
struct RuledGrid {
	std::vector<double> x; // column boundaries, left to right
	std::vector<double> y; // row boundaries, top to bottom
	// For each cell, row by row, the merged cell it belongs to, named by the position of
	// that cell's first member.
	std::vector<size_t> merged;
	// Only every other row is shaded, so the table can begin and end with a white row outside.
	bool is_shaded_in_turns = false;

	size_t Columns() const {
		return x.size() - 1;
	}
	size_t Rows() const {
		return y.size() - 1;
	}
	// Add a column boundary inside a column. The cells on its two sides stay one merged cell.
	void SplitColumn(double position);
	// Add a row above the first or below the last one, `height` tall.
	void AddRow(bool above, double height);
	// Add a column that begins at `left`, before the first. Each of its cells stands alone.
	void AddFirstColumn(double left);
	// The band a position falls into, or the number of bands when it is outside.
	static size_t Band(const std::vector<double> &boundaries, double position);
};

// Horizontal rules of the same width under each other, as journals set above, inside and
// below a table that has no vertical lines.
struct RuleStack {
	double x0 = 0.0;
	double x1 = 0.0;
	std::vector<double> y; // top to bottom, at least two
};

std::vector<RuleStack> FindRuleStacks(const std::vector<pdf_page::Rule> &rules);

// The grids on a page with at least two rows and columns, or one column of three rows, from
// top to bottom.
std::vector<RuledGrid> FindRuledGrids(const std::vector<pdf_page::Rule> &rules);

} // namespace pdf
} // namespace duckdb
