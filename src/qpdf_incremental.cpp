// Changes to a document as an incremental update: appended to the file, whose bytes stay as they are (C++17 TU, no
// duckdb headers). qpdf itself always writes a document anew.
#include "qpdf_internal.hpp"

#include <qpdf/Buffer.hh>
#include <qpdf/QPDF.hh>
#include <qpdf/QPDFObjectHandle.hh>
#include <qpdf/QUtil.hh>

#include <algorithm>
#include <cstdio>
#include <map>
#include <stdexcept>

namespace pdf_qpdf {

namespace {

// Where the newest table of objects starts, as the end of the file says.
long long StartOfTable(const std::string &file) {
	const auto keyword = file.rfind("startxref");
	const auto digits = keyword == std::string::npos ? keyword : file.find_first_not_of(" \r\n\t", keyword + 9);
	long long start = 0;
	size_t end = digits;
	for (; end < file.size() && file[end] >= '0' && file[end] <= '9' && end - digits < 15; end++) {
		start = start * 10 + (file[end] - '0');
	}
	if (digits == std::string::npos || end == digits) {
		throw std::runtime_error("the file is damaged: its end does not say where its table of objects is");
	}
	return start;
}

std::string Object(QPDFObjectHandle object) {
	std::string body;
	if (object.isStream()) {
		auto data = object.getRawStreamData();
		auto dict = object.getDict().shallowCopy();
		dict.replaceKey("/Length", QPDFObjectHandle::newInteger(static_cast<long long>(data->getSize())));
		body = dict.unparseResolved() + "\nstream\n" +
		       std::string(reinterpret_cast<const char *>(data->getBuffer()), data->getSize()) + "\nendstream";
	} else {
		body = object.unparseResolved();
	}
	return std::to_string(object.getObjectID()) + " " + std::to_string(object.getGeneration()) + " obj\n" + body +
	       "\nendobj\n";
}

std::string BigEndian(unsigned long long value, int width) {
	std::string bytes(static_cast<size_t>(width), '\0');
	for (int i = width; i-- > 0; value >>= 8) {
		bytes[static_cast<size_t>(i)] = static_cast<char>(value & 0xFF);
	}
	return bytes;
}

} // namespace

std::string AppendUpdate(const std::string &original, QPDF &doc, const std::vector<QPDFObjectHandle> &objects) {
	// Offsets count from the header, before which some files have other bytes.
	const auto header = original.substr(0, 1024).find("%PDF-");
	const size_t base = header == std::string::npos ? 0 : header;
	const auto previous = StartOfTable(original);
	const auto table = original.find_first_not_of(" \r\n\t", base + static_cast<size_t>(previous));
	if (table == std::string::npos) {
		throw std::runtime_error("the file is damaged: its table of objects is not where its end says");
	}
	// A reader may not know both kinds of table, so the update uses that of the file.
	const bool is_classic = original.compare(table, 4, "xref") == 0;
	if (!is_classic && (original[table] < '0' || original[table] > '9')) {
		throw std::runtime_error("the file is damaged: its table of objects is not where its end says");
	}

	auto old_trailer = doc.getTrailer();
	auto trailer = QPDFObjectHandle::newDictionary();
	for (auto key : {"/Root", "/Info"}) {
		if (old_trailer.hasKey(key)) {
			trailer.replaceKey(key, old_trailer.getKey(key));
		}
	}
	auto id = old_trailer.getKey("/ID");
	if (id.isArray() && id.getArrayNItems() == 2) {
		// The first part names the document, the second this version of it.
		std::string version(16, '\0');
		QUtil::initializeWithRandomBytes(reinterpret_cast<unsigned char *>(&version[0]), version.size());
		auto changed = QPDFObjectHandle::newArray();
		changed.appendItem(id.getArrayItem(0));
		changed.appendItem(QPDFObjectHandle::newString(version));
		trailer.replaceKey("/ID", changed);
	}
	trailer.replaceKey("/Prev", QPDFObjectHandle::newInteger(previous));

	auto updated = original;
	if (updated.back() != '\n' && updated.back() != '\r') {
		updated += '\n';
	}
	struct Entry {
		size_t offset;
		int generation;
	};
	std::map<int, Entry> entries;
	auto old_size = old_trailer.getKey("/Size");
	long long size = old_size.isInteger() ? old_size.getIntValue() : 0;
	for (auto object : objects) {
		entries[object.getObjectID()] = {updated.size() - base, object.getGeneration()};
		size = std::max<long long>(size, object.getObjectID() + 1);
		updated += Object(object);
	}

	const auto start = updated.size() - base;
	const auto table_number = static_cast<int>(size);
	if (!is_classic) {
		entries[table_number] = {start, 0}; // the table is an object too
		size++;
	}
	trailer.replaceKey("/Size", QPDFObjectHandle::newInteger(size));
	// Runs of consecutive numbers: the first, and how many.
	std::vector<std::pair<int, int>> runs;
	for (const auto &entry : entries) {
		if (runs.empty() || runs.back().first + runs.back().second != entry.first) {
			runs.emplace_back(entry.first, 0);
		}
		runs.back().second++;
	}
	if (is_classic) {
		updated += "xref\n";
		for (const auto &run : runs) {
			updated += std::to_string(run.first) + " " + std::to_string(run.second) + "\n";
			for (int number = run.first; number < run.first + run.second; number++) {
				char line[32];
				std::snprintf(line, sizeof(line), "%010llu %05d n \n",
				              static_cast<unsigned long long>(entries[number].offset), entries[number].generation);
				updated += line;
			}
		}
		updated += "trailer\n" + trailer.unparseResolved();
	} else {
		std::string rows;
		auto index = QPDFObjectHandle::newArray();
		for (const auto &run : runs) {
			index.appendItem(QPDFObjectHandle::newInteger(run.first));
			index.appendItem(QPDFObjectHandle::newInteger(run.second));
		}
		for (const auto &entry : entries) {
			rows += BigEndian(1, 1) + BigEndian(entry.second.offset, 8) +
			        BigEndian(static_cast<unsigned long long>(entry.second.generation), 2);
		}
		trailer.replaceKey("/Type", QPDFObjectHandle::newName("/XRef"));
		trailer.replaceKey("/W", QPDFObjectHandle::parse("[1 8 2]"));
		trailer.replaceKey("/Index", index);
		trailer.replaceKey("/Length", QPDFObjectHandle::newInteger(static_cast<long long>(rows.size())));
		updated += std::to_string(table_number) + " 0 obj\n" + trailer.unparseResolved() + "\nstream\n" + rows +
		           "\nendstream\nendobj";
	}
	return updated + "\nstartxref\n" + std::to_string(start) + "\n%%EOF\n";
}

} // namespace pdf_qpdf
