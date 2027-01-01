// write_pdf: text or pictures to PDF.
#include "write_pdf.hpp"
#include "write_pdf_document.hpp"
#include "picture_pdf.hpp"
#include "pdf_input.hpp"
#include "pdf_output.hpp"
#include "registry.hpp"
#include "pdf_platform.hpp"

#include <fstream>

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

static string TemporaryPdf() {
#ifdef _WIN32
	const char sep = '\\';
#else
	const char sep = '/';
#endif
	return TempDir() + sep + "write_pdf_" + BaseUUID::ToString(UUID::GenerateRandomUUID()) + ".pdf";
}

static void WritePdfFun(DataChunk &args, ExpressionState &state, Vector &result) {
	UnaryExecutor::Execute<string_t, string_t>(args.data[0], result, args.size(), [&](string_t content) {
		const string tmp_path = TemporaryPdf();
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

// write_pdf(picture or list of pictures [, output_path]): a page for each picture.
static void WritePicturesFun(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &context = state.GetContext();
	result.SetVectorType(VectorType::FLAT_VECTOR);
	for (idx_t row = 0; row < args.size(); row++) {
		context.BlockingInterruptCheck();
		const auto content = args.GetValue(0, row);
		if (content.IsNull() || (args.ColumnCount() > 1 && args.GetValue(1, row).IsNull())) {
			FlatVector::SetNull(result, row, true);
			continue;
		}
		std::vector<std::string> pictures;
		if (content.type().id() == LogicalTypeId::LIST) {
			for (auto &picture : ListValue::GetChildren(content)) {
				if (picture.IsNull()) {
					throw InvalidInputException("write_pdf: the list of pictures contains NULL");
				}
				pictures.push_back(StringValue::Get(picture));
			}
		} else {
			pictures.push_back(StringValue::Get(content));
		}
		if (pictures.empty()) {
			throw InvalidInputException("write_pdf: the list of pictures is empty");
		}
		const string path = args.ColumnCount() > 1 ? StringValue::Get(args.GetValue(1, row)) : TemporaryPdf();
		PdfCheckAccess(context, path);
		PdfOpsCheckOutputFile("write_pdf", path);
		AtomicPdfOutput staged(path);
		try {
			// Leptonica writes small mistakes between the objects of a file, which qpdf mends.
			const auto pdf = pdf_qpdf::RepairedBytes(pdf_ocr::PicturesToPdf(pictures), "");
			std::ofstream file(staged.TempPath(), std::ios::binary);
			file.write(pdf.data(), static_cast<std::streamsize>(pdf.size()));
			file.close();
			if (!file) {
				throw std::runtime_error("could not write '" + path + "'");
			}
		} catch (const std::runtime_error &e) {
			throw IOException("write_pdf: %s", string(e.what()));
		}
		staged.Commit();
		result.SetValue(row, Value(path));
	}
}

void RegisterWritePdf(PdfRegistry &registry) {
	ScalarFunctionSet write_pdf_set("write_pdf");
	write_pdf_set.AddFunction(ScalarFunction({LogicalType::VARCHAR}, LogicalType::VARCHAR, WritePdfFun));
	write_pdf_set.AddFunction(
	    ScalarFunction({LogicalType::VARCHAR, LogicalType::VARCHAR}, LogicalType::VARCHAR, WritePdfOutFun));
	for (auto &pictures : {LogicalType(LogicalType::BLOB), LogicalType::LIST(LogicalType::BLOB)}) {
		write_pdf_set.AddFunction(ScalarFunction({pictures}, LogicalType::VARCHAR, WritePicturesFun));
		write_pdf_set.AddFunction(
		    ScalarFunction({pictures, LogicalType::VARCHAR}, LogicalType::VARCHAR, WritePicturesFun));
	}
	registry.RegisterVolatile(write_pdf_set);
}

} // namespace pdf
} // namespace duckdb
