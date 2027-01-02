// Reading one PDF on several threads, for the read_pdf grains.
//
// A file is cut into lanes, each a run of neighbouring pages. DuckDB gives a lane to
// whichever thread is free and puts the rows of the lanes back in order, so a scan
// returns pages in page order however many threads take part.
#pragma once

#include "native_reader.hpp"
#include "pdf_input.hpp"
#include "pdf_options.hpp"

#include <condition_variable>

namespace duckdb {
namespace pdf {

// What the grains that take the OCR options are called with.
struct PdfReadBindData : public TableFunctionData {
	vector<string> files;
	PdfOptions opt;

	void Parse(ClientContext &context, const TableFunctionBindInput &input) {
		ParseNamed(input, opt);
		files = ResolveFiles(context, input);
		PdfCheckOcrPaths(context, opt);
	}
};

// The state of one file that its lanes share.
class PdfPageScan : public GlobalTableFunctionState {
public:
	// Opens the file; throws when it is not a readable PDF.
	PdfPageScan(ClientContext &context, const string &path, const PdfOptions &opt);
	// A document that is in memory already; `bytes` must outlive this. `name` is for errors.
	PdfPageScan(ClientContext &context, const string &bytes, const string &name, const PdfOptions &opt);
	// A file that could not be opened and is skipped: it has no pages.
	explicit PdfPageScan(string path) : path(std::move(path)) {
	}

	idx_t MaxThreads() const override {
		return lanes;
	}
	const string &Path() const {
		return path;
	}
	int PageCount() const {
		return page_count;
	}
	// The requested pages, 0-based, the end exclusive.
	int FirstPage() const {
		return first_page;
	}
	int EndPage() const {
		return end_page;
	}
	// The first page of a lane, which is also the end of the lane before it.
	int LaneStart(idx_t lane) const;
	// Whether the document names its pages; without names, `label` is NULL.
	bool HasPageLabels() const {
		return has_page_labels;
	}
	const string &Bytes() const {
		return *bytes;
	}

	// A document is used by one thread at a time. Returning it lets the next lane
	// skip opening the file and decompressing its fonts again.
	PdfDocument BorrowDocument();
	void ReturnDocument(PdfDocument document);

private:
	void Open(ClientContext &context, const PdfOptions &opt);

	string function; // the name the user called, for errors
	string path;
	string password;
	string owned_bytes;
	const string *bytes = &owned_bytes;
	int page_count = 0;
	int first_page = 0;
	int end_page = 0;
	bool has_page_labels = false;
	idx_t lanes = 1;
	std::mutex documents_lock;
	std::vector<PdfDocument> documents;
};

// init_global of a grain whose SCAN needs nothing but the file and the options.
template <class SCAN>
unique_ptr<GlobalTableFunctionState> OpenPdfScan(ClientContext &context, TableFunctionInitInput &input) {
	auto &bind = input.bind_data->Cast<PdfReadBindData>();
	return make_uniq<SCAN>(context, bind.files[0], bind.opt);
}

// One thread's walk over the pages of one lane.
struct PdfPageLane : public PdfLaneState {
	// Moves to the next page of the lane; false once the lane has none left.
	bool NextPage(PdfPageScan &scan);

	int page_idx = -1; // 0-based
	PdfPage page;      // empty when Poppler cannot read the page

private:
	PdfDocument document;
	bool started = false;
};

// The label the document gives a page; empty (NULL) when it does not label its pages.
string PdfPageLabel(const PdfPageScan &scan, const PdfPage &page);

// For the grains that need the whole document before they can return a row: every
// lane helps to turn pages into RESULTs, and lane 0 alone goes on to use them.
template <class RESULT>
class PdfWholeFileScan : public PdfPageScan {
public:
	PdfWholeFileScan(ClientContext &context, const string &path, const PdfOptions &opt)
	    : PdfPageScan(context, path, opt), next_page(FirstPage()),
	      results(static_cast<size_t>(MaxValue(0, EndPage() - FirstPage()))), unfinished(results.size()) {
	}
	PdfWholeFileScan(ClientContext &context, const string &bytes, const string &name, const PdfOptions &opt)
	    : PdfPageScan(context, bytes, name, opt), next_page(FirstPage()),
	      results(static_cast<size_t>(MaxValue(0, EndPage() - FirstPage()))), unfinished(results.size()) {
	}

	// Runs `read_page(page, page_idx)` on the pages no thread has started on.
	template <class FUNCTION>
	void ReadPages(ClientContext &context, FUNCTION read_page) {
		PdfDocument document;
		while (true) {
			const int page_idx = next_page.fetch_add(1);
			if (page_idx >= EndPage()) {
				break;
			}
			try {
				context.BlockingInterruptCheck();
				if (!document) {
					document = BorrowDocument();
				}
				PopplerDocGuard poppler_guard;
				auto page = document.Page(page_idx);
				if (page) {
					results[static_cast<size_t>(page_idx - FirstPage())] = read_page(page, page_idx);
				}
			} catch (...) {
				std::lock_guard<std::mutex> guard(lock);
				error = std::current_exception();
				progress.notify_all();
				throw;
			}
			std::lock_guard<std::mutex> guard(lock);
			if (--unfinished == 0) {
				progress.notify_all();
			}
		}
		if (document) {
			ReturnDocument(std::move(document));
		}
	}

	// All results in page order. Called after ReadPages, so every page still missing is
	// being read by a running thread.
	std::vector<RESULT> &WaitForPages() {
		std::unique_lock<std::mutex> guard(lock);
		progress.wait(guard, [&]() { return unfinished == 0 || error; });
		if (error) {
			std::rethrow_exception(error);
		}
		return results;
	}

private:
	std::atomic<int> next_page;
	std::vector<RESULT> results;
	std::mutex lock;
	std::condition_variable progress;
	size_t unfinished;
	std::exception_ptr error;
};

// The local state of a whole-file grain: lane 0's rows, once it has made them.
template <class ROW>
struct PdfWholeFileLane : public PdfLaneState {
	bool started = false;
	std::vector<ROW> rows;
	idx_t row_idx = 0;

	// Writes the next rows through `write(row, output_row)`.
	template <class FUNCTION>
	void Emit(DataChunk &output, FUNCTION write) {
		const idx_t count = MinValue<idx_t>(STANDARD_VECTOR_SIZE, rows.size() - row_idx);
		for (idx_t i = 0; i < count; i++) {
			write(rows[row_idx + i], i);
		}
		row_idx += count;
		output.SetChildCardinality(count);
	}
};

} // namespace pdf
} // namespace duckdb
