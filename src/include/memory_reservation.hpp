// Memory that DuckDB does not allocate itself, counted against memory_limit.
#pragma once

#include "pdf_common.hpp"
#include "duckdb/storage/buffer_manager.hpp"

namespace duckdb {
namespace pdf {

// Holds `size` bytes of the memory limit while it lives. Throws an OutOfMemoryException when
// they are not there, instead of letting the process grow past the limit.
class MemoryReservation {
public:
	MemoryReservation() = default;
	MemoryReservation(ClientContext &context, idx_t size) {
		Reserve(context, size);
	}
	~MemoryReservation() {
		Release();
	}
	MemoryReservation(const MemoryReservation &) = delete;
	MemoryReservation &operator=(const MemoryReservation &) = delete;

	// In place of what it held before.
	void Reserve(ClientContext &context, idx_t wanted) {
		Release();
		manager = &BufferManager::GetBufferManager(context);
		manager->ReserveMemory(wanted);
		size = wanted;
	}
	void Release() {
		if (size > 0) {
			manager->FreeReservedMemory(size);
			size = 0;
		}
	}

private:
	BufferManager *manager = nullptr;
	idx_t size = 0;
};

} // namespace pdf
} // namespace duckdb
