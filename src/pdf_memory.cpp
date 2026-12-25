// Lets the sources that do not see DuckDB count their memory against memory_limit.
#include "pdf_memory.hpp"

#include <utility>

namespace pdf_memory {

static thread_local Scope *current = nullptr;

Scope::Scope(std::function<void(size_t)> reserve_p, std::function<void(size_t)> release_p)
    : reserve(std::move(reserve_p)), release(std::move(release_p)), previous(current) {
	current = this;
}

Scope::~Scope() {
	current = previous;
}

Reservation::Reservation() : scope(current) {
}

Reservation::~Reservation() {
	Remove(held);
}

void Reservation::Add(size_t bytes) {
	if (scope && bytes > 0) {
		scope->reserve(bytes);
		held += bytes;
	}
}

void Reservation::Remove(size_t bytes) {
	if (scope && bytes > 0) {
		scope->release(bytes);
		held -= bytes;
	}
}

} // namespace pdf_memory
