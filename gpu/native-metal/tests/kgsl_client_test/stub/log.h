// SPDX-License-Identifier: GPL-3.0-or-later
// Stand-in for kernel/log.h in the standalone KGSL client test.
#pragma once
#include <cstdarg>
#include <cstdio>

inline void logf(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
  fputc('\n', stderr);
}
