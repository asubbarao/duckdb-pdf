// write_pdf: text to PDF with libharu.
#include "write_pdf.hpp"
#include "haru_document.hpp"
#include "pdf_input.hpp"
#include "pdf_output.hpp"
#include "registry.hpp"
#include "pdf_platform.hpp"

namespace duckdb {
namespace pdf {

//===--------------------------------------------------------------------===//
// write_pdf(content [, output_path]) — NATIVE in-process PDF author using libharu.
// Two overloads:
//   write_pdf(content) -> writes to temp .pdf (TempDir + UUID), returns path
//   write_pdf(content, output_path) -> writes to given path, returns it
// NULL (content or output_path) propagates to NULL result (via executor).
// Rendering: Letter (612x792), 0.75in=54pt margins, Helvetica 10pt in
// WinAnsiEncoding (text outside cp1252 raises InvalidInputException), \n-split +
// word-wrap + auto-paginate. Tabs expanded to 4 spaces. Empty content yields
// one blank (valid) page. On any libharu or I/O failure: IOException (no silent
// truncation).
//===--------------------------------------------------------------------===//

void RenderTextToPdf(const string &content, const string &output_path, const PdfWriteOptions &opts) {
	HaruDocument doc(opts);
	const double line_height = opts.font_size + 4.0; // 14pt leading at the default 10pt
	const FontWidths widths = HaruDocument::Widths(doc.Font("Helvetica"));
	const double max_width = doc.TextWidth() / opts.font_size;

	// Empty content still gives one (valid) page.
	HPDF_Page page = doc.NewPage();
	double y = doc.Top();
	std::istringstream lines(ExpandTabs(Utf8ToWinAnsi(content, "content")));
	string line;
	while (std::getline(lines, line)) {
		for (const auto &part : WrapLine(widths, line, max_width)) {
			if (y < doc.Bottom() + line_height * 0.5) {
				page = doc.NewPage();
				y = doc.Top();
			}
			CheckHaru(HPDF_Page_BeginText(page), "HPDF_Page_BeginText");
			CheckHaru(HPDF_Page_TextOut(page, doc.Left(), y, part.c_str()), "HPDF_Page_TextOut");
			CheckHaru(HPDF_Page_EndText(page), "HPDF_Page_EndText");
			y -= line_height;
		}
	}
	doc.Save(output_path);
}

static string WritePdfImpl(const string &content, const string &output_path) {
	AtomicPdfOutput staged(output_path);
	RenderTextToPdf(content, staged.TempPath());
	staged.Commit();
	return output_path;
}

static void WritePdfFun(DataChunk &args, ExpressionState &state, Vector &result) {
	UnaryExecutor::Execute<string_t, string_t>(args.data[0], result, args.size(), [&](string_t content) {
#ifdef _WIN32
		const char sep = '\\';
#else
		const char sep = '/';
#endif
		string unique = BaseUUID::ToString(UUID::GenerateRandomUUID());
		string tmp_path = TempDir() + sep + "write_pdf_" + unique + ".pdf";
		PdfCheckAccess(state.GetContext(), tmp_path);
		return StringVector::AddString(result, WritePdfImpl(content.GetString(), tmp_path));
	});
}

static void WritePdfOutFun(DataChunk &args, ExpressionState &state, Vector &result) {
	BinaryExecutor::Execute<string_t, string_t, string_t>(
	    args.data[0], args.data[1], result, args.size(), [&](string_t content, string_t outpath) {
		    PdfCheckAccess(state.GetContext(), outpath.GetString());
		    return StringVector::AddString(result, WritePdfImpl(content.GetString(), outpath.GetString()));
	    });
}

void RegisterWritePdf(PdfRegistry &registry) {
	ScalarFunctionSet write_pdf_set("write_pdf");
	write_pdf_set.AddFunction(ScalarFunction({LogicalType::VARCHAR}, LogicalType::VARCHAR, WritePdfFun));
	write_pdf_set.AddFunction(
	    ScalarFunction({LogicalType::VARCHAR, LogicalType::VARCHAR}, LogicalType::VARCHAR, WritePdfOutFun));
	registry.RegisterVolatile(write_pdf_set);
}

} // namespace pdf
} // namespace duckdb
