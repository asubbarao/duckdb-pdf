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

// Adds the files that a path or glob names. Under ignore_errors a name without a file stays
// in the list and is skipped with the other files that cannot be read.
static void AddMatchingFiles(ClientContext &context, const string &function, const string &pattern, bool ignore_errors,
                             vector<string> &files) {
	if (pattern.empty()) {
		throw IOException("%s: the path is an empty string", function);
	}
	auto &fs = FileSystem::GetFileSystem(context);
	auto globbed = fs.GlobFiles(pattern, FileGlobOptions::ALLOW_EMPTY);
	// A directory lists its files in any order; sorted, a glob gives the same rows each time.
	std::sort(globbed.begin(), globbed.end());
	for (auto &f : globbed) {
		files.push_back(f.path);
	}
	if (!globbed.empty()) {
		return;
	}
	// The name of a file can look like a glob: 'report[1].pdf'.
	if (ignore_errors || fs.FileExists(pattern)) {
		files.push_back(pattern);
		return;
	}
	if (fs.DirectoryExists(pattern)) {
		throw IOException("%s: '%s' is a directory; to read the files in it, use '%s'", function, pattern,
		                  fs.JoinPath(pattern, "*.pdf"));
	}
	if (FileSystem::HasGlob(pattern)) {
		throw IOException("%s: no files match '%s'", function, pattern);
	}
	throw IOException("%s: file '%s' does not exist", function, pattern);
}

vector<string> ResolveFiles(ClientContext &context, const TableFunctionBindInput &input) {
	vector<string> files;
	const auto &argument = input.inputs[0];
	const auto function = input.table_function.GetName().GetIdentifierName();
	const bool ignore_errors = IgnoresErrors(input);
	if (argument.type().id() != LogicalTypeId::LIST) {
		AddMatchingFiles(context, function, StringValue::Get(argument), ignore_errors, files);
		return files;
	}
	for (auto &pattern : ListValue::GetChildren(argument)) {
		if (pattern.IsNull()) {
			throw InvalidInputException("%s: input list contains a NULL path", function);
		}
		AddMatchingFiles(context, function, StringValue::Get(pattern), ignore_errors, files);
	}
	// A script that works through what is left ends with an empty list; ignore_errors makes that no rows.
	if (files.empty() && !ignore_errors) {
		throw InvalidInputException("%s: input list is empty", function);
	}
	return files;
}

bool IgnoresErrors(const TableFunctionBindInput &input) {
	auto option = input.named_parameters.find(Identifier("ignore_errors"));
	return option != input.named_parameters.end() && BooleanValue::Get(option->second);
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

static void ReadPdfFileBytes(ClientContext &context, const string &path, string &out, MemoryReservation *memory) {
	auto &fs = FileSystem::GetFileSystem(context);
	auto handle = fs.OpenFile(path, FileFlags::FILE_FLAGS_READ);
	const auto size = fs.GetFileSize(*handle);
	if (memory && size > 0) {
		memory->Reserve(context, static_cast<idx_t>(size));
	}
	ReadPdfHandleBytes(context, *handle, path, size, out);
}

thread_local const PdfNativeInput *native_pdf_input = nullptr;

// Null when no native reader holds the file.
static const string *NativeBytes(ClientContext &context, const string &path) {
	if (!native_pdf_input || native_pdf_input->context != &context || native_pdf_input->path != path) {
		return nullptr;
	}
	if (native_pdf_input->error) {
		std::rethrow_exception(native_pdf_input->error);
	}
	return &native_pdf_input->bytes;
}

const string &BorrowAllBytes(ClientContext &context, const string &path, string &storage) {
	auto *native = NativeBytes(context, path);
	if (!native) {
		ReadPdfFileBytes(context, path, storage, nullptr);
	}
	return native ? *native : storage;
}

const string &BorrowAllBytes(ClientContext &context, const string &path, FileBytes &storage) {
	auto *native = NativeBytes(context, path);
	if (!native) {
		ReadPdfFileBytes(context, path, storage.bytes, &storage.memory);
	}
	return native ? *native : storage.bytes;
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
		case pdf_qpdf::DocumentError::Reason::TOO_LARGE:
		case pdf_qpdf::DocumentError::Reason::IMAGE_TOO_LARGE:
		case pdf_qpdf::DocumentError::Reason::TOO_DEEP:
			throw InvalidInputException("%s: cannot process '%s': %s", function, name, string(error.what()));
		}
	}
	if (dynamic_cast<const std::bad_alloc *>(&error)) {
		throw OutOfMemoryException("%s: '%s' needs more memory than there is", function, path);
	}
	ErrorData data(error);
	if (data.Type() == ExceptionType::OUT_OF_MEMORY) {
		throw OutOfMemoryException("%s: '%s' needs more memory: %s", function, path, data.RawMessage());
	}
	if (data.Type() != ExceptionType::INVALID) {
		data.Throw();
	}
	throw InvalidInputException("%s: %s", function, string(error.what()));
}

static unique_ptr<poppler::document> OpenDocument(const string &bytes, const string &password) {
	return unique_ptr<poppler::document>(
	    poppler::document::load_from_raw_data(bytes.data(), static_cast<int>(bytes.size()), password, password));
}

// The document as qpdf reads it, which rebuilds some tables of objects that Poppler gives up on. NULL when it cannot.
static unique_ptr<string> RepairForPoppler(const string &bytes, const string &password) {
	try {
		auto repaired = make_uniq<string>(pdf_qpdf::RepairedBytes(bytes, password));
		return repaired->size() > static_cast<size_t>(NumericLimits<int>::Maximum()) ? nullptr : std::move(repaired);
	} catch (const std::exception &) {
		pdf_interrupt::Check();
		return nullptr;
	}
}

PdfDocument LoadDoc(const string &function, const string &bytes, const string &password, const string &path) {
	PopplerDocGuard poppler_guard;
	// poppler's load_from_raw_data takes an int length; guard against silent
	// truncation (and the corresponding garbage read) for >2 GiB inputs.
	if (bytes.size() > (size_t)NumericLimits<int>::Maximum()) {
		throw IOException("%s: '%s' is too large (%lld bytes; max ~2 GiB)", function, path, (long long)bytes.size());
	}
	auto doc = OpenDocument(bytes, password);
	unique_ptr<string> repaired;
	if (!doc || (!doc->is_locked() && doc->pages() <= 0)) {
		repaired = RepairForPoppler(bytes, password);
		if (repaired) {
			doc = OpenDocument(*repaired, password);
		}
	}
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
	PdfDocument result(std::move(doc), repaired ? *repaired : bytes, password);
	result.KeepBytes(std::move(repaired));
	return result;
}

} // namespace pdf
} // namespace duckdb
