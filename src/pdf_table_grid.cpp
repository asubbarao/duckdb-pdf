// Table engine: words and ruling lines into grids of cells.
#include "pdf_table_grid.hpp"
#include "read_elements.hpp"

namespace duckdb {
namespace pdf {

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

RulingLines RulesForPage(const std::vector<pdf_qpdf::RuledSegment> &segments, int page_index0) {
	RulingLines rules;
	int target_page = page_index0 + 1;
	std::vector<double> v_raw, h_raw;
	for (const auto &seg : segments) {
		if (seg.page != target_page) {
			continue;
		}
		double x0 = seg.x0, y0 = seg.y0, x1 = seg.x1, y1 = seg.y1;
		double dx = std::fabs(x1 - x0), dy = std::fabs(y1 - y0);
		double len = std::sqrt(dx * dx + dy * dy);
		if (len < 8.0) {
			continue; // ignore tick marks / short fragments
		}
		if (dx <= 1.5 || dx * 20 < dy) {
			// vertical — x unchanged
			v_raw.push_back(0.5 * (x0 + x1));
		} else if (dy <= 1.5 || dy * 20 < dx) {
			// horizontal — flip y into poppler text_list space
			double y_pdf = 0.5 * (y0 + y1);
			h_raw.push_back(seg.page_height - y_pdf);
		}
	}
	rules.v_rules = Cluster1D(std::move(v_raw), 1.5);
	rules.h_rules = Cluster1D(std::move(h_raw), 1.5);
	return rules;
}

struct ProvCell {
	double xMin = 0, xMax = 0, yMin = 0, yMax = 0;
	double baseline = 0;
	double font_size = 0;
	string text;
	size_t row = 0;
	size_t baseline_count = 0;
	size_t font_count = 0;
	bool starts_with_bullet = false;
};

// Dotted leaders are navigation typography, not repeated table cell content.
static bool HasDottedLeader(const string &text) {
	int run = 0;
	for (char c : text) {
		run = c == '.' ? run + 1 : 0;
		if (run >= 5) {
			return true;
		}
	}
	return false;
}

// Group words of one geometric row into provisional cells by small x-gaps.
static std::vector<ProvCell> GroupRowIntoCells(std::vector<PdfWord> row, double gap_tol, size_t row_idx) {
	std::vector<ProvCell> cells;
	if (row.empty()) {
		return cells;
	}
	std::sort(row.begin(), row.end(), [](const PdfWord &a, const PdfWord &b) { return a.xMin < b.xMin; });
	ProvCell cur;
	cur.xMin = row[0].xMin;
	cur.xMax = row[0].xMax;
	cur.yMin = row[0].yMin;
	cur.yMax = row[0].yMax;
	cur.baseline = row[0].yMax;
	cur.baseline_count = 1;
	if (row[0].font_size > 0) {
		cur.font_size = row[0].font_size;
		cur.font_count = 1;
	}
	cur.text = row[0].text;
	cur.row = row_idx;
	for (size_t i = 1; i < row.size(); ++i) {
		double gap = row[i].xMin - cur.xMax;
		if (gap <= gap_tol) {
			if (!cur.text.empty()) {
				cur.text.push_back(' ');
			}
			cur.text += row[i].text;
			cur.xMax = std::max(cur.xMax, row[i].xMax);
			cur.xMin = std::min(cur.xMin, row[i].xMin);
			cur.yMin = std::min(cur.yMin, row[i].yMin);
			cur.yMax = std::max(cur.yMax, row[i].yMax);
			cur.baseline = (cur.baseline * static_cast<double>(cur.baseline_count) + row[i].yMax) /
			               static_cast<double>(cur.baseline_count + 1);
			cur.baseline_count++;
			if (row[i].font_size > 0) {
				cur.font_size = (cur.font_size * static_cast<double>(cur.font_count) + row[i].font_size) /
				                static_cast<double>(cur.font_count + 1);
				cur.font_count++;
			}
		} else {
			cur.starts_with_bullet = ElemIsListMarkerLine(cur.text);
			cells.push_back(std::move(cur));
			cur = ProvCell {};
			cur.xMin = row[i].xMin;
			cur.xMax = row[i].xMax;
			cur.yMin = row[i].yMin;
			cur.yMax = row[i].yMax;
			cur.baseline = row[i].yMax;
			cur.baseline_count = 1;
			if (row[i].font_size > 0) {
				cur.font_size = row[i].font_size;
				cur.font_count = 1;
			}
			cur.text = row[i].text;
			cur.row = row_idx;
		}
	}
	cur.starts_with_bullet = ElemIsListMarkerLine(cur.text);
	cells.push_back(std::move(cur));
	return cells;
}

// Build a global column model from provisional cells by left- AND right-edge
// recurrence across rows. Returns sorted column center x positions.
static std::vector<double> DetectColumnsGlobal(const std::vector<std::vector<ProvCell>> &row_cells, double col_tol) {
	const size_t n_rows = row_cells.size();
	if (n_rows == 0) {
		return {};
	}

	// Vote for alignment positions (xMin left, xMax right) that recur across rows.
	// Key is quantized x; value is set of row indices that voted.
	std::map<long, std::set<size_t>> left_votes;
	std::map<long, std::set<size_t>> right_votes;
	auto quant = [&](double x) -> long {
		return static_cast<long>(std::llround(x / std::max(col_tol, 0.5)));
	};

	for (size_t r = 0; r < n_rows; ++r) {
		for (const auto &c : row_cells[r]) {
			left_votes[quant(c.xMin)].insert(r);
			right_votes[quant(c.xMax)].insert(r);
		}
	}

	int min_support = std::max(2, static_cast<int>(std::ceil(0.35 * static_cast<double>(n_rows))));

	// Collect supported edge positions (de-quantize to mean of raw edges near key)
	std::vector<double> supported_edges;
	auto collect = [&](const std::map<long, std::set<size_t>> &votes, bool is_left) {
		for (const auto &kv : votes) {
			if (static_cast<int>(kv.second.size()) < min_support) {
				continue;
			}
			// average the actual edges for cells that voted this bucket
			std::vector<double> xs;
			for (size_t r : kv.second) {
				for (const auto &c : row_cells[r]) {
					long q = is_left ? quant(c.xMin) : quant(c.xMax);
					if (q == kv.first) {
						xs.push_back(is_left ? c.xMin : c.xMax);
					}
				}
			}
			if (!xs.empty()) {
				supported_edges.push_back(Median(xs));
			}
		}
	};
	collect(left_votes, true);
	collect(right_votes, false);

	// Also always include cell midpoints that co-occur in many rows (center-aligned)
	std::map<long, std::set<size_t>> mid_votes;
	for (size_t r = 0; r < n_rows; ++r) {
		for (const auto &c : row_cells[r]) {
			mid_votes[quant(0.5 * (c.xMin + c.xMax))].insert(r);
		}
	}
	for (const auto &kv : mid_votes) {
		if (static_cast<int>(kv.second.size()) < min_support) {
			continue;
		}
		std::vector<double> xs;
		for (size_t r : kv.second) {
			for (const auto &c : row_cells[r]) {
				double mid = 0.5 * (c.xMin + c.xMax);
				if (quant(mid) == kv.first) {
					xs.push_back(mid);
				}
			}
		}
		if (!xs.empty()) {
			supported_edges.push_back(Median(xs));
		}
	}

	if (supported_edges.empty()) {
		// Fallback: use modal per-row cell midpoints from rows with modal cell count
		std::map<int, int> count_hist;
		for (const auto &rc : row_cells) {
			count_hist[static_cast<int>(rc.size())]++;
		}
		int modal_n = 0, modal_c = 0;
		for (const auto &kv : count_hist) {
			if (kv.second > modal_c && kv.first >= 2) {
				modal_c = kv.second;
				modal_n = kv.first;
			}
		}
		if (modal_n < 2) {
			return {};
		}
		std::vector<std::vector<double>> col_mids(static_cast<size_t>(modal_n));
		for (const auto &rc : row_cells) {
			if (static_cast<int>(rc.size()) != modal_n) {
				continue;
			}
			for (int i = 0; i < modal_n; ++i) {
				col_mids[static_cast<size_t>(i)].push_back(
				    0.5 * (rc[static_cast<size_t>(i)].xMin + rc[static_cast<size_t>(i)].xMax));
			}
		}
		std::vector<double> cols;
		for (auto &m : col_mids) {
			if (!m.empty()) {
				cols.push_back(Median(m));
			}
		}
		return cols;
	}

	// Cluster supported edges into column anchors. Edges that are close belong
	// to the same column (left+right of a narrow column, or left-only/right-only).
	// Then derive one center per column from provisional cells matching that anchor.
	auto edge_clusters = Cluster1D(supported_edges, col_tol * 1.5);

	// Assign each provisional cell to nearest edge-cluster by min(|xMin-e|,|xMax-e|,|mid-e|).
	// Columns are the clusters that receive cells from ≥ min_support rows.
	std::vector<std::set<size_t>> cluster_rows(edge_clusters.size());
	std::vector<std::vector<double>> cluster_mids(edge_clusters.size());
	for (size_t r = 0; r < n_rows; ++r) {
		// Greedy L→R assignment so two cells in one row don't share a column.
		std::vector<bool> used(edge_clusters.size(), false);
		std::vector<ProvCell> cells = row_cells[r];
		std::sort(cells.begin(), cells.end(), [](const ProvCell &a, const ProvCell &b) { return a.xMin < b.xMin; });
		for (const auto &c : cells) {
			double mid = 0.5 * (c.xMin + c.xMax);
			size_t best = edge_clusters.size();
			double best_d = 1e300;
			for (size_t k = 0; k < edge_clusters.size(); ++k) {
				if (used[k]) {
					continue;
				}
				double e = edge_clusters[k];
				double d = std::min({std::fabs(c.xMin - e), std::fabs(c.xMax - e), std::fabs(mid - e)});
				// Prefer columns to the right as we scan L→R only when distances tie-ish
				if (d < best_d - 1e-6 ||
				    (std::fabs(d - best_d) < 1e-6 && (best == edge_clusters.size() || e > edge_clusters[best]))) {
					// actually prefer smaller e for L→R stability
					if (d < best_d) {
						best_d = d;
						best = k;
					}
				}
			}
			// Accept only if reasonably close (wide numeric columns: right edge may be far from left)
			double width = std::max(c.xMax - c.xMin, col_tol);
			if (best < edge_clusters.size() && best_d <= std::max(col_tol * 2.5, width * 0.6)) {
				used[best] = true;
				cluster_rows[best].insert(r);
				cluster_mids[best].push_back(mid);
			}
		}
	}

	std::vector<double> cols;
	for (size_t k = 0; k < edge_clusters.size(); ++k) {
		if (static_cast<int>(cluster_rows[k].size()) >= min_support && !cluster_mids[k].empty()) {
			cols.push_back(Median(cluster_mids[k]));
		}
	}
	std::sort(cols.begin(), cols.end());
	// Final merge of columns that ended up nearly identical
	return Cluster1D(cols, col_tol);
}

// Assign a provisional cell to a global column by left/right/center alignment.
static size_t AssignCellToColumn(const ProvCell &c, const std::vector<double> &col_centers, double col_tol) {
	double mid = 0.5 * (c.xMin + c.xMax);
	size_t best = 0;
	double best_score = 1e300;
	for (size_t k = 0; k < col_centers.size(); ++k) {
		double center = col_centers[k];
		// score: best of left-align, right-align, center-align distance
		double d = std::min({std::fabs(c.xMin - center), std::fabs(c.xMax - center), std::fabs(mid - center)});
		// Also score by how well the cell "covers" the column center
		if (c.xMin - col_tol <= center && center <= c.xMax + col_tol) {
			d = std::min(d, 0.25 * std::fabs(mid - center));
		}
		if (d < best_score) {
			best_score = d;
			best = k;
		}
	}
	return best;
}

static void MergeContinuationCells(std::vector<std::vector<ProvCell>> &grid, bool allow_dense_continuation = false) {
	if (grid.size() < 2) {
		return;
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
		int shared_nonempty = 0;
		int only_cur = 0;
		for (size_t c = 0; c < cur.size(); ++c) {
			bool pc = !prev[c].text.empty();
			bool cc = !cur[c].text.empty();
			filled_prev += pc;
			filled_cur += cc;
			shared_nonempty += pc && cc;
			only_cur += !pc && cc;
		}
		bool sparse_enough =
		    allow_dense_continuation ? filled_cur < filled_prev : filled_cur <= std::max(1, filled_prev / 2);
		bool is_cont = filled_cur > 0 && filled_cur < filled_prev && shared_nonempty >= filled_cur && only_cur == 0 &&
		               sparse_enough;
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
			out.back()[c].xMin = std::min(out.back()[c].xMin, cur[c].xMin);
			out.back()[c].xMax = std::max(out.back()[c].xMax, cur[c].xMax);
			out.back()[c].yMin = std::min(out.back()[c].yMin, cur[c].yMin);
			out.back()[c].yMax = std::max(out.back()[c].yMax, cur[c].yMax);
			out.back()[c].starts_with_bullet = out.back()[c].starts_with_bullet || cur[c].starts_with_bullet;
		}
	}
	grid = std::move(out);
}

// A stream table repeats geometry and typography across rows; cards repeat those
// properties only inside each independent stack, so their assembled rows diverge.
static bool PassesTabularGate(const std::vector<std::vector<string>> &grid,
                              const std::vector<std::vector<ProvCell>> *evidence, double edge_tol, bool lattice) {
	if (grid.size() < 3) {
		return false;
	}
	if (grid.front().size() < 2) {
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
		// Rules already prove structure; only reject nearly empty grids.
		return modal_filled >= 1 && density >= 0.15 && grid.size() >= 2;
	}
	if (!evidence || evidence->size() != grid.size() || modal_filled < 2) {
		return false;
	}
	// Real tables keep a stable number of populated cells, with only a minority
	// of rows needing the one-cell tolerance for sparse continuations.
	if (density < 0.25) {
		return false;
	}

	std::vector<double> cell_heights;
	std::vector<double> font_sizes;
	for (const auto &row : *evidence) {
		for (const auto &cell : row) {
			if (cell.text.empty()) {
				continue;
			}
			cell_heights.push_back(cell.yMax - cell.yMin);
			if (cell.font_count > 0) {
				font_sizes.push_back(cell.font_size);
			}
			if (cell.starts_with_bullet || HasDottedLeader(cell.text)) {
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
				left_edges.push_back(row[c].xMin);
				right_edges.push_back(row[c].xMax);
				centers.push_back(0.5 * (row[c].xMin + row[c].xMax));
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

// Lattice reconstruction: rules define row/column bands.
static std::vector<std::vector<string>> ReconstructLatticeGrid(const std::vector<PdfWord> &page_words,
                                                               const RulingLines &rules) {
	std::vector<std::vector<string>> grid;
	if (!rules.Usable() || page_words.empty()) {
		return grid;
	}
	// Bands between consecutive rules. n rules => n-1 bands.
	const size_t ncols = rules.v_rules.size() - 1;
	const size_t nrows = rules.h_rules.size() - 1;
	if (ncols < 2 || nrows < 2) {
		return grid;
	}

	// h_rules are in poppler text_list space (top-down y, sorted ascending):
	// band 0 is the topmost row band.
	std::vector<std::vector<string>> bands(nrows, std::vector<string>(ncols));
	std::vector<std::vector<std::vector<PdfWord>>> band_words(nrows, std::vector<std::vector<PdfWord>>(ncols));

	auto col_of = [&](double x) -> int {
		for (size_t i = 0; i + 1 < rules.v_rules.size(); ++i) {
			if (x >= rules.v_rules[i] - 0.5 && x < rules.v_rules[i + 1] + 0.5) {
				return static_cast<int>(i);
			}
		}
		return -1;
	};
	auto row_of = [&](double y) -> int {
		for (size_t i = 0; i + 1 < rules.h_rules.size(); ++i) {
			if (y >= rules.h_rules[i] - 0.5 && y < rules.h_rules[i + 1] + 0.5) {
				return static_cast<int>(i);
			}
		}
		return -1;
	};

	for (const auto &w : page_words) {
		double my = 0.5 * (w.yMin + w.yMax);
		int r = row_of(my);
		if (r < 0)
			continue; // A title outside the ruled rows is not table content.
		// Decorative strokes can supply apparent column boundaries through a
		// paragraph. A real separator must not cut through a word's glyph box.
		for (size_t i = 1; i + 1 < rules.v_rules.size(); ++i) {
			if (w.xMin < rules.v_rules[i] - 1.0 && w.xMax > rules.v_rules[i] + 1.0) {
				return {};
			}
		}
		double mx = 0.5 * (w.xMin + w.xMax);
		int c = col_of(mx);
		if (c < 0) {
			continue;
		}
		band_words[static_cast<size_t>(r)][static_cast<size_t>(c)].push_back(w);
	}

	for (size_t r = 0; r < nrows; ++r) {
		for (size_t c = 0; c < ncols; ++c) {
			auto &ws = band_words[r][c];
			if (ws.empty()) {
				continue;
			}
			// reading order within cell: top-to-bottom, then left-to-right
			std::sort(ws.begin(), ws.end(), [](const PdfWord &a, const PdfWord &b) {
				if (std::fabs(a.yMin - b.yMin) > 1.0) {
					return a.yMin < b.yMin; // smaller y first (top-down)
				}
				return a.xMin < b.xMin;
			});
			string cell;
			for (auto &w : ws) {
				if (!cell.empty()) {
					cell.push_back(' ');
				}
				cell += w.text;
			}
			bands[r][c] = std::move(cell);
		}
	}

	// Emit top-to-bottom (band 0 = top)
	for (size_t ri = 0; ri < nrows; ++ri) {
		bool any = false;
		for (const auto &cell : bands[ri]) {
			if (!cell.empty()) {
				any = true;
				break;
			}
		}
		if (any) {
			grid.push_back(bands[ri]);
		}
	}
	return grid;
}

// Reconstruct one whitespace-region grid from already clustered provisional cells.
static std::vector<std::vector<string>> ReconstructWhitespaceGrid(const std::vector<std::vector<ProvCell>> &row_cells,
                                                                  double col_tol, bool allow_dense_continuation = false,
                                                                  bool force = false) {
	std::vector<std::vector<string>> grid;
	if (row_cells.empty()) {
		return grid;
	}

	std::vector<double> col_centers = DetectColumnsGlobal(row_cells, col_tol);
	if (col_centers.size() < 2) {
		return grid;
	}

	const size_t ncols = col_centers.size();
	std::vector<std::vector<ProvCell>> cell_grid;
	cell_grid.reserve(row_cells.size());
	for (const auto &source_cells : row_cells) {
		std::vector<ProvCell> cells = source_cells;
		std::vector<ProvCell> line(ncols);
		// Assign L→R so same-row cells never collide on one column when possible
		std::sort(cells.begin(), cells.end(), [](const ProvCell &a, const ProvCell &b) { return a.xMin < b.xMin; });
		std::vector<bool> used(ncols, false);
		for (auto &c : cells) {
			size_t best = 0;
			double best_score = 1e300;
			for (size_t k = 0; k < ncols; ++k) {
				if (used[k]) {
					continue;
				}
				// reuse AssignCellToColumn logic inline with used mask
				double mid = 0.5 * (c.xMin + c.xMax);
				double center = col_centers[k];
				double d = std::min({std::fabs(c.xMin - center), std::fabs(c.xMax - center), std::fabs(mid - center)});
				if (c.xMin - col_tol <= center && center <= c.xMax + col_tol) {
					d = std::min(d, 0.25 * std::fabs(mid - center));
				}
				if (d < best_score) {
					best_score = d;
					best = k;
				}
			}
			// If all columns used, fall back to absolute best including collisions
			if (used[best] || best_score > col_tol * 8) {
				best = AssignCellToColumn(c, col_centers, col_tol);
			}
			used[best] = true;
			if (!line[best].text.empty()) {
				line[best].text.push_back(' ');
				line[best].text += c.text;
				line[best].xMin = std::min(line[best].xMin, c.xMin);
				line[best].xMax = std::max(line[best].xMax, c.xMax);
				line[best].yMin = std::min(line[best].yMin, c.yMin);
				line[best].yMax = std::max(line[best].yMax, c.yMax);
				line[best].starts_with_bullet = line[best].starts_with_bullet || c.starts_with_bullet;
			} else {
				line[best] = c;
			}
		}
		cell_grid.push_back(std::move(line));
	}

	MergeContinuationCells(cell_grid, allow_dense_continuation);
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

std::vector<std::vector<string>> ReconstructPageGrid(std::vector<PdfWord> page_words, const RulingLines *rules,
                                                     bool allow_dense_continuation, bool force) {
	std::vector<std::vector<string>> grid;
	if (page_words.size() < 2) {
		return grid;
	}

	// --- lattice path ---
	if (rules && rules->Usable()) {
		grid = ReconstructLatticeGrid(page_words, *rules);
		// A horizontal rule defines a row boundary, including sparse rows.
		if (!PassesTabularGate(grid, nullptr, 0.0, /*lattice=*/true)) {
			grid.clear();
		}
		if (!grid.empty()) {
			return grid;
		}
		// fall through to whitespace if lattice produced nothing usable
	}

	// --- median line height / char width ---
	std::vector<double> heights;
	std::vector<double> widths;
	heights.reserve(page_words.size());
	for (const auto &w : page_words) {
		double h = w.yMax - w.yMin;
		if (h > 0) {
			heights.push_back(h);
		}
		double ww = w.xMax - w.xMin;
		size_t len = Utf8CodepointCount(w.text);
		if (ww > 0 && len > 0) {
			widths.push_back(ww / static_cast<double>(len));
		}
	}
	double med_h = Median(heights);
	if (med_h <= 0) {
		med_h = 10.0;
	}
	double char_w = Median(widths);
	if (char_w <= 0) {
		char_w = med_h * 0.5;
	}
	double row_tol = med_h * 0.5;
	double col_tol = char_w * 1.5;
	double cell_gap_tol = char_w * 1.8; // words closer than this share a cell

	// --- cluster into rows by yMin ---
	std::sort(page_words.begin(), page_words.end(), [](const PdfWord &a, const PdfWord &b) { return a.yMin < b.yMin; });

	std::vector<std::vector<PdfWord>> rows;
	{
		std::vector<PdfWord> cur;
		double row_anchor = page_words.front().yMin;
		for (auto &w : page_words) {
			if (cur.empty()) {
				cur.push_back(w);
				row_anchor = w.yMin;
			} else if (std::fabs(w.yMin - row_anchor) <= row_tol) {
				cur.push_back(w);
			} else {
				rows.push_back(cur);
				cur.clear();
				cur.push_back(w);
				row_anchor = w.yMin;
			}
		}
		if (!cur.empty()) {
			rows.push_back(cur);
		}
	}

	if (rows.size() < 2) {
		return grid;
	}

	// poppler-cpp text_list bboxes use a top-down y axis on the pages we see
	// (smaller yMin = higher on the page), so ascending yMin is reading order.

	// --- provisional cells per row ---
	std::vector<std::vector<ProvCell>> row_cells;
	row_cells.reserve(rows.size());
	for (size_t r = 0; r < rows.size(); ++r) {
		row_cells.push_back(GroupRowIntoCells(std::move(rows[r]), cell_gap_tol, r));
	}

	return ReconstructWhitespaceGrid(row_cells, col_tol, allow_dense_continuation, force);
}

static bool IsTabularRow(const std::vector<ProvCell> &row, double clear_gap_tol) {
	if (row.size() < 2) {
		return false;
	}
	double largest_gap = 0.0;
	for (size_t c = 1; c < row.size(); ++c) {
		largest_gap = std::max(largest_gap, row[c].xMin - row[c - 1].xMax);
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
			if (std::fabs(cell.xMin - table_cell.xMin) <= col_tol * 2.0) {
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

std::vector<std::vector<std::vector<string>>> ReconstructTableGrids(std::vector<PdfWord> page_words,
                                                                    const RulingLines *rules, bool force) {
	std::vector<std::vector<std::vector<string>>> grids;
	if (rules && rules->Usable()) {
		auto grid = ReconstructPageGrid(page_words, rules, false, force);
		if (!grid.empty()) {
			grids.push_back(std::move(grid));
			return grids;
		}
	}
	if (page_words.size() < 2) {
		return grids;
	}

	std::vector<double> heights;
	std::vector<double> widths;
	heights.reserve(page_words.size());
	widths.reserve(page_words.size());
	for (const auto &w : page_words) {
		double h = w.yMax - w.yMin;
		if (h > 0) {
			heights.push_back(h);
		}
		double ww = w.xMax - w.xMin;
		size_t len = Utf8CodepointCount(w.text);
		if (ww > 0 && len > 0) {
			widths.push_back(ww / static_cast<double>(len));
		}
	}
	double med_h = Median(heights);
	if (med_h <= 0) {
		med_h = 10.0;
	}
	double char_w = Median(widths);
	if (char_w <= 0) {
		char_w = med_h * 0.5;
	}
	double row_tol = med_h * 0.5;
	double col_tol = char_w * 1.5;
	double cell_gap_tol = char_w * 1.8;
	double clear_gap_tol = std::max(10.0, cell_gap_tol * 1.5);

	std::sort(page_words.begin(), page_words.end(), [](const PdfWord &a, const PdfWord &b) { return a.yMin < b.yMin; });
	std::vector<std::vector<PdfWord>> word_rows;
	std::vector<PdfWord> current;
	double row_anchor = page_words.front().yMin;
	for (auto &w : page_words) {
		if (current.empty()) {
			current.push_back(w);
			row_anchor = w.yMin;
		} else if (std::fabs(w.yMin - row_anchor) <= row_tol) {
			current.push_back(w);
		} else {
			word_rows.push_back(std::move(current));
			current.clear();
			current.push_back(w);
			row_anchor = w.yMin;
		}
	}
	if (!current.empty()) {
		word_rows.push_back(std::move(current));
	}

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
			std::vector<PdfWord> region_words;
			for (size_t r = start; r < end; ++r) {
				region_words.insert(region_words.end(), word_rows[r].begin(), word_rows[r].end());
			}
			auto grid = ReconstructPageGrid(std::move(region_words), nullptr, true, force);
			if (!grid.empty()) {
				grids.push_back(std::move(grid));
			}
		}
		start = end;
	}
	// A page whose whole layout is one table (a calendar month) has no prose to
	// separate it from, so region segmentation can miss it; keep the whole-page
	// reading as a floor so segmentation only ever adds tables.
	if (grids.empty()) {
		auto grid = ReconstructPageGrid(std::move(page_words), nullptr, false, force);
		if (!grid.empty()) {
			grids.push_back(std::move(grid));
		}
	}
	return grids;
}

} // namespace pdf
} // namespace duckdb
