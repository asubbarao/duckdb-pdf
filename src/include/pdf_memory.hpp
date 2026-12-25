// Lets the sources that do not see DuckDB count their memory against memory_limit.
//
// Standard library only; see qpdf_ops.hpp for why.
#pragma once

#include <cstddef>
#include <functional>

namespace pdf_memory {

// While it lives, reservations made on this thread go through these. `reserve` throws when
// the memory is not there.
class Scope {
public:
	Scope(std::function<void(size_t)> reserve, std::function<void(size_t)> release);
	~Scope();
	Scope(const Scope &) = delete;
	Scope &operator=(const Scope &) = delete;

private:
	friend class Reservation;
	std::function<void(size_t)> reserve;
	std::function<void(size_t)> release;
	Scope *previous;
};

// Memory held until this is gone, which must be before the scope it was made in ends.
class Reservation {
public:
	Reservation();
	~Reservation();
	Reservation(const Reservation &) = delete;
	Reservation &operator=(const Reservation &) = delete;

	void Add(size_t bytes);
	void Remove(size_t bytes);

private:
	Scope *scope;
	size_t held = 0;
};

} // namespace pdf_memory
