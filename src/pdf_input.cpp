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

vector<string> ResolveFiles(ClientContext &context, const string &pattern) {
	auto &fs = FileSystem::GetFileSystem(context);
	auto globbed = fs.GlobFiles(pattern, FileGlobOptions::ALLOW_EMPTY);
	vector<string> files;
	if (globbed.empty()) {
		files.push_back(pattern);
	} else {
		for (auto &f : globbed) {
			files.push_back(f.path);
		}
	}
	return files;
}

void ReadPdfHandleBytes(ClientContext &context, FileHandle &handle, const string &path, int64_t size, string &out) {
	auto &fs = FileSystem::GetFileSystem(context);
	if (size < 0) {
		throw IOException("read_pdf: unknown file size for '%s'", path);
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
		throw IOException("read_pdf: short read on '%s' (%lld of %lld bytes)", path, (long long)total, (long long)size);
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

PdfDocument LoadDoc(const string &bytes, const string &password, const string &path) {
	std::lock_guard<std::recursive_mutex> poppler_guard(PopplerMutex());
	// poppler's load_from_raw_data takes an int length; guard against silent
	// truncation (and the corresponding garbage read) for >2 GiB inputs.
	if (bytes.size() > (size_t)NumericLimits<int>::Maximum()) {
		throw IOException("read_pdf: '%s' is too large (%lld bytes; max ~2 GiB)", path, (long long)bytes.size());
	}
	auto doc = unique_ptr<poppler::document>(
	    poppler::document::load_from_raw_data(bytes.data(), (int)bytes.size(), password, password));
	if (!doc) {
		throw IOException("read_pdf: could not open '%s' (corrupt or not a PDF)", path);
	}
	if (doc->is_locked()) {
		throw IOException("read_pdf: '%s' is encrypted; supply the correct password via password := '...'", path);
	}
	if (doc->pages() <= 0) {
		throw IOException("read_pdf: '%s' has no readable pages (empty or unreadable document)", path);
	}
	// First successful document open initializes poppler's globalParams. Register
	// bundled base-14 substitute fonts so subsequent rasterization does not depend
	// on system fontconfig (community/vcpkg binaries ship without it).
	PreparePopplerForRendering();
	return PdfDocument(std::move(doc), bytes, password);
}

PdfDocHandle LoadRenderDoc(const string &fn, const string &path, ClientContext &ctx) {
	std::lock_guard<std::recursive_mutex> poppler_guard(PopplerMutex());
	auto owned_bytes = make_uniq<string>();
	auto &bytes = *owned_bytes;
	try {
		ReadAllBytes(ctx, path, bytes);
		if (bytes.size() > (size_t)NumericLimits<int>::Maximum()) {
			throw InvalidInputException("%s: '%s' is too large (%lld bytes; max ~2 GiB)", fn, path,
			                            (long long)bytes.size());
		}
		auto doc = unique_ptr<poppler::document>(
		    poppler::document::load_from_raw_data(bytes.data(), (int)bytes.size(), "", ""));
		if (!doc) {
			throw InvalidInputException("%s: could not open '%s' (missing, corrupt, or not a PDF)", fn, path);
		}
		if (doc->is_locked() || doc->is_encrypted()) {
			throw InvalidInputException("%s: '%s' is encrypted (use read_pdf with password := '...')", fn, path);
		}
		if (doc->pages() <= 0) {
			throw InvalidInputException("%s: '%s' has no readable pages", fn, path);
		}
		PreparePopplerForRendering();
		PdfDocument document(std::move(doc), bytes, "");
		return PdfDocHandle {std::move(owned_bytes), std::move(document)};
	} catch (const InvalidInputException &) {
		throw;
	} catch (const std::exception &) {
		throw InvalidInputException("%s: could not open '%s' (missing, corrupt, or not a PDF)", fn, path);
	}
}

} // namespace pdf
} // namespace duckdb
