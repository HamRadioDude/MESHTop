// MESHtop on Linux: the kernel's random numbers (used for private channel keys).
#pragma once
#include <cstddef>
#include <sys/random.h>

inline void esp_fill_random(void *buf, size_t n) {
  unsigned char *p = (unsigned char *)buf;
  while (n) {
    ssize_t got = getrandom(p, n, 0);
    if (got <= 0) continue;
    p += got;
    n -= (size_t)got;
  }
}
