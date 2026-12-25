// Bounds for files that are made to exhaust memory or the stack, or that are damaged in such a way
// (C++17 TU, no duckdb headers).
#include "qpdf_guard.hpp"

#include "pdf_interrupt.hpp"
#include "qpdf_ops.hpp"

#include <qpdf/Pipeline.hh>
#include <qpdf/Pl_Flate.hh>
#include <qpdf/Pl_RunLength.hh>
#include <qpdf/QPDF.hh>

#include <algorithm>
#include <exception>
#include <stdexcept>
#include <utility>
#include <vector>

namespace pdf_qpdf {

namespace {

constexpr size_t MAX_STREAM = size_t(512) << 20;
// A thread on macOS has a stack of 512 KB, and qpdf takes about 300 bytes for each level.
constexpr int MAX_NESTING = 1000;

// Takes the output of a stream, and keeps it when `bytes` is given. Without, it only holds the memory for two copies.
class LimitedSink : public Pipeline {
public:
	LimitedSink(std::string *bytes, pdf_memory::Reservation &memory)
	    : Pipeline("limited", nullptr), bytes(bytes), memory(memory) {
	}
	void write(unsigned char const *data, size_t length) override {
		// qpdf takes any exception for a damaged stream, and goes on.
		if (error) {
			return;
		}
		try {
			pdf_interrupt::Check();
			if (length > MAX_STREAM - size) {
				throw DocumentError(DocumentError::Reason::TOO_LARGE, "");
			}
			size += length;
			if (bytes) {
				Append(reinterpret_cast<const char *>(data), length);
			} else {
				memory.Add(length * 2);
			}
		} catch (...) {
			error = std::current_exception();
			throw;
		}
	}
	void finish() override {
	}
	void RethrowError() const {
		if (error) {
			std::rethrow_exception(error);
		}
	}
	size_t Size() const {
		return size;
	}

private:
	void Append(const char *data, size_t length) {
		if (size > bytes->capacity()) {
			const size_t old_capacity = bytes->capacity();
			const size_t capacity = std::max(size, old_capacity * 2);
			memory.Add(capacity);
			bytes->reserve(capacity);
			memory.Remove(std::min(old_capacity, counted));
			counted = capacity;
		}
		bytes->append(data, length);
	}

	std::string *bytes;
	pdf_memory::Reservation &memory;
	size_t counted = 0;
	size_t size = 0;
	std::exception_ptr error;
};

} // namespace

void LimitQpdf() {
	Pl_Flate::memory_limit(MAX_UNPACKED);
	Pl_RunLength::setMemoryLimit(MAX_UNPACKED);
}

StreamData::StreamData(QPDFObjectHandle stream) {
	LimitedSink sink(&bytes, memory);
	bool is_decoded = false;
	const bool is_read = stream.pipeStreamData(&sink, &is_decoded, 0, qpdf_dl_generalized, false, false);
	sink.RethrowError();
	if (!is_read || !is_decoded) {
		throw std::runtime_error("the stream of object " + std::to_string(stream.getObjectID()) + " cannot be decoded");
	}
}

ContentMemory::ContentMemory(QPDFPageObjectHelper &page_or_form) {
	auto object = page_or_form.getObjectHandle();
	auto streams = object.isStream() ? std::vector<QPDFObjectHandle> {object} : page_or_form.getPageContents();
	size_t size = 0;
	for (auto &stream : streams) {
		LimitedSink sink(nullptr, memory);
		stream.pipeStreamData(&sink, nullptr, 0, qpdf_dl_generalized, true, false);
		sink.RethrowError();
		size += sink.Size();
		if (size > MAX_STREAM) {
			throw DocumentError(DocumentError::Reason::TOO_LARGE, "");
		}
	}
}

void CheckPageTree(QPDF &doc, const std::string &path) {
	std::vector<std::pair<QPDFObjectHandle, int>> pending {{doc.getRoot().getKey("/Pages"), 0}};
	QPDFObjGen::set seen;
	while (!pending.empty()) {
		const auto node = pending.back();
		pending.pop_back();
		auto kids = node.first.getKeyIfDict("/Kids");
		if (!kids.isArray() || !seen.add(node.first)) {
			continue;
		}
		if (node.second > MAX_NESTING) {
			throw DocumentError(DocumentError::Reason::TOO_DEEP, path);
		}
		pdf_interrupt::Check();
		for (int i = 0, count = kids.getArrayNItems(); i < count; i++) {
			pending.emplace_back(kids.getArrayItem(i), node.second + 1);
		}
	}
}

// Visits in the order of qpdf, since the depth it reaches depends on that.
void CheckNesting(QPDFObjectHandle copied, QPDFObjGen::set &seen, const std::string &path) {
	std::vector<std::pair<QPDFObjectHandle, int>> pending {{copied, 0}};
	std::vector<QPDFObjectHandle> children;
	while (!pending.empty()) {
		auto object = pending.back().first;
		const int depth = pending.back().second;
		pending.pop_back();
		if (object.isIndirect() && !seen.add(object)) {
			continue;
		}
		// qpdf stops at other pages.
		if (object.isDictionaryOfType("/Pages") || (depth > 0 && object.isDictionaryOfType("/Page"))) {
			continue;
		}
		if (depth > MAX_NESTING) {
			throw DocumentError(DocumentError::Reason::TOO_DEEP, path);
		}
		children.clear();
		if (object.isArray()) {
			children = object.getArrayAsVector();
		} else if (object.isDictionary()) {
			for (auto &entry : object.getDictAsMap()) {
				children.push_back(entry.second);
			}
		} else if (object.isStream()) {
			pdf_interrupt::Check();
			children.push_back(object.getDict());
		}
		for (auto child = children.rbegin(); child != children.rend(); ++child) {
			if (!child->isScalar()) {
				pending.emplace_back(*child, depth + 1);
			}
		}
	}
}

} // namespace pdf_qpdf
