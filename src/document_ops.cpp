// pdf_merge, pdf_pages, pdf_stamp and pdf_rewrite, on qpdf.
#include "document_ops.hpp"
#include "pdf_input.hpp"
#include "pdf_output.hpp"

namespace duckdb {
namespace pdf {

//===--------------------------------------------------------------------===//
// Document-level operations via qpdf: pdf_merge / pdf_split / pdf_pages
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

string PdfMergeImpl(const vector<string> &inputs, const string &output, const string &password) {
	if (inputs.empty()) {
		throw InvalidInputException("pdf_merge: input list is empty");
	}
	for (auto &in_path : inputs) {
		PdfOpsCheckInputExists("pdf_merge", in_path);
		// Same contract as pdf_pages / PdfOpsCheckInOut: qpdf pulls source
		// objects lazily during write, and overwriting an input destroys it.
		if (PdfSameFile(in_path, output)) {
			throw InvalidInputException("pdf_merge: output path must differ from input path '%s'", output);
		}
	}
	PdfOpsCheckOutputDir("pdf_merge", PdfOpsParentDir(output));
	try {
		AtomicPdfOutput staged(output);
		pdf_qpdf::Merge(inputs, staged.TempPath(), password);
		staged.Commit();
	} catch (const std::exception &e) {
		ThrowPdfError("pdf_merge", output, e);
	}
	return output;
}

string PdfRotateImpl(const string &input, const string &output, int32_t degrees, const string &pages_spec,
                     const string &password) {
	if (degrees % 90 != 0) {
		throw InvalidInputException("pdf_pages: rotate must be a multiple of 90 (got %d)", degrees);
	}
	PdfOpsCheckInputExists("pdf_pages", input);
	PdfOpsCheckOutputDir("pdf_pages", PdfOpsParentDir(output));
	if (PdfSameFile(input, output)) {
		// qpdf reads the source lazily during write; writing over it would corrupt.
		throw InvalidInputException("pdf_pages: output path must differ from input path '%s'", input);
	}
	try {
		// 'all' short-circuits here; anything else is qpdf's own CLI range
		// grammar, parsed inside pdf_qpdf::Rotate (throws with a descriptive
		// message on malformed / out-of-range specs).
		bool all_pages = StringUtil::Lower(pages_spec) == "all";
		AtomicPdfOutput staged(output);
		pdf_qpdf::Rotate(input, staged.TempPath(), degrees, all_pages, pages_spec, password);
		staged.Commit();
	} catch (const std::exception &e) {
		ThrowPdfError("pdf_pages", input, e);
	}
	return output;
}

string PdfCompressImpl(const string &input, const string &output, const string &password) {
	return PdfStagedOperation("pdf_rewrite", input, output,
	                          [&](const string &path) { pdf_qpdf::Compress(input, path, password); });
}

string PdfEncryptImpl(const string &input, const string &output, const string &user_password,
                      const string &owner_password) {
	const string &owner = owner_password.empty() ? user_password : owner_password;
	return PdfStagedOperation("pdf_rewrite", input, output,
	                          [&](const string &path) { pdf_qpdf::Encrypt(input, path, user_password, owner); });
}

string PdfDecryptImpl(const string &input, const string &output, const string &password) {
	return PdfStagedOperation("pdf_rewrite", input, output,
	                          [&](const string &path) { pdf_qpdf::Decrypt(input, path, password); });
}

string PdfPagesImpl(const string &input, const string &output, const string &ranges, const string &password) {
	return PdfStagedOperation("pdf_pages", input, output,
	                          [&](const string &path) { pdf_qpdf::Pages(input, path, ranges, password); });
}

string PdfWatermarkImpl(const string &input, const string &output, const string &text, double opacity,
                        const string &password) {
	PdfOpsCheckInOut("pdf_stamp", input, output);
	if (!(opacity > 0.0 && opacity <= 1.0)) {
		throw InvalidInputException("pdf_stamp: opacity must be in (0, 1] (got %f)", opacity);
	}
	try {
		AtomicPdfOutput staged(output);
		pdf_qpdf::Watermark(input, staged.TempPath(), text, opacity, password);
		staged.Commit();
	} catch (const std::exception &e) {
		ThrowPdfError("pdf_stamp", input, e);
	}
	return output;
}

string PdfBatesImpl(const string &input, const string &output, const string &prefix, int64_t start_number,
                    const string &password) {
	return PdfStagedOperation("pdf_stamp", input, output, [&](const string &path) {
		pdf_qpdf::Bates(input, path, prefix, static_cast<long long>(start_number), password);
	});
}

} // namespace pdf
} // namespace duckdb
