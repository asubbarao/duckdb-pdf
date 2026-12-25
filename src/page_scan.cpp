// Reading one PDF on several threads, for the read_pdf grains.
#include "page_scan.hpp"

namespace duckdb {
namespace pdf {

PdfPageScan::PdfPageScan(ClientContext &context, const string &path, const PdfOptions &opt)
    : function(opt.function), path(path), password(opt.password) {
	bytes = &BorrowAllBytes(context, path, owned_bytes);
	Open(context, opt);
}

PdfPageScan::PdfPageScan(ClientContext &context, const string &bytes, const string &name, const PdfOptions &opt)
    : function(opt.function), path(name), password(opt.password), bytes(&bytes) {
	Open(context, opt);
}

void PdfPageScan::Open(ClientContext &context, const PdfOptions &opt) {
	auto document = LoadDoc(function, *bytes, password, path);
	page_count = document->pages();
	first_page = opt.first_page > 0 ? opt.first_page - 1 : 0;
	end_page = opt.last_page < 0 ? page_count : MinValue<int>(opt.last_page, page_count);
	first_page = MinValue<int>(first_page, end_page);
	has_page_labels = document.HasPageLabels();
	lanes = MinValue<idx_t>(PdfScanLanes(context, bytes->size()),
	                        MaxValue<idx_t>(1, static_cast<idx_t>(end_page - first_page)));
	ReturnDocument(std::move(document));
}

int PdfPageScan::LaneStart(idx_t lane) const {
	const auto pages = static_cast<idx_t>(end_page - first_page);
	return first_page + static_cast<int>(pages * MinValue(lane, lanes) / lanes);
}

PdfDocument PdfPageScan::BorrowDocument() {
	{
		std::lock_guard<std::mutex> guard(documents_lock);
		if (!documents.empty()) {
			auto document = std::move(documents.back());
			documents.pop_back();
			return document;
		}
	}
	return LoadDoc(function, *bytes, password, path);
}

void PdfPageScan::ReturnDocument(PdfDocument document) {
	std::lock_guard<std::mutex> guard(documents_lock);
	documents.push_back(std::move(document));
}

bool PdfPageLane::NextPage(PdfPageScan &scan) {
	page = PdfPage();
	page_idx = started ? page_idx + 1 : scan.LaneStart(lane);
	started = true;
	if (page_idx >= scan.LaneStart(lane + 1)) {
		if (document) {
			scan.ReturnDocument(std::move(document));
			document = PdfDocument();
		}
		return false;
	}
	if (!document) {
		document = scan.BorrowDocument();
	}
	PopplerDocGuard poppler_guard;
	page = document.Page(page_idx);
	return true;
}

string PdfPageLabel(const PdfPageScan &scan, const PdfPage &page) {
	return page && scan.HasPageLabels() ? UStringToUtf8(page->label()) : string();
}

} // namespace pdf
} // namespace duckdb
