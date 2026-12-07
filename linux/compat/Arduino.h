// MESHtop on Linux: the few Arduino pieces that main.cpp, store.cpp and web.cpp use, so those files
// build unchanged. Only what they need is here; this is not a general Arduino layer.
#pragma once
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "esp_heap_caps.h"  // heap_caps_malloc() and MALLOC_CAP_*: web.cpp's log download uses them (3.1.49)
#include "esp_random.h"     // esp_random(): the panel's Arduino.h brings it in too

#define IRAM_ATTR

uint32_t millis();
void delay(uint32_t ms);

// FreeRTOS task priority: main.cpp raises the screen loop above the panel's network task. On Linux the threads
// are the OS's to schedule, so this does nothing.
inline void vTaskPrioritySet(void *, unsigned) {}

// The size of the screen task stack (3.1.34). On Linux the screen loop runs on the main thread, whose stack
// the OS sets (8 MB by default), so this does nothing.
#define SET_LOOP_TASK_STACK_SIZE(bytes) static_assert((bytes) > 0, "stack size")
// The [mem] line reports how much stack each FreeRTOS task has left. There are no such tasks here: no handle is
// found, so the line just leaves those numbers out.
typedef void *TaskHandle_t;
inline TaskHandle_t xTaskGetHandle(const char *) { return nullptr; }
inline unsigned uxTaskGetStackHighWaterMark(TaskHandle_t) { return 0; }

// Why the panel started (3.1.49 logs it at start-up). A Linux program isn't reset like a chip, so: unknown.
enum esp_reset_reason_t {
  ESP_RST_UNKNOWN, ESP_RST_POWERON, ESP_RST_EXT, ESP_RST_SW, ESP_RST_PANIC, ESP_RST_INT_WDT, ESP_RST_TASK_WDT,
  ESP_RST_WDT, ESP_RST_DEEPSLEEP, ESP_RST_BROWNOUT, ESP_RST_SDIO, ESP_RST_USB,
};
inline esp_reset_reason_t esp_reset_reason() { return ESP_RST_UNKNOWN; }

// ---- Print: what Serial and the panel's log tee (device/logfile.h, 3.1.49) print through
class Print {
 public:
  virtual ~Print() = default;
  virtual size_t write(uint8_t c) = 0;
  virtual size_t write(const uint8_t *b, size_t n) = 0;
  size_t print(const char *s) { return s ? emit((const uint8_t *)s, strlen(s)) : 0; }
  size_t println(const char *s = "") {
    std::string l = s ? s : "";
    l += '\n';
    return emit((const uint8_t *)l.data(), l.size());
  }
  __attribute__((format(printf, 2, 3))) size_t printf(const char *fmt, ...) {
    char buf[512];
    va_list a, b;
    va_start(a, fmt);
    va_copy(b, a);
    int n = vsnprintf(buf, sizeof buf, fmt, a);
    va_end(a);
    size_t r = 0;
    if (n >= (int)sizeof buf) {
      std::string s((size_t)n, '\0');
      vsnprintf(s.data(), (size_t)n + 1, fmt, b);
      r = emit((const uint8_t *)s.data(), (size_t)n);
    } else if (n > 0) {
      r = emit((const uint8_t *)buf, (size_t)n);
    }
    va_end(b);
    return r;
  }

 protected:
  virtual size_t emit(const uint8_t *b, size_t n) { return write(b, n); }  // where print/println/printf go
};

// ---- Serial: the log goes to stdout (journald on a Pi). Once main_linux.cpp sets `tee`, print/println/printf
// go through the panel's log tee as well, so the log file in the data folder (3.1.49) has Linux's own lines
// too. write() is the plain port: the tee itself prints through it (src/device/logfile.cpp), as on the panel.
struct SerialPort : Print {
  static inline void (*tee)(const uint8_t *b, size_t n) = nullptr;
  void begin(unsigned long) {}
  size_t write(uint8_t c) override { return write(&c, 1); }
  size_t write(const uint8_t *b, size_t n) override {
    fwrite(b, 1, n, stdout);
    fflush(stdout);
    return n;
  }
  using Print::write;

 protected:
  size_t emit(const uint8_t *b, size_t n) override {
    if (tee) tee(b, n);
    else write(b, n);
    return n;
  }
};
extern SerialPort Serial;

// ---- ESP.restart(): leave, and let systemd start us again (main_linux.cpp: lx::quit(), which closes the
// radio link first)
struct EspClass {
  [[noreturn]] void restart();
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
  bool operator==(const String &o) const { return s_ == o.s_; }
  int indexOf(const String &o) const {
    size_t i = s_.find(o.s_);
    return i == std::string::npos ? -1 : (int)i;
  }
  void trim() {
    const char *ws = " \t\r\n\f\v";
    size_t a = s_.find_first_not_of(ws);
    if (a == std::string::npos) s_.clear();
    else s_ = s_.substr(a, s_.find_last_not_of(ws) - a + 1);
  }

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
