// MESHtop on Linux: esp_rom_printf, which main.cpp uses where the panel can't call the normal printf
// (inside the allocator). Here it is plain printf to the log.
#pragma once
#include <cstdarg>
#include <cstdio>

__attribute__((format(printf, 1, 2))) inline int esp_rom_printf(const char *fmt, ...) {
  va_list a;
  va_start(a, fmt);
  int n = vfprintf(stdout, fmt, a);
  va_end(a);
  fflush(stdout);
  return n;
}
