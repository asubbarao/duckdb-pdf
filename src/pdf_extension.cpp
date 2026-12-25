#define DUCKDB_EXTENSION_MAIN

#include "pdf_extension.hpp"

#include "base14_fonts.hpp"
#include "qpdf_ops.hpp"
#include "registry.hpp"

namespace duckdb {

static void LoadInternal(ExtensionLoader &loader) {
	loader.SetDescription("PDF text, layout, OCR, inspection, rendering and document operations.");
	HandlePopplerMessages();
	pdf_qpdf::DiscardQpdfMessages();
	pdf_qpdf::LimitQpdf();
	pdf::PdfRegistry registry(loader);
	pdf::RegisterReadPages(registry);
	pdf::RegisterReadByName(registry);
	pdf::RegisterReadWords(registry);
	pdf::RegisterReadLines(registry);
	pdf::RegisterReadElements(registry);
	pdf::RegisterReadChunks(registry);
	pdf::RegisterReadTables(registry);
	pdf::RegisterPdfInfo(registry);
	pdf::RegisterInspectDocument(registry);
	pdf::RegisterInspectObjects(registry);
	pdf::RegisterInspectRevisions(registry);
	pdf::RegisterSignatures(registry);
	pdf::RegisterCheckPdf(registry);
	pdf::RegisterRenderPages(registry);
	pdf::RegisterOcrImage(registry);
	pdf::RegisterToPdf(registry);
	pdf::RegisterWritePdf(registry);
	pdf::RegisterCopyPdf(registry);
	pdf::RegisterSplitPdf(registry);
	pdf::RegisterSearchableOcr(registry);
	pdf::RegisterRedact(registry);
	pdf::RegisterScalarFamilies(registry);
	registry.RegisterFamilies();
}

void PdfExtension::Load(ExtensionLoader &loader) {
	LoadInternal(loader);
}

std::string PdfExtension::Name() {
	return "pdf";
}

std::string PdfExtension::Version() const {
#ifdef EXT_VERSION_PDF
	return EXT_VERSION_PDF;
#else
	return "";
#endif
}

} // namespace duckdb

extern "C" {

DUCKDB_CPP_EXTENSION_ENTRY(pdf, loader) {
	duckdb::LoadInternal(loader);
}
}
