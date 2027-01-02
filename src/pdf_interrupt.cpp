// Lets the sources that do not see DuckDB stop when the user cancels the query.
#include "pdf_interrupt.hpp"

#include <utility>

namespace pdf_interrupt {

static thread_local Scope *current = nullptr;

Scope::Scope(std::function<void()> check_p) : check(std::move(check_p)), previous(current) {
	current = this;
}

Scope::~Scope() {
	current = previous;
}

void Check() {
	if (current) {
		current->check();
	}
}

bool IsCancelled() {
	try {
		Check();
		return false;
	} catch (...) {
		return true;
	}
}

} // namespace pdf_interrupt
