// MESHtop on Linux: the kernel's random numbers (private channel keys, the Messages page PIN).
#pragma once
#include <cstddef>
#include <cstdint>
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
inline uint32_t esp_random() {  // the Messages PIN and its browser cookie
  uint32_t v;
  esp_fill_random(&v, sizeof v);
  return v;
}
