// Getting a PDF into memory: access checks, file lists, bytes and opened documents.
#include "pdf_input.hpp"

namespace duckdb {
namespace pdf {

void PdfCheckAccess(ClientContext &context, const string &path, FileType type) {
	ClientContextFileOpener opener(context);
	if (!DBConfig::GetConfig(context).CanAccessFile(path, type, &opener)) {
		throw PermissionException("PDF operation cannot access path '%s' under the current external access policy",
		                          path);
	}
}

void PdfCheckProcessAccess(ClientContext &context) {
	if (!Settings::Get<EnableExternalAccessSetting>(DBConfig::GetConfig(context)))
		throw PermissionException("PDF process and plugin execution requires enable_external_access");
}

void PdfCheckPairArgs(ClientContext &context, DataChunk &args) {
	for (idx_t row = 0; row < args.size(); ++row) {
		auto input = args.GetValue(0, row), output = args.GetValue(1, row);
		if (!input.IsNull() && !output.IsNull()) {
			PdfCheckAccess(context, StringValue::Get(input));
			PdfCheckAccess(context, StringValue::Get(output));
		}
	}
}

std::pair<double, double> PageDisplayDimensions(poppler::page &page) {
	auto rect = page.page_rect();
	auto orientation = page.orientation();
	if (orientation == poppler::page::landscape || orientation == poppler::page::seascape)
		return {rect.height(), rect.width()};
	return {rect.width(), rect.height()};
}

static void AddMatchingFiles(ClientContext &context, const string &pattern, vector<string> &files) {
	auto &fs = FileSystem::GetFileSystem(context);
	auto globbed = fs.GlobFiles(pattern, FileGlobOptions::ALLOW_EMPTY);
	if (globbed.empty()) {
		files.push_back(pattern);
	} else {
		for (auto &f : globbed) {
			files.push_back(f.path);
		}
	}
}

vector<string> ResolveFiles(ClientContext &context, const TableFunctionBindInput &input) {
	vector<string> files;
	const auto &argument = input.inputs[0];
	if (argument.type().id() != LogicalTypeId::LIST) {
		AddMatchingFiles(context, StringValue::Get(argument), files);
		return files;
	}
	const auto function = input.table_function.GetName().GetIdentifierName();
	for (auto &pattern : ListValue::GetChildren(argument)) {
		if (pattern.IsNull()) {
			throw InvalidInputException("%s: input list contains a NULL path", function);
		}
		AddMatchingFiles(context, StringValue::Get(pattern), files);
	}
	if (files.empty()) {
		throw InvalidInputException("%s: input list is empty", function);
	}
	return files;
}

void CheckNoNullArguments(const TableFunctionBindInput &input) {
	const auto function = input.table_function.GetName().GetIdentifierName();
	for (idx_t i = 0; i < input.inputs.size(); i++) {
		if (input.inputs[i].IsNull()) {
			throw BinderException("%s: argument %d must not be NULL", function, static_cast<int32_t>(i + 1));
		}
	}
	for (auto &option : input.named_parameters) {
		if (option.second.IsNull()) {
			throw BinderException("%s: option '%s' must not be NULL", function, option.first.GetIdentifierName());
		}
	}
}

void ReadPdfHandleBytes(ClientContext &context, FileHandle &handle, const string &path, int64_t size, string &out) {
	auto &fs = FileSystem::GetFileSystem(context);
	if (size < 0) {
		throw IOException("could not determine the size of '%s'", path);
	}
	out.resize(size);
	// loop until fully read — fs.Read may return a short count (P0-4)
	int64_t total = 0;
	while (total < size) {
		context.BlockingInterruptCheck();
		int64_t n = fs.Read(handle, &out[total], MinValue<int64_t>(size - total, 1024 * 1024));
		if (n <= 0) {
			break;
		}
		total += n;
	}
	if (total != size) {
		throw IOException("short read on '%s' (%lld of %lld bytes)", path, (long long)total, (long long)size);
	}
}

static void ReadPdfFileBytes(ClientContext &context, const string &path, string &out) {
	auto &fs = FileSystem::GetFileSystem(context);
	auto handle = fs.OpenFile(path, FileFlags::FILE_FLAGS_READ);
	ReadPdfHandleBytes(context, *handle, path, fs.GetFileSize(*handle), out);
}

thread_local const PdfNativeInput *native_pdf_input = nullptr;

const string &BorrowAllBytes(ClientContext &context, const string &path, string &storage) {
	if (native_pdf_input && native_pdf_input->context == &context && native_pdf_input->path == path) {
		if (native_pdf_input->error) {
			std::rethrow_exception(native_pdf_input->error);
		}
		return native_pdf_input->bytes;
	}
	// Scalar compatibility calls use the same filesystem directly.
	ReadPdfFileBytes(context, path, storage);
	return storage;
}

void ReadAllBytes(ClientContext &context, const string &path, string &out) {
	auto &bytes = BorrowAllBytes(context, path, out);
	if (&bytes != &out) {
		out = bytes;
	}
}

void ReadPdfInput(ClientContext &context, const char *fn, const string &path, string &bytes) {
	auto &fs = FileSystem::GetFileSystem(context);
	const bool ready_input =
	    native_pdf_input && native_pdf_input->context == &context && native_pdf_input->path == path;
	if (ready_input ? !native_pdf_input->file_exists : !fs.FileExists(path)) {
		throw InvalidInputException("%s: input file '%s' does not exist", fn, path);
	}
	ReadAllBytes(context, path, bytes);
}

[[noreturn]] static void ThrowUnreadable(const string &function, const string &path) {
	throw IOException("%s: could not open '%s' (corrupt or not a PDF)", function, path);
}

[[noreturn]] static void ThrowEncrypted(const string &function, const string &path) {
	throw IOException("%s: '%s' is encrypted; supply the correct password with the password option", function, path);
}

[[noreturn]] static void ThrowNoPages(const string &function, const string &path) {
	throw IOException("%s: '%s' has no readable pages (empty or unreadable document)", function, path);
}

void ThrowPdfError(const string &function, const string &path, const std::exception &error) {
	if (auto *document = dynamic_cast<const pdf_qpdf::DocumentError *>(&error)) {
		const string name = document->path.empty() ? path : string(document->path);
		switch (document->reason) {
		case pdf_qpdf::DocumentError::Reason::WRONG_PASSWORD:
			ThrowEncrypted(function, name);
		case pdf_qpdf::DocumentError::Reason::NO_PAGES:
			ThrowNoPages(function, name);
		case pdf_qpdf::DocumentError::Reason::UNREADABLE:
			ThrowUnreadable(function, name);
		}
	}
	ErrorData data(error);
	if (data.Type() != ExceptionType::INVALID) {
		data.Throw();
	}
	throw InvalidInputException("%s: %s", function, string(error.what()));
}

PdfDocument LoadDoc(const string &function, const string &bytes, const string &password, const string &path) {
	std::lock_guard<std::recursive_mutex> poppler_guard(PopplerMutex());
	// poppler's load_from_raw_data takes an int length; guard against silent
	// truncation (and the corresponding garbage read) for >2 GiB inputs.
	if (bytes.size() > (size_t)NumericLimits<int>::Maximum()) {
		throw IOException("%s: '%s' is too large (%lld bytes; max ~2 GiB)", function, path, (long long)bytes.size());
	}
	auto doc = unique_ptr<poppler::document>(
	    poppler::document::load_from_raw_data(bytes.data(), (int)bytes.size(), password, password));
	if (!doc) {
		ThrowUnreadable(function, path);
	}
	if (doc->is_locked()) {
		ThrowEncrypted(function, path);
	}
	if (doc->pages() <= 0) {
		ThrowNoPages(function, path);
	}
	// First successful document open initializes poppler's globalParams. Register
	// bundled base-14 substitute fonts so subsequent rasterization does not depend
	// on system fontconfig (community/vcpkg binaries ship without it).
	PreparePopplerForRendering();
	return PdfDocument(std::move(doc), bytes, password);
}

} // namespace pdf
} // namespace duckdb
