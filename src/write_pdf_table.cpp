// COPY ... TO (FORMAT pdf, LAYOUT 'table'): query rows as a ruled table.
#include "write_pdf_table.hpp"
#include "winansi.hpp"

#include "duckdb/common/vector_operations/vector_operations.hpp"

namespace duckdb {
namespace pdf {

// In ems.
static constexpr double PADDING_X = 0.4;
static constexpr double PADDING_Y = 0.25;
static constexpr double LINE_HEIGHT = 1.2;
static constexpr double ASCENT = 0.9;
// A word longer than this may break when the page is too narrow, so that one URL does not shrink the whole table.
static constexpr double LONGEST_KEPT_WORD = 8.0;
// Absorbs rounding when text is exactly as wide as its column.
static constexpr double ROUNDING = 1e-6;
// The smallest font size (in points) that a crowded table shrinks to.
static constexpr double SMALLEST_FONT = 5.0;

PdfTableWriter::PdfTableWriter(ClientContext &context, const PdfWriteOptions &opts_p, const vector<string> &names,
                               const vector<LogicalType> &types)
    : context(context), opts(opts_p), doc(opts_p), font(doc.Font("Helvetica")), header_font(doc.Font("Helvetica-Bold")),
      body_widths(HaruDocument::Widths(font)), header_widths(HaruDocument::Widths(header_font)),
      rows(context, vector<LogicalType>(types.size(), LogicalType::BLOB)), font_size(opts_p.font_size) {
	doc.Compress();
	for (idx_t c = 0; c < names.size(); c++) {
		Column column;
		column.title = ExpandTabs(Utf8ToWinAnsi(names[c], "column name"));
		column.right_aligned = types[c].IsNumeric();
		Measure(column, column.title, header_widths);
		columns.push_back(std::move(column));
	}
}

void PdfTableWriter::Measure(Column &column, const string &text, const FontWidths &widths) {
	// Only the title of a numeric column may break: a number split over two lines reads as two numbers.
	const bool breakable = !column.right_aligned || &widths == &header_widths;
	double line = 0, word = 0, widest_word = 0;
	for (char ch : text) {
		if (ch == '\n') {
			column.natural = MaxValue(column.natural, line);
			line = word = 0;
			continue;
		}
		const double advance = widths.advance[static_cast<uint8_t>(ch)];
		line += advance;
		word = ch == ' ' ? 0 : word + advance;
		widest_word = MaxValue(widest_word, word);
	}
	column.natural = MaxValue(column.natural, line);
	column.narrowest = MaxValue(column.narrowest, breakable ? MinValue(widest_word, LONGEST_KEPT_WORD) : widest_word);
}

void PdfTableWriter::Append(DataChunk &input) {
	DataChunk text, encoded;
	text.Initialize(context, vector<LogicalType>(columns.size(), LogicalType::VARCHAR));
	encoded.Initialize(context, rows.Types());
	for (idx_t c = 0; c < columns.size(); c++) {
		VectorOperations::Cast(context, input.data[c], text.data[c], input.size());
		text.data[c].Flatten(input.size());
		auto values = FlatVector::GetData<string_t>(text.data[c]);
		auto target = FlatVector::GetDataMutable<string_t>(encoded.data[c]);
		for (idx_t r = 0; r < input.size(); r++) {
			if (FlatVector::IsNull(text.data[c], r)) {
				target[r] = string_t(); // an empty cell, as in the text layout and in CSV
				continue;
			}
			string cell;
			auto error = pdf_winansi::Utf8ToWinAnsi(values[r].GetString(), "", cell);
			if (!error.empty()) {
				throw InvalidInputException("write_pdf: column \"%s\" row %llu%s", columns[c].title, row_count + r + 1,
				                            error);
			}
			cell = ExpandTabs(cell);
			cell.erase(std::remove(cell.begin(), cell.end(), '\r'), cell.end());
			Measure(columns[c], cell, body_widths);
			target[r] = StringVector::AddStringOrBlob(encoded.data[c], cell);
		}
	}
	encoded.SetCardinality(input.size());
	rows.Append(encoded);
	row_count += input.size();
}

// Columns keep their natural width when the table fits. Otherwise the wide ones share what the narrow ones leave,
// and the font shrinks only when even whole words do not fit.
void PdfTableWriter::ChooseWidths() {
	double narrowest = 0, natural = 0, widest = 0;
	for (auto &column : columns) {
		narrowest += column.narrowest + 2 * PADDING_X;
		natural += column.natural + 2 * PADDING_X;
		widest = MaxValue(widest, column.natural);
	}
	const double page_width = doc.TextWidth();
	font_size = MinValue(opts.font_size, page_width / narrowest);
	const double smallest = MinValue(opts.font_size, SMALLEST_FONT);
	if (font_size < smallest) {
		throw InvalidInputException(
		    "write_pdf: a table of %llu columns needs %.0f points of width at font size %g, but the page has %.0f; "
		    "select fewer columns, or use orientation 'landscape' or a smaller margin.",
		    columns.size(), std::ceil(narrowest * smallest), smallest, std::floor(page_width));
	}
	const double available = page_width / font_size;
	// The widest any column may be: halve the interval until the table just fits.
	double limit = widest;
	if (natural > available) {
		double low = 0, high = widest;
		for (int i = 0; i < 50; i++) {
			limit = (low + high) / 2;
			double total = 0;
			for (auto &column : columns) {
				total += MaxValue(column.narrowest, MinValue(column.natural, limit)) + 2 * PADDING_X;
			}
			(total > available ? high : low) = limit;
		}
		limit = low;
	}
	double x = doc.Left();
	for (auto &column : columns) {
		column.width = MaxValue(column.narrowest, MinValue(column.natural, limit));
		column.text_left = x + PADDING_X * font_size;
		column.text_right = column.text_left + column.width * font_size;
		x = column.text_right + PADDING_X * font_size;
	}
}

PdfTableWriter::RowLines PdfTableWriter::Wrap(const vector<string> &cells, const FontWidths &widths) const {
	RowLines result(cells.size());
	for (idx_t c = 0; c < cells.size(); c++) {
		const double width = columns[c].width + ROUNDING;
		std::istringstream lines(cells[c]);
		string line;
		while (std::getline(lines, line)) {
			// A line that fits keeps its spaces.
			if (widths.Of(line) <= width) {
				result[c].push_back(std::move(line));
				continue;
			}
			for (auto &part : WrapLine(widths, line, width)) {
				result[c].push_back(std::move(part));
			}
		}
	}
	return result;
}

static idx_t LineCount(const vector<std::vector<string>> &row) {
	idx_t count = 1; // an empty row is still a row
	for (auto &cell : row) {
		count = MaxValue<idx_t>(count, cell.size());
	}
	return count;
}

double PdfTableWriter::RowHeight(idx_t line_count) const {
	return (static_cast<double>(line_count) * LINE_HEIGHT + 2 * PADDING_Y) * font_size;
}

void PdfTableWriter::DrawLines(const RowLines &row, const FontWidths &widths, idx_t first, idx_t count) {
	for (idx_t c = 0; c < columns.size(); c++) {
		auto &column = columns[c];
		for (idx_t l = first; l < MinValue<idx_t>(first + count, row[c].size()); l++) {
			auto &text = row[c][l];
			if (text.empty()) {
				continue;
			}
			const double x = column.right_aligned ? column.text_right - widths.Of(text) * font_size : column.text_left;
			const double baseline = y - (PADDING_Y + ASCENT + static_cast<double>(l - first) * LINE_HEIGHT) * font_size;
			CheckHaru(HPDF_Page_TextOut(page, x, baseline, text.c_str()), "HPDF_Page_TextOut");
		}
	}
	y -= RowHeight(count);
	rules.push_back(y);
}

void PdfTableWriter::StartPage() {
	page = doc.NewPage();
	y = doc.Top();
	rules = {y};
	CheckHaru(HPDF_Page_SetGrayFill(page, 0.93), "HPDF_Page_SetGrayFill");
	const double left = columns.front().text_left - PADDING_X * font_size;
	const double right = columns.back().text_right + PADDING_X * font_size;
	const double height = RowHeight(header_height);
	CheckHaru(HPDF_Page_Rectangle(page, left, y - height, right - left, height), "HPDF_Page_Rectangle");
	CheckHaru(HPDF_Page_Fill(page), "HPDF_Page_Fill");
	CheckHaru(HPDF_Page_SetGrayFill(page, 0), "HPDF_Page_SetGrayFill");
	CheckHaru(HPDF_Page_BeginText(page), "HPDF_Page_BeginText");
	CheckHaru(HPDF_Page_SetFontAndSize(page, header_font, font_size), "HPDF_Page_SetFontAndSize");
	DrawLines(header, header_widths, 0, header_height);
	CheckHaru(HPDF_Page_SetFontAndSize(page, font, font_size), "HPDF_Page_SetFontAndSize");
}

void PdfTableWriter::FinishPage() {
	CheckHaru(HPDF_Page_EndText(page), "HPDF_Page_EndText");
	CheckHaru(HPDF_Page_SetLineWidth(page, 0.5), "HPDF_Page_SetLineWidth");
	CheckHaru(HPDF_Page_SetGrayStroke(page, 0.7), "HPDF_Page_SetGrayStroke");
	auto line = [&](double x0, double y0, double x1, double y1) {
		CheckHaru(HPDF_Page_MoveTo(page, x0, y0), "HPDF_Page_MoveTo");
		CheckHaru(HPDF_Page_LineTo(page, x1, y1), "HPDF_Page_LineTo");
	};
	const double padding = PADDING_X * font_size;
	const double left = columns.front().text_left - padding;
	for (auto rule : rules) {
		line(left, rule, columns.back().text_right + padding, rule);
	}
	line(left, rules.front(), left, rules.back());
	for (auto &column : columns) {
		line(column.text_right + padding, rules.front(), column.text_right + padding, rules.back());
	}
	CheckHaru(HPDF_Page_Stroke(page), "HPDF_Page_Stroke");
}

// Moves a row to the next page when it does not fit, and splits it only when it is taller than a whole page.
void PdfTableWriter::DrawRow(const RowLines &row, const FontWidths &widths) {
	const double page_room = doc.Top() - RowHeight(header_height) - doc.Bottom();
	idx_t first = 0;
	idx_t left = LineCount(row);
	while (left > 0) {
		const double room = y - doc.Bottom();
		if (RowHeight(left) <= room + ROUNDING) {
			DrawLines(row, widths, first, left);
			return;
		}
		if (RowHeight(left) > page_room && RowHeight(1) <= room) {
			auto fitting = static_cast<idx_t>((room / font_size - 2 * PADDING_Y) / LINE_HEIGHT);
			fitting = MaxValue<idx_t>(1, MinValue(fitting, left));
			DrawLines(row, widths, first, fitting);
			first += fitting;
			left -= fitting;
			if (left == 0) {
				return;
			}
		}
		FinishPage();
		StartPage();
	}
}

void PdfTableWriter::Save(const string &output_path) {
	ChooseWidths();
	vector<string> cells;
	for (auto &column : columns) {
		cells.push_back(column.title);
	}
	header = Wrap(cells, header_widths);
	header_height = LineCount(header);
	if (RowHeight(header_height) + RowHeight(1) > doc.Top() - doc.Bottom()) {
		throw InvalidInputException("write_pdf: the column names take %llu lines, which leaves no room for rows on "
		                            "the page; shorten them or use a smaller font_size or margin.",
		                            header_height);
	}
	StartPage();
	for (auto &chunk : rows.Chunks()) {
		context.InterruptCheck();
		for (idx_t r = 0; r < chunk.size(); r++) {
			for (idx_t c = 0; c < columns.size(); c++) {
				cells[c] = FlatVector::GetData<string_t>(chunk.data[c])[r].GetString();
			}
			DrawRow(Wrap(cells, body_widths), body_widths);
		}
	}
	FinishPage();
	doc.Save(output_path);
}

} // namespace pdf
} // namespace duckdb
