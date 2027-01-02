// The qpdf sources' shared ways to open and write a document, and the operations that keep a document whole: rotate,
// compress, add text layers, encrypt, decrypt, repair. No duckdb or poppler headers here; see qpdf_ops.hpp.
//
// Threads: qpdf may be used on several threads as long as each has its own QPDF object. Every function opens its own,
// so none of them takes a lock.
#include "qpdf_ops.hpp"
#include "pdf_interrupt.hpp"
#include "qpdf_guard.hpp"
#include "qpdf_internal.hpp"
#include "qpdf_text.hpp"

#include <qpdf/Buffer.hh>
#include <qpdf/BufferInputSource.hh>
#include <qpdf/ClosedFileInputSource.hh>
#include <qpdf/Constants.h>
#include <qpdf/FileInputSource.hh>
#include <qpdf/Pl_Buffer.hh>
#include <qpdf/Pl_Flate.hh>
#include <qpdf/QPDF.hh>
#include <qpdf/QPDFExc.hh>
#include <qpdf/QPDFLogger.hh>
#include <qpdf/QPDFObjectHandle.hh>
#include <qpdf/QPDFPageDocumentHelper.hh>
#include <qpdf/QPDFPageObjectHelper.hh>
#include <qpdf/QPDFWriter.hh>
#include <qpdf/QUtil.hh>

#ifdef _MSC_VER
#include <intrin.h>
#endif

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <vector>

namespace pdf_qpdf {

static DocumentError OpenError(const QPDFExc &e, const std::string &path) {
	const bool is_locked = e.getErrorCode() == qpdf_e_password;
	return DocumentError(is_locked ? DocumentError::Reason::WRONG_PASSWORD : DocumentError::Reason::UNREADABLE, path);
}

void DiscardQpdfMessages() {
	auto logger = QPDFLogger::defaultLogger();
	logger->setInfo(logger->discard());
	logger->setWarn(logger->discard());
	logger->setError(logger->discard());
}

// How far the stack has grown, for the difference of two calls.
static uintptr_t StackPosition() {
#ifdef _MSC_VER
	return reinterpret_cast<uintptr_t>(_AddressOfReturnAddress());
#else
	return reinterpret_cast<uintptr_t>(__builtin_frame_address(0));
#endif
}

// A source that stops being read when the query is cancelled. qpdf reads objects when it needs them, so that ends any
// long step. It also stops qpdf from exhausting the stack while it opens a document: for a damaged one it walks the
// page tree by recursion then, before CheckPageTree can look at it.
template <class SOURCE>
class GuardedSource : public SOURCE {
public:
	using SOURCE::SOURCE;
	size_t read(char *buffer, size_t length) override {
		pdf_interrupt::Check();
		if (stack_start != 0) {
			const auto position = StackPosition();
			const auto used = position < stack_start ? stack_start - position : position - stack_start;
			if (used > MAX_STACK) {
				is_too_deep = true;
				throw DocumentError(DocumentError::Reason::TOO_DEEP, this->getName());
			}
		}
		return SOURCE::read(buffer, length);
	}

