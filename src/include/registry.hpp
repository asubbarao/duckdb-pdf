// Registration: one public name per family of functions.
#pragma once

#include "pdf_common.hpp"

namespace duckdb {
namespace pdf {

// Bind a public family to its selected native implementation. Selection happens
// before planning, so the existing schema, projection and streaming callbacks
// remain in charge of execution; no hidden SQL functions or nested queries.
struct PdfTableFamilyInfo : public TableFunctionInfo {
	string name;
	string selector;
	string default_mode;
	vector<std::pair<string, TableFunction>> variants;
};

// The same reader with a list of paths or globs as its first argument.
TableFunction WithFileList(TableFunction function);

struct PdfTableFamily {
	shared_ptr<PdfTableFamilyInfo> info;
	PdfTableFamily(const char *name, const char *selector, const char *default_mode)
	    : info(make_shared_ptr<PdfTableFamilyInfo>()) {
		info->name = name;
		info->selector = selector;
		info->default_mode = default_mode;
	}
	void Add(const char *mode, TableFunction function) {
		info->variants.emplace_back(mode, std::move(function));
	}
	// For a variant that reads files: also takes a list of them.
	void AddReader(const char *mode, TableFunction function) {
		Add(mode, WithFileList(function));
		Add(mode, std::move(function));
	}
	TableFunction Function(const vector<LogicalType> &arguments) const;
};

// What the modules register themselves with. Documentation is attached here, and a
// function that belongs to a family is added to it instead of becoming a name of its own.
struct PdfRegistry {
	explicit PdfRegistry(ExtensionLoader &loader) : loader(loader) {
	}

	ExtensionLoader &loader;
	PdfTableFamily readers {"read_pdf", "grain", "page"};
	PdfTableFamily census {"pdf_info", "detail", "basic"};
	PdfTableFamily objects {"pdf_objects", "kind", ""};
	PdfTableFamily render {"pdf_render", "", "memory"};
	PdfTableFamily split {"pdf_split", "mode", "page"};

	void RegisterFunction(ScalarFunction function);
	void RegisterFunction(ScalarFunctionSet functions);
	void RegisterFunction(TableFunction function);
	// A function that reads files, which can be a list.
	void RegisterReader(TableFunction function);
	void RegisterFunction(TableFunctionSet functions);
	void RegisterFunction(CopyFunction function);
	// Scalar PDF writers have observable filesystem side effects. Volatile makes
	// DuckDB execute a call with constant arguments instead of folding it.
	void RegisterVolatile(ScalarFunction function);
	void RegisterVolatile(ScalarFunctionSet functions);
	// The families themselves, once every module has added its variants.
	void RegisterFamilies();
};

void RegisterReadPages(PdfRegistry &registry);
void RegisterReadByName(PdfRegistry &registry);
void RegisterReadWords(PdfRegistry &registry);
void RegisterReadLines(PdfRegistry &registry);
void RegisterReadElements(PdfRegistry &registry);
void RegisterReadChunks(PdfRegistry &registry);
void RegisterReadTables(PdfRegistry &registry);
void RegisterPdfInfo(PdfRegistry &registry);
void RegisterInspectDocument(PdfRegistry &registry);
void RegisterInspectObjects(PdfRegistry &registry);
void RegisterInspectRevisions(PdfRegistry &registry);
void RegisterSignatures(PdfRegistry &registry);
void RegisterCheckPdf(PdfRegistry &registry);
void RegisterRenderPages(PdfRegistry &registry);
void RegisterOcrImage(PdfRegistry &registry);
void RegisterToPdf(PdfRegistry &registry);
void RegisterWritePdf(PdfRegistry &registry);
void RegisterCopyPdf(PdfRegistry &registry);
void RegisterSplitPdf(PdfRegistry &registry);
void RegisterSearchableOcr(PdfRegistry &registry);
void RegisterRedact(PdfRegistry &registry);
void RegisterScalarFamilies(PdfRegistry &registry);

} // namespace pdf
} // namespace duckdb
