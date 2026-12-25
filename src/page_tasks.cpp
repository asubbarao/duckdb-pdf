// Work of one function call on several threads.
#include "page_tasks.hpp"

#include "duckdb/parallel/task_executor.hpp"

namespace duckdb {
namespace pdf {

class PageTask : public BaseExecutorTask {
public:
	PageTask(TaskExecutor &executor, ClientContext &context, const std::function<void()> &work)
	    : BaseExecutorTask(executor), context(context), work(work) {
	}
	void ExecuteTask() override {
		pdf_interrupt::Scope interrupt([this]() {
			context.BlockingInterruptCheck();
			if (executor.HasError()) {
				throw InterruptException();
			}
		});
		MemoryScope memory(context);
		work();
	}

private:
	ClientContext &context;
	const std::function<void()> &work;
};

void RunOnThreads(ClientContext &context, idx_t count, const std::function<void()> &work) {
	TaskExecutor executor(context);
	const idx_t threads = MaxValue<idx_t>(1, TaskScheduler::GetScheduler(context).NumberOfThreads());
	for (idx_t i = 0; i < MinValue(threads, count); i++) {
		executor.ScheduleTask(make_uniq<PageTask>(executor, context, work));
	}
	executor.WorkOnTasks();
}

} // namespace pdf
} // namespace duckdb