	uintptr_t stack_start = 0; // while the document is opened
	bool is_too_deep = false;

private:
	static constexpr uintptr_t MAX_STACK = 256 * 1024;
};

// `path` is empty for a document in memory.
template <class SOURCE>
static void OpenQpdfSource(QPDF &doc, const std::shared_ptr<GuardedSource<SOURCE>> &source, const std::string &path,
                           const std::string &password) {
	source->stack_start = StackPosition();
	try {
		doc.processInputSource(source, password.empty() ? nullptr : password.c_str());
	} catch (const QPDFExc &e) {
		if (!source->is_too_deep) {
			throw OpenError(e, path);
		}
	}
	source->stack_start = 0;
	if (source->is_too_deep) {
		// qpdf may have taken it for damage and gone on.
		throw DocumentError(DocumentError::Reason::TOO_DEEP, path);
	}
	CheckPageTree(doc, path);
	// Without /Size in the trailer qpdf reads a file but writes none either, and a reader takes the copy for damaged.
	// It fills in the right number when it writes.
	if (!doc.getTrailer().hasKey("/Size")) {
		doc.getTrailer().replaceKey("/Size",
		                            QPDFObjectHandle::newInteger(static_cast<long long>(doc.getObjectCount()) + 1));
	}
}

// Every read-only entry point opens from a byte buffer rather than a path, so
// the caller reads the file through DuckDB's filesystem and an https:// or
// s3:// document is as readable as a local one. Writers still take paths: qpdf streams the source lazily into
// the output file it owns.
void OpenQpdfBytes(QPDF &doc, const std::string &pdf_bytes, const std::string &password) {
	auto *data = reinterpret_cast<unsigned char *>(const_cast<char *>(pdf_bytes.data())); // only read
	auto source = std::make_shared<GuardedSource<BufferInputSource>>(
	    "document", new Buffer(data, pdf_bytes.size()), true /* owns the Buffer, which does not own data */);
	OpenQpdfSource(doc, source, "", password);
}

void OpenQpdfFile(QPDF &doc, const std::string &path, const std::string &password) {
	OpenQpdfSource(doc, std::make_shared<GuardedSource<FileInputSource>>(path.c_str()), path, password);
}

void OpenQpdfFileOnDemand(QPDF &doc, const std::string &path, const std::string &password) {
	auto file = std::make_shared<GuardedSource<ClosedFileInputSource>>(path.c_str());
	file->stayOpen(true);
	OpenQpdfSource(doc, file, path, password);
	file->stayOpen(false);
}

std::vector<QPDFPageObjectHelper> PagesOf(QPDF &doc, const std::string &path) {
	auto pages = QPDFPageDocumentHelper(doc).getAllPages();
	if (pages.empty()) {
		throw DocumentError(DocumentError::Reason::NO_PAGES, path);
	}
	return pages;
}

std::vector<QPDFObjectHandle> ArrayItems(QPDFObjectHandle array) {
	return array.isArray() ? array.getArrayAsVector() : std::vector<QPDFObjectHandle>();
}

std::vector<QPDFObjectHandle> Items(QPDFObjectHandle value) {
	return value.isArray() || value.isNull() ? ArrayItems(value) : std::vector<QPDFObjectHandle> {value};
}

QPDFObjectHandle NewDeflatedStream(QPDF &doc, const std::string &data) {
	Pl_Buffer compressed("compressed data");
	Pl_Flate deflate("deflate", &compressed, Pl_Flate::a_deflate);
	deflate.writeString(data);
	deflate.finish();
	auto stream = doc.newStream();
	stream.replaceStreamData(compressed.getString(), QPDFObjectHandle::newName("/FlateDecode"),
	                         QPDFObjectHandle::newNull());
	return stream;
}

std::vector<int> PageRange(const std::string &range, int page_count) {
	std::vector<int> numbers;
	std::string reason = "it selects no page";
	try {
		numbers = QUtil::parse_numrange(range.c_str(), page_count);
	} catch (const std::runtime_error &e) {
		// "error at * in numeric range 1-3,*7: number 7 out of range"
		reason = e.what();
		const auto start = reason.rfind(": ");
		reason = start == std::string::npos ? reason : reason.substr(start + 2);
	}
	if (numbers.empty()) {
		throw std::runtime_error("'" + range + "' is not a range of the " + std::to_string(page_count) +
		                         " pages of the document: " + reason +
		                         ". A range looks like '1-3,7', without spaces; z is the last page, r2 the last but "
		                         "one, and 'z-1' reverses the document");
	}
	return numbers;
}

void WriteOutput(QPDFWriter &writer) {
	writer.registerProgressReporter(
	    std::make_shared<QPDFWriter::FunctionProgressReporter>([](int) { pdf_interrupt::Check(); }));
	writer.write();
	// qpdf takes some errors of a read, also that of a cancelled query, for a damaged stream
	// and goes on. Such a file must not be kept.
	pdf_interrupt::Check();
}

void WriteDocument(QPDF &doc, const std::string &output) {
	QPDFWriter writer(doc, output.c_str());
	writer.setNewlineBeforeEndstream(true);
	WriteOutput(writer);
}

void Rotate(const std::string &input, const std::string &output, int degrees, const std::string &pages_spec,
            const std::string &password) {
	QPDF doc;
	OpenQpdfFile(doc, input, password);
	auto pages = PagesOf(doc, input);
	for (int page_no : PageRange(pages_spec, static_cast<int>(pages.size()))) {
		pages[page_no - 1].rotatePage(degrees, true /* relative to existing rotation */);
	}
	WriteDocument(doc, output);
}

// Streams that Flate packs better with a predictor, which qpdf would undo and not apply again.
static void KeepPredictedStreams(QPDF &doc) {
	for (auto &object : doc.getAllObjects()) {
		if (!object.isStream()) {
			continue;
		}
		auto parameters = object.getDict().getKey("/DecodeParms");
		if (parameters.isArray() && parameters.getArrayNItems() > 0) {
			parameters = parameters.getArrayItem(parameters.getArrayNItems() - 1);
		}
		auto predictor = parameters.getKeyIfDict("/Predictor");
		if (predictor.isInteger() && predictor.getIntValue() > 1) {
			object.setFilterOnWrite(false);
		}
	}
}

static std::ifstream::pos_type FileSize(const std::string &path) {
	return std::ifstream(path, std::ios::binary | std::ios::ate).tellg();
}

// The level is one for the whole process, so it stays up until the last call that needs it
// ends. A file that another function writes meanwhile is only packed tighter.
class BestCompression {
public:
	BestCompression() {
		std::lock_guard<std::mutex> guard(lock);
		if (users++ == 0) {
			Pl_Flate::setCompressionLevel(9);
		}
	}
	~BestCompression() {
		std::lock_guard<std::mutex> guard(lock);
		if (--users == 0) {
			Pl_Flate::setCompressionLevel(-1);
		}
	}
	BestCompression(const BestCompression &) = delete;
	BestCompression &operator=(const BestCompression &) = delete;

private:
	static std::mutex lock;
	static int users;
};

std::mutex BestCompression::lock;
int BestCompression::users = 0;

void Compress(const std::string &input, const std::string &output, const std::string &password) {
	QPDF doc;
	OpenQpdfFile(doc, input, password);
	PagesOf(doc, input);
	KeepPredictedStreams(doc);
	BestCompression best_compression;
	auto write = [&](bool linearize) {
		QPDFWriter writer(doc, output.c_str());
		writer.setNewlineBeforeEndstream(true);
		writer.setObjectStreamMode(qpdf_o_generate);
		writer.setCompressStreams(true);
		writer.setRecompressFlate(true);
		writer.setLinearization(linearize);
		WriteOutput(writer);
	};
	// Fast web view repeats the table of objects, which a small file of many objects does not make up for. qpdf also
	// cannot order the objects of some damaged files for it.
	bool written = false;
	try {
		write(true);
		written = FileSize(output) < FileSize(input);
	} catch (const QPDFExc &) {
	}
	if (!written) {
		write(false);
	}
}

void AddTextLayers(const std::string &input, const std::string &output, const std::vector<TextLayer> &layers,
                   const std::string &password) {
	QPDF doc;
	OpenQpdfFile(doc, input, password);
	auto pages = PagesOf(doc, input);
	if (pages.size() != layers.size()) {
		throw std::runtime_error("internal page-count mismatch (" + std::to_string(pages.size()) +
		                         " document pages vs " + std::to_string(layers.size()) + " OCR layers)");
	}
	std::vector<std::unique_ptr<QPDF>> layer_docs;
	layer_docs.reserve(layers.size());
	for (size_t i = 0; i < pages.size(); i++) {
		if (layers[i].path.empty()) {
			continue;
		}
		auto layer_doc = std::make_unique<QPDF>();
		layer_doc->processFile(layers[i].path.c_str());
		QPDFPageDocumentHelper layer_pages(*layer_doc);
		auto rendered_pages = layer_pages.getAllPages();
		if (rendered_pages.size() != 1) {
			throw std::runtime_error("Tesseract returned a text layer with an unexpected page count");
		}
		QPDFPageObjectHelper layer_page = rendered_pages[0];
		// As a page's /Rotate this undoes the turn, and the form takes it over as its matrix.
		const int turn_back = (360 - layers[i].rotation) % 360;
		if (turn_back != 0) {
			layer_page.rotatePage(turn_back, false);
		}
		auto form = layer_page.getFormXObjectForPage(turn_back != 0);
		if (!form.isIndirect())
			form = layer_doc->makeIndirectObject(form);
		// Keep the OCR resources isolated in a form XObject: merging font names
		// into the original page can silently replace the page's own fonts.
		auto xobjects = OwnResources(pages[i], "/XObject");
		int suffix = 0;
		auto name = pages[i].getAttribute("/Resources", false).getUniqueResourceName("/PdfOCR", suffix);
		xobjects.replaceKey(name, doc.copyForeignObject(form));
		auto crop = pages[i].getCropBox().getArrayAsRectangle();
		std::string placement = pages[i].placeFormXObject(form, name, crop, true, true, true);
		DrawOnTop(doc, pages[i], placement);
		layer_docs.push_back(std::move(layer_doc));
	}
	WriteDocument(doc, output);
}

void Encrypt(const std::string &input, const std::string &output, const std::string &user_password,
             const std::string &owner_password) {
	QPDF doc;
	try {
		OpenQpdfFile(doc, input, "");
	} catch (const DocumentError &e) {
		if (e.reason == DocumentError::Reason::WRONG_PASSWORD) {
			throw std::runtime_error("'" + input + "' is encrypted already; decrypt it first");
		}
		throw;
	}
	PagesOf(doc, input);
	QPDFWriter writer(doc, output.c_str());
	writer.setNewlineBeforeEndstream(true);
	writer.setR6EncryptionParameters(user_password.c_str(), owner_password.c_str(), true /* accessibility */,
	                                 true /* extract */, true /* assemble */, true /* annotate_and_form */,
	                                 true /* form_filling */, true /* modify_other */, qpdf_r3p_full,
	                                 true /* encrypt metadata */);
	WriteOutput(writer);
}

void Decrypt(const std::string &input, const std::string &output, const std::string &password) {
	QPDF doc;
	OpenQpdfFile(doc, input, password);
	QPDFWriter writer(doc, output.c_str());
	writer.setNewlineBeforeEndstream(true);
	writer.setPreserveEncryption(false);
	WriteOutput(writer);
}

void Repair(const std::string &input, const std::string &output, const std::string &password) {
	QPDF doc;
	OpenQpdfFile(doc, input, password);
	PagesOf(doc, input);
	// qpdf has rebuilt a damaged table of objects while it opened the file. References to objects that do not exist
	// become null, and everything is written anew. The content of the pages stays as it is: rewriting its tokens can
	// change content that viewers still understand.
	doc.fixDanglingReferences(/*force=*/true);
	QPDFWriter writer(doc, output.c_str());
	writer.setNewlineBeforeEndstream(true);
	writer.setPreserveEncryption(false);
	WriteOutput(writer);
}

std::string RepairedBytes(const std::string &pdf_bytes, const std::string &password) {
	QPDF doc;
	OpenQpdfBytes(doc, pdf_bytes, password);
	auto pages = PagesOf(doc, "");
	doc.fixDanglingReferences(/*force=*/true);
	// Of a file that was cut off, the pages can remain without anything on them. That must not pass for empty pages.
	if (std::none_of(pages.begin(), pages.end(),
	                 [](QPDFPageObjectHelper &page) { return !page.getPageContents().empty(); })) {
		throw DocumentError(DocumentError::Reason::UNREADABLE, "");
	}
	QPDFWriter writer(doc);
	writer.setOutputMemory();
	WriteOutput(writer);
	auto buffer = writer.getBufferSharedPointer();
	return std::string(reinterpret_cast<const char *>(buffer->getBuffer()), buffer->getSize());
}

// Escape a byte string for use inside a PDF literal string `( ... )`: backslash,
// parentheses get a `\` prefix; any non-printable / non-ASCII byte becomes a
// `\ddd` octal escape so the content stream stays well-formed for any input.
std::string EscapePdfLiteral(const std::string &s) {
	std::string out;
	out.reserve(s.size() + 8);
	for (unsigned char ch : s) {
		if (ch == '\\' || ch == '(' || ch == ')') {
			out.push_back('\\');
			out.push_back(static_cast<char>(ch));
		} else if (ch < 32 || ch > 126) {
			char buf[5];
			std::snprintf(buf, sizeof(buf), "\\%03o", ch);
			out += buf;
		} else {
			out.push_back(static_cast<char>(ch));
		}
	}
	return out;
}

// Format a coordinate/scalar for a content stream with a fixed, compact
// precision (content streams are ASCII; %g-style exponents are illegal).
std::string Num(double v) {
	char buf[64];
	std::snprintf(buf, sizeof(buf), "%.4f", v);
	std::string text(buf);
	if (text.find('.') != std::string::npos) {
		text.erase(text.find_last_not_of('0') + 1);
		if (text.back() == '.') {
			text.pop_back();
		}
	}
	return text == "-0" ? "0" : text;
}

} // namespace pdf_qpdf
