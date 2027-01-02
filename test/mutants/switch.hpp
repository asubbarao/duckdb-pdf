#pragma once
#include <cstdlib>
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>
struct QMState {
	int id = 0;
	unsigned char *hit = nullptr;
	QMState() {
		if (auto e = getenv("QMUT"))
			id = atoi(e);
		if (auto f = getenv("QMUT_COV")) {
			int fd = open(f, O_RDWR | O_CREAT, 0644);
			if (fd >= 0 && ftruncate(fd, 65536) == 0) {
				auto p = mmap(nullptr, 65536, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
				if (p != MAP_FAILED)
					hit = static_cast<unsigned char *>(p);
			}
		}
	}
};
inline QMState &QM() {
	static QMState s;
	return s;
}
// bit 1: value was false, bit 2: value was true / executed
inline bool QMI(int id, bool v) {
	auto &s = QM();
	if (s.hit)
		s.hit[id] |= v ? 2 : 1;
	return s.id == id ? !v : v;
}
inline bool QMS(int id) {
	auto &s = QM();
	if (s.hit)
		s.hit[id] |= 2;
	return s.id != id;
}
