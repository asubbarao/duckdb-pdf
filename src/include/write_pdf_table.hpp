// COPY ... TO (FORMAT pdf, LAYOUT 'table'): query rows as a ruled table.
#pragma once

#include "haru_document.hpp"
#include "duckdb/common/types/column/column_data_collection.hpp"

namespace duckdb {
namespace pdf {

// Column widths follow the content, so nothing can be drawn before the last row is known. Rows wait in a
// buffer-managed collection, which spills to disk, and only the finished pages are held in memory.
class PdfTableWriter {
public:
	PdfTableWriter(ClientContext &context, const PdfWriteOptions &opts, const vector<string> &names,
	               const vector<LogicalType> &types);

	void Append(DataChunk &rows);
	void Save(const string &output_path);

private:
	// All widths are in ems, so that the font can shrink without measuring again.
	struct Column {
		string title;          // WinAnsi
		bool right_aligned;    // numbers
		double natural = 0;    // the widest line, unwrapped
		double narrowest = 0;  // below this, words (or numbers) would break
		double width = 0;      // chosen, without padding
		double text_left = 0;  // in points
		double text_right = 0; // in points
	};
	using RowLines = vector<std::vector<string>>;

	void Measure(Column &column, const string &text, const FontWidths &widths);
	void ChooseWidths();
	RowLines Wrap(const vector<string> &cells, const FontWidths &widths) const;
	double RowHeight(idx_t line_count) const;
	void StartPage();
	void FinishPage();
	void DrawRow(const RowLines &row, const FontWidths &widths);
	void DrawLines(const RowLines &row, const FontWidths &widths, idx_t first, idx_t count);

	ClientContext &context;
	PdfWriteOptions opts;
	HaruDocument doc;
	HPDF_Font font;
	HPDF_Font header_font;
	FontWidths body_widths;
	FontWidths header_widths;
	vector<Column> columns;
	ColumnDataCollection rows;
	idx_t row_count = 0;

	double font_size;
	RowLines header;
	idx_t header_height = 0; // in lines
	HPDF_Page page = nullptr;
	double y = 0;
	vector<double> rules; // y of every horizontal line on the page
};

} // namespace pdf
} // namespace duckdb
