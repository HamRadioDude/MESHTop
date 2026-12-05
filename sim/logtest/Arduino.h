#pragma once
#include <cstdint>
#include <cstddef>
#include <cstring>
#include <cstdio>
#include <string>
extern uint32_t fakeMs;
inline uint32_t millis() { return fakeMs; }
class Print {
 public:
  virtual size_t write(uint8_t) = 0;
  virtual size_t write(const uint8_t *b, size_t n) { for (size_t i = 0; i < n; i++) write(b[i]); return n; }
  size_t print(const char *s) { return write((const uint8_t *)s, strlen(s)); }
  size_t println(const char *s) { return print(s) + print("\r\n"); }
};
struct RealPort { std::string got; void begin(unsigned long) {} size_t write(const uint8_t *b, size_t n) { got.append((const char *)b, n); return n; } };
extern RealPort Serial;
