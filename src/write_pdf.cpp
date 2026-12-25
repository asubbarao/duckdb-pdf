// write_pdf: text to PDF.
#include "write_pdf.hpp"
#include "write_pdf_document.hpp"
#include "pdf_input.hpp"
#include "pdf_output.hpp"
#include "registry.hpp"
#include "pdf_platform.hpp"

namespace duckdb {
namespace pdf {

//===--------------------------------------------------------------------===//
// write_pdf(content [, output_path]) -> the path written. Without output_path the file goes to the temporary
// directory under a new name.
// Letter pages (612 x 792 points) with 54-point margins and 10-point Helvetica. Lines wrap at words, and pages break
// as needed. Empty content gives one blank page.
//===--------------------------------------------------------------------===//

void RenderTextToPdf(const string &content, const string &output_path, const PdfWriteOptions &opts) {
	WrittenDocument doc(opts);
	const double line_height = opts.font_size + 4.0;
	const double max_width = doc.TextWidth() / opts.font_size;

	doc.NewPage();
	double y = doc.Top();
	for (const auto &line :
	     pdf_text::WrapText(pdf_text::TextFont::Regular(), PrintableOrThrow(content, "content"), max_width)) {
		if (y < doc.Bottom() + line_height * 0.5) {
			doc.NewPage();
			y = doc.Top();
		}
		if (!line.empty()) {
			doc.Page().Text(doc.Left(), y, line, opts.font_size);
		}
		y -= line_height;
	}
	doc.Save(output_path);
}

static string WritePdfImpl(const string &content, const string &output_path) {
	PdfOpsCheckOutputFile("write_pdf", output_path);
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
