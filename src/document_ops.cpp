// pdf_merge, pdf_pages, pdf_stamp and pdf_rewrite, on qpdf.
#include "document_ops.hpp"
#include "pdf_input.hpp"
#include "pdf_output.hpp"
#include "registry.hpp"

namespace duckdb {
namespace pdf {

//===--------------------------------------------------------------------===//
// Document-level operations via qpdf: pdf_merge / pdf_split / pdf_rotate
//
// These are FILE-level structural transforms (like the write path): inputs
// and outputs are local filesystem paths, kept exactly as given — no
// normalization, no VFS. Overwrite semantics match COPY TO (existing output
// is replaced); a missing output DIRECTORY is an error, never created.
//
// Locking: every whole qpdf operation runs under one dedicated global lock
// (QpdfMutex, inside qpdf_ops.cpp). This is deliberately NOT PopplerMutex:
// qpdf and poppler share no state, so the two libraries may run concurrently
// with each other, just not with themselves.
//===--------------------------------------------------------------------===//

static string PdfMergeImpl(const vector<string> &inputs, const string &output) {
	if (inputs.empty()) {
		throw InvalidInputException("pdf_merge: input list is empty");
	}
	for (auto &in_path : inputs) {
		PdfOpsCheckInputExists("pdf_merge", in_path);
		// Same contract as pdf_rotate / PdfOpsCheckInOut: qpdf pulls source
		// objects lazily during write, and overwriting an input destroys it.
		if (PdfSameFile(in_path, output)) {
			throw InvalidInputException("pdf_merge: output path must differ from input path '%s'", output);
		}
	}
	PdfOpsCheckOutputDir("pdf_merge", PdfOpsParentDir(output));
	try {
		AtomicPdfOutput staged(output);
		pdf_qpdf::Merge(inputs, staged.TempPath());
		staged.Commit();
	} catch (const std::exception &e) {
		throw InvalidInputException("pdf_merge: %s", string(e.what()));
	}
	return output;
}

static void PdfMergeFun(DataChunk &args, ExpressionState &state, Vector &result) {
	for (idx_t row = 0; row < args.size(); ++row) {
		auto inputs = args.GetValue(0, row), output = args.GetValue(1, row);
		if (inputs.IsNull() || output.IsNull())
			continue;
		PdfCheckAccess(state.GetContext(), StringValue::Get(output));
		for (const auto &item : ListValue::GetChildren(inputs))
			if (!item.IsNull())
				PdfCheckAccess(state.GetContext(), StringValue::Get(item));
	}
	// Value-based row loop: this is a file operation executed a handful of
	// times per query, not a hot path — clarity over vectorized throughput.
	result.SetVectorType(VectorType::FLAT_VECTOR);
	for (idx_t row = 0; row < args.size(); row++) {
		Value list_val = args.GetValue(0, row);
		Value out_val = args.GetValue(1, row);
		if (list_val.IsNull() || out_val.IsNull()) {
			FlatVector::SetNull(result, row, true);
			continue;
		}
		vector<string> inputs;
		for (auto &child : ListValue::GetChildren(list_val)) {
			if (child.IsNull()) {
				throw InvalidInputException("pdf_merge: input list contains a NULL path");
			}
			inputs.push_back(StringValue::Get(child));
		}
		result.SetValue(row, Value(PdfMergeImpl(inputs, StringValue::Get(out_val))));
	}
}

string PdfRotateImpl(const string &input, const string &output, int32_t degrees, const string &pages_spec) {
	if (degrees % 90 != 0) {
		throw InvalidInputException("pdf_rotate: degrees must be a multiple of 90 (got %d)", degrees);
	}
	PdfOpsCheckInputExists("pdf_rotate", input);
	PdfOpsCheckOutputDir("pdf_rotate", PdfOpsParentDir(output));
	if (PdfSameFile(input, output)) {
		// qpdf reads the source lazily during write; writing over it would corrupt.
		throw InvalidInputException("pdf_rotate: output path must differ from input path '%s'", input);
	}
	try {
		// 'all' short-circuits here; anything else is qpdf's own CLI range
		// grammar, parsed inside pdf_qpdf::Rotate (throws with a descriptive
		// message on malformed / out-of-range specs).
		bool all_pages = StringUtil::Lower(pages_spec) == "all";
		AtomicPdfOutput staged(output);
		pdf_qpdf::Rotate(input, staged.TempPath(), degrees, all_pages, pages_spec);
		staged.Commit();
	} catch (const std::exception &e) {
		throw InvalidInputException("pdf_rotate: %s", string(e.what()));
	}
	return output;
}

string PdfCompressImpl(const string &input, const string &output) {
	return PdfStagedOperation("pdf_compress", input, output,
	                          [&](const string &path) { pdf_qpdf::Compress(input, path); });
}

string PdfEncryptImpl(const string &input, const string &output, const string &user_password,
                      const string &owner_password) {
	const string &owner = owner_password.empty() ? user_password : owner_password;
	return PdfStagedOperation("pdf_encrypt", input, output,
	                          [&](const string &path) { pdf_qpdf::Encrypt(input, path, user_password, owner); });
}

string PdfDecryptImpl(const string &input, const string &output, const string &password) {
	return PdfStagedOperation("pdf_decrypt", input, output,
	                          [&](const string &path) { pdf_qpdf::Decrypt(input, path, password); });
}

string PdfPagesImpl(const string &input, const string &output, const string &ranges) {
	return PdfStagedOperation("pdf_pages", input, output,
	                          [&](const string &path) { pdf_qpdf::Pages(input, path, ranges); });
}

string PdfWatermarkImpl(const string &input, const string &output, const string &text, double opacity) {
	PdfOpsCheckInOut("pdf_watermark", input, output);
	if (!(opacity > 0.0 && opacity <= 1.0)) {
		throw InvalidInputException("pdf_watermark: opacity must be in (0, 1] (got %f)", opacity);
	}
	try {
		AtomicPdfOutput staged(output);
		pdf_qpdf::Watermark(input, staged.TempPath(), text, opacity);
		staged.Commit();
	} catch (const std::exception &e) {
		throw InvalidInputException("pdf_watermark: %s", string(e.what()));
	}
	return output;
}

string PdfBatesImpl(const string &input, const string &output, const string &prefix, int64_t start_number) {
	return PdfStagedOperation("pdf_bates", input, output, [&](const string &path) {
		pdf_qpdf::Bates(input, path, prefix, static_cast<long long>(start_number), nullptr);
	});
}

void RegisterDocumentOps(PdfRegistry &registry) {
	// document-level qpdf operations
	registry.RegisterVolatile(ScalarFunction("pdf_merge",
	                                         {LogicalType::LIST(LogicalType::VARCHAR), LogicalType::VARCHAR},
	                                         LogicalType::VARCHAR, PdfMergeFun));
}

} // namespace pdf
} // namespace duckdb
