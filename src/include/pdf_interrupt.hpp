// Lets the sources that do not see DuckDB stop when the user cancels the query.
//
// Standard library only; see qpdf_ops.hpp for why.
#pragma once

#include <functional>

namespace pdf_interrupt {

// While it lives, Check runs `check` on this thread. `check` throws to stop the query.
class Scope {
public:
	explicit Scope(std::function<void()> check);
	~Scope();
	Scope(const Scope &) = delete;
	Scope &operator=(const Scope &) = delete;

private:
	friend void Check();
	std::function<void()> check;
	Scope *previous;
};

// Throws when the query on this thread was cancelled. Call it between pages, files and
// other steps that can take long.
void Check();

// The same for a callback of a library that no exception may pass through.
bool IsCancelled();

} // namespace pdf_interrupt
