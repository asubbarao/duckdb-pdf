// COPY ... TO (FORMAT pdf, LAYOUT 'table'): query rows as a ruled table.
#include "write_pdf_table.hpp"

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
    : context(context), opts(opts_p), doc(opts_p), body_font(pdf_text::TextFont::Regular()),
      header_font(pdf_text::TextFont::Bold()), rows(context, vector<LogicalType>(types.size(), LogicalType::VARCHAR)),
      font_size(opts_p.font_size) {
	for (idx_t c = 0; c < names.size(); c++) {
		Column column;
		column.title = PrintableOrThrow(names[c], "column name");
		column.right_aligned = types[c].IsNumeric();
		Measure(column, column.title, header_font);
		columns.push_back(std::move(column));
	}
}

void PdfTableWriter::Measure(Column &column, const string &text, const pdf_text::LetterWidths &widths) {
	// Only the title of a numeric column may break: a number split over two lines reads as two numbers.
	const bool breakable = !column.right_aligned || &widths == &header_font;
	double line = 0, word = 0, widest_word = 0;
	uint32_t letter;
	for (size_t pos = 0; pos < text.size() && pdf_text::NextLetter(text, pos, letter);) {
		if (letter == '\n') {
			column.natural = MaxValue(column.natural, line);
			line = word = 0;
			continue;
		}
		const double advance = widths.Width(letter);
		line += advance;
		word = letter == ' ' ? 0 : word + advance;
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
			auto error = pdf_text::PrintableText(values[r].GetString(), "", cell);
			if (!error.empty()) {
				throw InvalidInputException("write_pdf: column \"%s\" row %llu%s", columns[c].title, row_count + r + 1,
				                            error);
			}
			Measure(columns[c], cell, body_font);
			target[r] = StringVector::AddString(encoded.data[c], cell);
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

PdfTableWriter::RowLines PdfTableWriter::Wrap(const vector<string> &cells, const pdf_text::LetterWidths &widths) const {
	RowLines result(cells.size());
	for (idx_t c = 0; c < cells.size(); c++) {
		result[c] = pdf_text::WrapText(widths, cells[c], columns[c].width + ROUNDING);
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

void PdfTableWriter::DrawLines(const RowLines &row, const pdf_text::LetterWidths &widths, idx_t first, idx_t count) {
	for (idx_t c = 0; c < columns.size(); c++) {
		auto &column = columns[c];
		for (idx_t l = first; l < MinValue<idx_t>(first + count, row[c].size()); l++) {
			auto &text = row[c][l];
			if (text.empty()) {
				continue;
			}
			const double x = column.right_aligned ? column.text_right - widths.Of(text) * font_size : column.text_left;
			const double baseline = y - (PADDING_Y + ASCENT + static_cast<double>(l - first) * LINE_HEIGHT) * font_size;
			doc.Page().Text(x, baseline, text, font_size, &widths == &header_font);
		}
	}
	y -= RowHeight(count);
	rules.push_back(y);
}

void PdfTableWriter::StartPage() {
	doc.NewPage();
	y = doc.Top();
	rules = {y};
	const double left = columns.front().text_left - PADDING_X * font_size;
	const double right = columns.back().text_right + PADDING_X * font_size;
	const double height = RowHeight(header_height);
	doc.Page().FillRectangle(left, y - height, right - left, height, 0.93);
	DrawLines(header, header_font, 0, header_height);
}

void PdfTableWriter::FinishPage() {
	const double padding = PADDING_X * font_size;
	const double left = columns.front().text_left - padding;
	const double right = columns.back().text_right + padding;
	for (auto rule : rules) {
		doc.Page().Line(left, rule, right, rule);
	}
	doc.Page().Line(left, rules.front(), left, rules.back());
	for (auto &column : columns) {
		const double x = column.text_right + padding;
		doc.Page().Line(x, rules.front(), x, rules.back());
	}
	doc.Page().StrokeLines(0.5, 0.7);
}

// Moves a row to the next page when it does not fit, and splits it only when it is taller than a whole page.
void PdfTableWriter::DrawRow(const RowLines &row, const pdf_text::LetterWidths &widths) {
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
	header = Wrap(cells, header_font);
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
			DrawRow(Wrap(cells, body_font), body_font);
		}
	}
	FinishPage();
	doc.Save(output_path);
}

} // namespace pdf
} // namespace duckdb
