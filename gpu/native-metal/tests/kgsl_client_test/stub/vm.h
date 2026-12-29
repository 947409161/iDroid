// SPDX-License-Identifier: GPL-3.0-or-later
// Stand-in for kernel/vm.h in the standalone KGSL client test: the "guest" address
// space is just this process's, with ordinary private mappings.
#pragma once
#include <cstdint>
#include <sys/mman.h>

namespace idroid::vm {

inline uint64_t allocate(uint64_t len) {
  void* p = ::mmap(nullptr, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  return p == MAP_FAILED ? 0 : reinterpret_cast<uint64_t>(p);
}

inline void release(uint64_t addr, uint64_t len) {
  if (addr) ::munmap(reinterpret_cast<void*>(addr), len);
}

// In the test every address handed to BO_IMPORT is a real mapping here.
inline bool is_free(uint64_t, uint64_t) { return false; }

}  // namespace idroid::vm
