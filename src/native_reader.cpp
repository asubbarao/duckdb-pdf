// DuckDB's multi-file scan around one per-file decoder.
#include "native_reader.hpp"
#include "memory_reservation.hpp"
#include "pdf_input.hpp"

namespace duckdb {
namespace pdf {

idx_t PdfScanLanes(ClientContext &context, idx_t file_size) {
	const idx_t lanes = 4 * MaxValue<idx_t>(1, TaskScheduler::GetScheduler(context).NumberOfThreads());
	return MinValue<idx_t>(lanes, 1 + file_size / 1024);
}

struct PdfNativeBindData : public TableFunctionData {
	const PdfNativeFunctionInfo &info;
	unique_ptr<FunctionData> decode_bind;
	vector<LogicalType> types;
	vector<Identifier> names;
	bool ignore_errors;
	PdfNativeBindData(const PdfNativeFunctionInfo &info, unique_ptr<FunctionData> bind, vector<LogicalType> types,
	                  vector<Identifier> names, bool ignore_errors)
	    : info(info), decode_bind(std::move(bind)), types(std::move(types)), names(std::move(names)),
	      ignore_errors(ignore_errors) {
	}
	unique_ptr<FunctionData> Copy() const override {
		return make_uniq<PdfNativeBindData>(info, info.clone_bind(*decode_bind, string()), types, names, ignore_errors);
	}
};

struct PdfNativeLocalState : public LocalTableFunctionState {
	shared_ptr<BaseFileReader> reader;
	unique_ptr<PdfLaneState> decode_local;
	DataChunk chunk;
};

class PdfNativeFileReader : public BaseFileReader {
public:
	PdfNativeFileReader(ClientContext &context, const OpenFileInfo &file, const PdfNativeBindData &bind)
	    : BaseFileReader(file), bind(bind), decode_bind(bind.info.clone_bind(*bind.decode_bind, file.path)), lanes(1) {
		columns = MultiFileColumnDefinition::ColumnsFromNamesAndTypes(bind.names, bind.types);
		input.context = &context;
		input.path = file.path;
		try {
			auto &fs = FileSystem::GetFileSystem(context);
			handle = fs.OpenFile(file.path, FileFlags::FILE_FLAGS_READ);
			file_size = fs.GetFileSize(*handle);
			if (handle->OnDiskFile()) {
				// Read-ahead can hold hundreds of files, more than a process may have open.
				handle.reset();
			}
			if (bind.info.new_local) {
				lanes = PdfScanLanes(context, static_cast<idx_t>(MaxValue<int64_t>(0, file_size)));
			}
		} catch (...) {
			// Raised by the scan, which may skip the file instead.
			input.error = std::current_exception();
			// Do not begin another blocking filesystem request after the caller's
			// native deadline or interruption has already ended the query.
			context.BlockingInterruptCheck();
		}
	}
	AsyncResult ScheduleIO(ClientContext &context, GlobalTableFunctionState &, LocalTableFunctionState &) override {
		vector<unique_ptr<AsyncTask>> tasks;
		// The scheduler can destroy a finished task after the query, and even after the database,
		// which the reader needs to give its memory back. So the task does not own the reader.
		weak_ptr<BaseFileReader> weak_reader = shared_from_this();
		const auto charge = io_scheduled.exchange(true) ? 0 : MaxValue<int64_t>(0, file_size);
		tasks.push_back(make_uniq<CallbackAsyncTask>(
		    [weak_reader, &context]() {
			    if (auto reader = weak_reader.lock()) {
				    reader->Cast<PdfNativeFileReader>().LoadInput(context);
			    }
		    },
		    charge));
		return AsyncResult::FromTasks(std::move(tasks), TaskSchedulerType::ASYNC);
	}
	bool TryInitializeScan(ClientContext &, GlobalTableFunctionState &, LocalTableFunctionState &local_p) override {
		// Bounded, so that read-ahead does not make jobs until decoding ends.
		const idx_t lane = claimed.fetch_add(1);
		if (lane >= lanes) {
			return false;
		}
		auto &local = local_p.Cast<PdfNativeLocalState>();
		if (local.reader.get() != this) {
			local.decode_local.reset();
			local.chunk.Destroy();
			local.reader = shared_from_this();
		}
		if (bind.info.new_local) {
			local.decode_local = bind.info.new_local();
			local.decode_local->lane = lane;
		}
		return true;
	}
	AsyncResult Scan(ClientContext &context, GlobalTableFunctionState &, LocalTableFunctionState &local_p,
	                 DataChunk &output) override {
		context.BlockingInterruptCheck();
		InterruptScope interrupt(context);
		auto &local = local_p.Cast<PdfNativeLocalState>();
		// The synchronous path (async_threads=0 or read_ahead_depth=0) uses the
		// same read operation. Read-ahead has already completed it before Scan.
		LoadInput(context);
		ScopedPdfNativeInput ready_input(input);
		vector<idx_t> selected;
		for (idx_t i = 0; i < column_ids.size(); i++) {
			selected.push_back(column_ids[MultiFileLocalIndex(i)].GetId());
		}
		{
			std::lock_guard<std::mutex> guard(init_mutex);
			if (!decode_global) {
				vector<column_t> decode_columns;
				if (bind.info.decode.projection_pushdown) {
					decode_columns.assign(selected.begin(), selected.end());
				} else {
					for (idx_t i = 0; i < bind.types.size(); i++) {
						decode_columns.push_back(i);
					}
				}
				vector<idx_t> no_projection;
				TableFunctionInitInput init(decode_bind.get(), std::move(decode_columns), no_projection, nullptr);
				try {
					decode_global = bind.info.decode.init_global(context, init);
				} catch (const std::exception &) {
					context.BlockingInterruptCheck();
					if (!bind.ignore_errors) {
						throw;
					}
					skipped = true;
					decode_global = make_uniq<GlobalTableFunctionState>();
				}
				lanes = MinValue<idx_t>(lanes, decode_global->MaxThreads());
			}
		}
		if (local.chunk.ColumnCount() == 0) {
			vector<LogicalType> types;
			if (bind.info.decode.projection_pushdown) {
				for (auto id : selected) {
					types.push_back(bind.types[id]);
				}
			} else {
				types = bind.types;
			}
			local.chunk.Initialize(context, types);
		}
		local.chunk.Reset();
		TableFunctionInput decode(decode_bind.get(), local.decode_local.get(), decode_global.get());
		if (!skipped) {
			bind.info.decode.function(context, decode, local.chunk);
			// Poppler ends early when it is stopped, without an error.
			context.BlockingInterruptCheck();
		}
		if (bind.info.decode.projection_pushdown) {
			output.Reference(local.chunk);
		} else {
			output.ReferenceColumns(local.chunk, selected);
		}
		return AsyncResult::FromChunk(output);
	}
	string GetReaderType() const override {
		return "PDF";
	}

private:
	void LoadInput(ClientContext &context) {
		context.BlockingInterruptCheck();
		std::lock_guard<std::mutex> guard(input_mutex);
		if (input_loaded) {
			return;
		}
		if (!input.error) {
			// Not an error of the file, so ignore_errors does not skip it.
			input_memory.Reserve(context, static_cast<idx_t>(MaxValue<int64_t>(0, file_size)));
			try {
				if (bind.info.decode.name == "read_pdf" && file_size > NumericLimits<int32_t>::Maximum()) {
					throw IOException("read_pdf: '%s' is too large (%lld bytes; max ~2 GiB)", input.path,
					                  (long long)file_size);
				}
				if (!handle) {
					handle = FileSystem::GetFileSystem(context).OpenFile(input.path, FileFlags::FILE_FLAGS_READ);
				}
				ReadPdfHandleBytes(context, *handle, input.path, file_size, input.bytes);
			} catch (...) {
				input.error = std::current_exception();
			}
		}
		context.BlockingInterruptCheck();
		handle.reset();
		input_loaded = true;
	}
	const PdfNativeBindData &bind;
	unique_ptr<FunctionData> decode_bind;
	PdfNativeInput input;
	MemoryReservation input_memory; // for input.bytes
	unique_ptr<FileHandle> handle;
	int64_t file_size = 0;
	std::mutex input_mutex;
	bool input_loaded = false;
	std::atomic<bool> io_scheduled {false};
	std::mutex init_mutex;
	unique_ptr<GlobalTableFunctionState> decode_global;
	bool skipped = false;     // the file could not be opened and ignore_errors is set
	std::atomic<idx_t> lanes; // lowered once the file is open and its page count is known
	std::atomic<idx_t> claimed {0};
};

class PdfNativeMultiFileInfo : public MultiFileReaderInterface {
public:
	PdfNativeMultiFileInfo(const PdfNativeFunctionInfo &info, unique_ptr<FunctionData> bind, vector<LogicalType> types,
	                       vector<Identifier> names, bool ignore_errors)
	    : info(info), decode_bind(std::move(bind)), types(std::move(types)), names(std::move(names)),
	      ignore_errors(ignore_errors) {
	}
	static unique_ptr<MultiFileReaderInterface> CreateInterface(ClientContext &) {
		throw InternalException("PDF multi-file binding requires its extraction descriptor");
	}
	unique_ptr<MultiFileReaderInterface> Copy() override {
		return make_uniq<PdfNativeMultiFileInfo>(info, nullptr, types, names, ignore_errors);
	}
	unique_ptr<BaseFileReaderOptions> InitializeOptions(ClientContext &, optional_ptr<TableFunctionInfo>) override {
		return make_uniq<BaseFileReaderOptions>();
	}
	bool ParseCopyOption(ClientContext &, const Identifier &, const vector<Value> &, BaseFileReaderOptions &,
	                     vector<Identifier> &, vector<LogicalType> &) override {
		return false;
	}
	bool ParseOption(ClientContext &, const Identifier &, const Value &, MultiFileOptions &,
	                 BaseFileReaderOptions &) override {
		return true;
	}
	unique_ptr<TableFunctionData> InitializeBindData(MultiFileBindData &, unique_ptr<BaseFileReaderOptions>) override {
		return make_uniq<PdfNativeBindData>(info, std::move(decode_bind), types, names, ignore_errors);
	}
	void BindReader(ClientContext &, vector<LogicalType> &return_types, vector<Identifier> &return_names,
	                MultiFileBindData &) override {
		return_types = types;
		return_names = names;
	}
	optional_idx MaxThreads(ClientContext &context, const MultiFileBindData &, const MultiFileGlobalState &,
	                        FileExpandResult) override {
		return TaskScheduler::GetScheduler(context).NumberOfThreads();
	}
	unique_ptr<GlobalTableFunctionState> InitializeGlobalState(ClientContext &, MultiFileBindData &,
	                                                           MultiFileGlobalState &) override {
		return make_uniq<GlobalTableFunctionState>();
	}
	unique_ptr<LocalTableFunctionState> InitializeLocalState(ClientContext &, GlobalTableFunctionState &) override {
		return make_uniq<PdfNativeLocalState>();
	}
	bool SupportsReadAhead(const MultiFileBindData &) const override {
		return true;
	}
	shared_ptr<BaseFileReader> CreateReader(ClientContext &context, GlobalTableFunctionState &, BaseUnionData &file,
	                                        const MultiFileBindData &bind) override {
		return make_shared_ptr<PdfNativeFileReader>(context, file.file, bind.bind_data->Cast<PdfNativeBindData>());
	}
	shared_ptr<BaseFileReader> CreateReader(ClientContext &context, GlobalTableFunctionState &,
	                                        const OpenFileInfo &file, idx_t, const MultiFileBindData &bind) override {
		return make_shared_ptr<PdfNativeFileReader>(context, file, bind.bind_data->Cast<PdfNativeBindData>());
	}

private:
	const PdfNativeFunctionInfo &info;
	unique_ptr<FunctionData> decode_bind;
	vector<LogicalType> types;
	vector<Identifier> names;
	bool ignore_errors;
};

TableFunction MakeNativePdfReader(shared_ptr<PdfNativeFunctionInfo> info) {
	MultiFileFunction<PdfNativeMultiFileInfo> native(info->decode.name,
	                                                 MultiFileReader::MultiFileParameters::ALLOW_EMPTY_ONLY);
	native.GetSignature() = info->decode.GetSignature();
	native.function_info = info;
	native.bind = [](ClientContext &context, TableFunctionBindInput &input, vector<LogicalType> &types,
	                 vector<Identifier> &names) -> unique_ptr<FunctionData> {
		CheckNoNullArguments(input);
		auto &info = input.info->Cast<PdfNativeFunctionInfo>();
		auto decode_bind = info.decode.bind(context, input, types, names);
		vector<OpenFileInfo> paths;
		for (auto &path : info.take_files(*decode_bind)) {
			paths.emplace_back(std::move(path));
		}
		auto multi_file_interface =
		    make_uniq<PdfNativeMultiFileInfo>(info, std::move(decode_bind), types, names, IgnoresErrors(input));
		MultiFileOptions options;
		options.auto_detect_hive_partitioning = false;
		return MultiFileFunction<PdfNativeMultiFileInfo>::MultiFileBindInternal(
		    context, MultiFileReader::Create(input.table_function),
		    make_shared_ptr<SimpleMultiFileList>(std::move(paths)), types, names, std::move(options),
		    make_uniq<BaseFileReaderOptions>(), std::move(multi_file_interface));
	};
	return native;
}

} // namespace pdf
} // namespace duckdb
