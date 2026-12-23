// pdf_text(format: 'markdown')
#include "export_markdown.hpp"
#include "pdf_input.hpp"
#include "pdf_layout.hpp"
#include "pdf_table_grid.hpp"
#include "read_elements.hpp"

namespace duckdb {
namespace pdf {

//===--------------------------------------------------------------------===//
// pdf_to_markdown(path) — layout-aware GitHub-flavoured Markdown using
// poppler's positioned word list + font info (no AI). Headings by relative
// size, tables via ReconstructPageGrid, bold via "Bold" in font, lists by
// prefix, paragraphs by vertical gap. Deterministic geometry only.
//===--------------------------------------------------------------------===//

struct MdWord {
	double xMin = 0.0;
	double yMin = 0.0;
	double xMax = 0.0;
	double yMax = 0.0;
	string text;
	string font_name;
	double font_size = 0.0;
	int rotation = 0;
};

string DocToMarkdown(ClientContext &context, const string &path) {
	std::lock_guard<std::recursive_mutex> poppler_guard(PopplerMutex());
	auto handle = LoadRenderDoc("pdf_to_markdown", path, context);
	auto &doc = handle.doc;
	int n = doc->pages();

	std::vector<std::vector<MdWord>> pages_words(n);
	std::vector<double> page_widths(n, 0.0);
	std::vector<double> page_heights(n, 0.0);
	std::vector<double> all_font_sizes;
	for (int p = 0; p < n; p++) {
		unique_ptr<poppler::page> page(doc->create_page(p));
		if (!page) {
			continue;
		}
		page_widths[p] = page->page_rect().width();
		page_heights[p] = page->page_rect().height();
		std::vector<MdWord> page_words;
		for (auto &b : MergeSpacelessBoxes(page->text_list(poppler::page::text_list_include_font))) {
			MdWord w;
			w.xMin = b.x0;
			w.yMin = b.y0;
			w.xMax = b.x1;
			w.yMax = b.y1;
			w.text = b.text;
			w.rotation = b.rotation;
			if (b.has_font) {
				w.font_name = b.font_name;
				w.font_size = b.font_size;
			} else {
				w.font_size = (b.y1 - b.y0 > 0 ? b.y1 - b.y0 : 10.0);
			}
			if (w.font_size > 0) {
				all_font_sizes.push_back(w.font_size);
			}
			page_words.push_back(std::move(w));
		}
		pages_words[p] = std::move(page_words);
	}

	// Phase 2: body = mode of sizes rounded to nearest 0.5pt; smallest on tie
	double body_size = 10.0;
	if (!all_font_sizes.empty()) {
		std::vector<double> rounded;
		rounded.reserve(all_font_sizes.size());
		for (double fs : all_font_sizes) {
			rounded.push_back(std::round(fs * 2.0) / 2.0);
		}
		std::sort(rounded.begin(), rounded.end());
		double cur = rounded[0];
		int cnt = 1;
		int best_cnt = 1;
		double best = cur;
		for (size_t k = 1; k < rounded.size(); ++k) {
			if (std::fabs(rounded[k] - cur) < 0.001) {
				++cnt;
			} else {
				if (cnt > best_cnt || (cnt == best_cnt && cur < best)) {
					best_cnt = cnt;
					best = cur;
				}
				cur = rounded[k];
				cnt = 1;
			}
		}
		if (cnt > best_cnt || (cnt == best_cnt && cur < best)) {
			best = cur;
		}
		body_size = best;
	}

	// Phase 3: distinct heading sizes (>=1.15*body), sorted descending
	std::vector<double> heading_sizes;
	for (double fs : all_font_sizes) {
		double r = std::round(fs * 2.0) / 2.0;
		if (r >= 1.15 * body_size) {
			bool has = false;
			for (double v : heading_sizes) {
				if (std::fabs(v - r) < 0.01) {
					has = true;
					break;
				}
			}
			if (!has) {
				heading_sizes.push_back(r);
			}
		}
	}
	std::sort(heading_sizes.begin(), heading_sizes.end());
	std::reverse(heading_sizes.begin(), heading_sizes.end());

	auto get_heading_level = [&](double fs) -> int {
		double r = std::round(fs * 2.0) / 2.0;
		for (size_t i = 0; i < heading_sizes.size(); ++i) {
			if (std::fabs(r - heading_sizes[i]) < 0.01) {
				return (int)std::min<size_t>(i + 1, 4);
			}
		}
		return 0;
	};

	auto join_plain = [](const std::vector<MdWord> &row) -> string {
		string s;
		for (size_t i = 0; i < row.size(); ++i) {
			if (i > 0)
				s += " ";
			s += row[i].text;
		}
		return s;
	};

	auto format_row = [](const std::vector<MdWord> &row) -> string {
		string s;
		size_t i = 0;
		size_t m = row.size();
		while (i < m) {
			bool is_bold = row[i].font_name.find("Bold") != string::npos;
			if (is_bold) {
				string bspan;
				size_t j = i;
				while (j < m && row[j].font_name.find("Bold") != string::npos) {
					if (!bspan.empty())
						bspan += " ";
					bspan += row[j].text;
					++j;
				}
				if (!s.empty())
					s += " ";
				s += "**" + bspan + "**";
				i = j;
			} else {
				if (!s.empty())
					s += " ";
				s += row[i].text;
				++i;
			}
		}
		return s;
	};

	auto escape_pipe = [](const string &s) -> string {
		string o;
		o.reserve(s.size() + 4);
		for (char c : s) {
			if (c == '|')
				o += "\\|";
			else
				o += c;
		}
		return o;
	};

	auto emit_grid_table = [&](const std::vector<std::vector<string>> &grid, string &out_ref) {
		if (grid.empty())
			return;
		out_ref += "|";
		for (const auto &c : grid[0]) {
			out_ref += escape_pipe(c) + "|";
		}
		out_ref += "\n|";
		for (size_t c = 0; c < grid[0].size(); ++c) {
			out_ref += "---|";
		}
		out_ref += "\n";
		for (size_t ri = 1; ri < grid.size(); ++ri) {
			out_ref += "|";
			for (const auto &c : grid[ri]) {
				out_ref += escape_pipe(c) + "|";
			}
			out_ref += "\n";
		}
		out_ref += "\n";
	};

	string out;
	for (int p = 0; p < n; p++) {
		if (p > 0)
			out += "\n\n";
		auto page_words = std::move(pages_words[p]);
		if (page_words.empty())
			continue;

		// Rows come from the shared layout engine, so markdown sees the same
		// lines — and the same column order — as read_pdf and read_pdf_lines.
		std::vector<LayoutWord> geom;
		geom.reserve(page_words.size());
		for (const auto &w : page_words) {
			LayoutWord g;
			g.x0 = w.xMin;
			g.y0 = w.yMin;
			g.x1 = w.xMax;
			g.y1 = w.yMax;
			g.font_size = w.font_size;
			g.rotation = w.rotation;
			g.text = w.text;
			geom.push_back(std::move(g));
		}
		std::vector<std::pair<double, double>> md_gutters;
		auto md_bands = LayoutColumnBands(geom, page_widths[p], page_heights[p], &md_gutters);
		auto md_lines = LayoutLineIds(geom, md_bands, md_gutters);
		int32_t md_line_count = 0;
		for (int32_t l : md_lines) {
			md_line_count = MaxValue<int32_t>(md_line_count, l);
		}
		std::vector<std::vector<MdWord>> rows(static_cast<size_t>(md_line_count));
		for (size_t i = 0; i < page_words.size(); i++) {
			if (md_lines[i] > 0) {
				rows[static_cast<size_t>(md_lines[i] - 1)].push_back(page_words[i]);
			}
		}
		double med_h = 0.0;
		{
			std::vector<double> heights;
			for (const auto &w : page_words) {
				if (w.yMax - w.yMin > 0) {
					heights.push_back(w.yMax - w.yMin);
				}
			}
			med_h = Median(std::move(heights));
			if (med_h <= 0) {
				med_h = 10.0;
			}
		}
		for (auto &r : rows) {
			std::sort(r.begin(), r.end(), [](const MdWord &a, const MdWord &b) {
				return LayoutReadingKey(a.rotation, a.xMin, a.yMin, a.xMax, a.yMax) <
				       LayoutReadingKey(b.rotation, b.xMin, b.yMin, b.xMax, b.yMax);
			});
		}

		// table detection + y-suppression zone(s)
		// Collect words only from blocks of *consecutive* rows that have large
		// internal x-gaps (column-like spacing >100pt). This lets ReconstructPageGrid
		// see a clean >=3-row multi-col block even on mixed pages (prose sentences
		// and title have gaps too but isolated or <3 rows after y cluster -> gate fails).
		struct MarkdownTableBlock {
			std::vector<PdfWord> words;
			std::vector<std::vector<string>> grid;
			bool emitted = false;
		};
		std::vector<MarkdownTableBlock> table_blocks;
		std::vector<MdWord> cur_b;
		double previous_bottom = 0.0;
		auto finish_block = [&]() {
			if (cur_b.empty())
				return;
			std::vector<PdfWord> test_pw;
			for (const auto &m : cur_b) {
				PdfWord pw;
				pw.xMin = m.xMin;
				pw.yMin = m.yMin;
				pw.xMax = m.xMax;
				pw.yMax = m.yMax;
				pw.text = m.text;
				test_pw.push_back(std::move(pw));
			}
			auto test_g = ReconstructPageGrid(test_pw);
			if (test_g.size() >= 3) {
				MarkdownTableBlock block;
				block.words = std::move(test_pw);
				block.grid = std::move(test_g);
				table_blocks.push_back(std::move(block));
			}
			cur_b.clear();
		};
		auto detect_tables = [&](const std::vector<std::vector<MdWord>> &candidate_rows) {
			for (const auto &r : candidate_rows) {
				bool is_cand = false;
				if (r.size() >= 2) {
					std::vector<double> xs;
					for (const auto &w : r)
						xs.push_back(w.xMin);
					std::sort(xs.begin(), xs.end());
					double mg = 0;
					for (size_t j = 1; j < xs.size(); ++j)
						mg = std::max(mg, xs[j] - xs[j - 1]);
					is_cand = mg > 100.0;
				}
				if (!is_cand) {
					finish_block();
					continue;
				}
				double row_top = r.front().yMin, row_bottom = r.front().yMax;
				for (const auto &w : r) {
					row_top = std::min(row_top, w.yMin);
					row_bottom = std::max(row_bottom, w.yMax);
				}
				if (!cur_b.empty() && (row_top - previous_bottom > 3.0 * med_h || row_top < previous_bottom - med_h))
					finish_block();
				cur_b.insert(cur_b.end(), r.begin(), r.end());
				previous_bottom = row_bottom;
			}
			finish_block();
		};
		detect_tables(rows);
		if (table_blocks.empty()) {
			// A page made entirely of tables can be mistaken for separate
			// newspaper columns. Retry with physical y-aligned rows.
			auto physical = page_words;
			std::sort(physical.begin(), physical.end(), [](const MdWord &a, const MdWord &b) {
				return a.yMin == b.yMin ? a.xMin < b.xMin : a.yMin < b.yMin;
			});
			std::vector<std::vector<MdWord>> physical_rows;
			double anchor = 0;
			for (const auto &word : physical) {
				if (physical_rows.empty() || std::fabs(word.yMin - anchor) > med_h * 0.5) {
					physical_rows.emplace_back();
					anchor = word.yMin;
				}
				physical_rows.back().push_back(word);
			}
			detect_tables(physical_rows);
		}

		// Suppress only words actually consumed by the detected table. A
		// y-only band would discard unrelated prose in a neighboring column.
		string para_buf;
		double prev_ymax = -1e9;
		for (const auto &original_row : rows) {
			std::vector<MdWord> row;
			for (const auto &word : original_row) {
				bool in_table = false;
				for (auto &block : table_blocks) {
					for (const auto &table_word : block.words) {
						if (word.xMin == table_word.xMin && word.yMin == table_word.yMin &&
						    word.xMax == table_word.xMax && word.yMax == table_word.yMax &&
						    word.text == table_word.text) {
							in_table = true;
							if (!block.emitted) {
								if (!para_buf.empty()) {
									out += para_buf + "\n\n";
									para_buf.clear();
								}
								emit_grid_table(block.grid, out);
								block.emitted = true;
								prev_ymax = -1e9;
							}
							break;
						}
					}
					if (in_table)
						break;
				}
				if (!in_table)
					row.push_back(word);
			}
			if (row.empty())
				continue;
			double rymin = 1e9, rymax = -1e9;
			for (const auto &w : row) {
				rymin = std::min(rymin, w.yMin);
				rymax = std::max(rymax, w.yMax);
			}

			std::vector<double> fsr;
			for (const auto &w : row) {
				if (w.font_size > 0)
					fsr.push_back(w.font_size);
			}
			double mfs = Median(fsr);
			if (mfs <= 0)
				mfs = 10.0;

			string formatted = format_row(row);
			string plain = join_plain(row);

			int hl = 0;
			if (mfs >= 1.15 * body_size) {
				hl = get_heading_level(mfs);
			}
			bool is_h = hl > 0;

			bool is_l = ElemIsListMarkerLine(plain);
			if (is_l) {
				formatted = ElemMarkdownListLine(plain);
			}

			if (is_h) {
				if (!para_buf.empty()) {
					out += para_buf + "\n\n";
					para_buf.clear();
				}
				string htext = join_plain(row);
				out += string(hl, '#') + " " + htext + "\n\n";
				prev_ymax = -1e9;
				continue;
			}
			if (is_l) {
				if (!para_buf.empty()) {
					out += para_buf + "\n\n";
					para_buf.clear();
				}
				out += formatted + "\n";
				prev_ymax = -1e9;
				continue;
			}

			// body paragraph accumulation
			double gap = (prev_ymax > -1e8) ? (rymin - prev_ymax) : 99999.0;
			bool same_p = !para_buf.empty() && (gap < 1.5 * med_h);
			if (!same_p && !para_buf.empty()) {
				out += para_buf + "\n\n";
				para_buf.clear();
			}
			if (!para_buf.empty())
				para_buf += " ";
			para_buf += formatted;
			prev_ymax = rymax;
		}
		if (!para_buf.empty()) {
			out += para_buf + "\n";
		}
	}
	return out;
}

} // namespace pdf
} // namespace duckdb
