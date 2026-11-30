// MESHtop on Linux: the few Arduino pieces that main.cpp, store.cpp and web.cpp use, so those files
// build unchanged. Only what they need is here; this is not a general Arduino layer.
#pragma once
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#define IRAM_ATTR

uint32_t millis();
void delay(uint32_t ms);

// FreeRTOS task priority: main.cpp raises the screen loop above the panel's network task. On Linux the threads
// are the OS's to schedule, so this does nothing.
inline void vTaskPrioritySet(void *, unsigned) {}

// ---- Serial: the log goes to stdout (journald on a Pi)
struct SerialPort {
  void begin(unsigned long) {}
  void println(const char *s = "") {
    fputs(s, stdout);
    fputc('\n', stdout);
    fflush(stdout);
  }
  __attribute__((format(printf, 2, 3))) void printf(const char *fmt, ...) {
    va_list a;
    va_start(a, fmt);
    vfprintf(stdout, fmt, a);
    va_end(a);
    fflush(stdout);
  }
};
extern SerialPort Serial;

// ---- ESP.restart(): leave, and let systemd start us again
struct EspClass {
  [[noreturn]] void restart() {
    fflush(stdout);
    std::_Exit(3);
  }
};
extern EspClass ESP;

// ---- Arduino's String, as far as web.cpp uses it
class String {
 public:
  String() {}
  String(const char *s) : s_(s ? s : "") {}
  String(const std::string &s) : s_(s) {}
  String(char c) : s_(1, c) {}
  String(int v) : s_(std::to_string(v)) {}
  String(unsigned v) : s_(std::to_string(v)) {}
  String(long v) : s_(std::to_string(v)) {}
  String(unsigned long v) : s_(std::to_string(v)) {}
  const char *c_str() const { return s_.c_str(); }
  size_t length() const { return s_.size(); }
  void reserve(size_t n) { s_.reserve(n); }
  long toInt() const { return strtol(s_.c_str(), nullptr, 10); }
  bool isEmpty() const { return s_.empty(); }
  const std::string &str() const { return s_; }
  String &operator+=(const String &o) { s_ += o.s_; return *this; }
  String &operator+=(const char *o) { s_ += o ? o : ""; return *this; }
  String &operator+=(const std::string &o) { s_ += o; return *this; }
  String &operator+=(char c) { s_ += c; return *this; }
  String &operator+=(int v) { s_ += std::to_string(v); return *this; }
  bool operator==(const char *o) const { return s_ == (o ? o : ""); }

 private:
  std::string s_;
};
inline String operator+(const String &a, const String &b) { String r(a); r += b; return r; }
inline String operator+(const String &a, const char *b) { String r(a); r += b; return r; }
inline String operator+(const char *a, const String &b) { String r(a); r += b; return r; }
inline String operator+(const String &a, const std::string &b) { String r(a); r += b; return r; }
inline String operator+(const std::string &a, const String &b) { String r(a); r += b; return r; }
inline String operator+(const String &a, char b) { String r(a); r += b; return r; }
inline String operator+(const String &a, int b) { String r(a); r += b; return r; }
