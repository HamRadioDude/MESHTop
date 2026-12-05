#include "logfile.h"

#include <atomic>
#include <time.h>

#include <esp_heap_caps.h>
#include <freertos/FreeRTOS.h>

// NOT serial_log.h here: `Serial` below is the real port.

namespace logfile {

Tee tee;

static portMUX_TYPE mux = portMUX_INITIALIZER_UNLOCKED;
static char *cur = nullptr, *back = nullptr;  // PSRAM
static size_t len = 0, lostBytes = 0;
static bool lineStart = true;
static std::atomic<bool> want{true}, card{true}, ask{false}, noRoom{false};
static std::atomic<uint32_t> lastTake{0}, done{0};

bool keeping() { return want && card && !noRoom; }
void wanted(bool on) {
  want = on;
  if (!on) {
    portENTER_CRITICAL(&mux);
    len = 0;
    lostBytes = 0;
    lineStart = true;
    portEXIT_CRITICAL(&mux);
  }
}
void cardThere(bool ok) {
  card = ok;
  if (!ok) {  // nothing to write it to: drop what was kept since start-up
    portENTER_CRITICAL(&mux);
    len = 0;
    lostBytes = 0;
    lineStart = true;
    portEXIT_CRITICAL(&mux);
  }
}

// "12-05 04:23:10 " once the clock is set, "+00:01:07 " (time since start) before that.
static int stamp(char *b, size_t cap) {
  time_t t = time(nullptr);
  if (t > 1700000000) {
    struct tm tm;
    localtime_r(&t, &tm);
    return snprintf(b, cap, "%02d-%02d %02d:%02d:%02d ", tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec);
  }
  uint32_t s = millis() / 1000;
  return snprintf(b, cap, "+%02u:%02u:%02u ", (unsigned)(s / 3600), (unsigned)(s / 60 % 60), (unsigned)(s % 60));
}

void add(const uint8_t *b, size_t n) {
  if (!n || !keeping()) return;
  if (!cur) {  // first line: get the two buffers. Not from internal RAM, ever: without PSRAM to spare there is no log file.
    char *a = (char *)heap_caps_malloc(BUF, MALLOC_CAP_SPIRAM), *c = (char *)heap_caps_malloc(BUF, MALLOC_CAP_SPIRAM);
    portENTER_CRITICAL(&mux);
    bool mine = !cur && a && c;
    if (mine) cur = a, back = c;
    portEXIT_CRITICAL(&mux);
    if (!mine) {
      if (a) heap_caps_free(a);
      if (c) heap_caps_free(c);
      if (!cur) {
        noRoom = true;
        return;
      }
    }
  }
  char st[24];
  int sl = stamp(st, sizeof st);
  portENTER_CRITICAL(&mux);
  for (size_t i = 0; i < n; i++) {
    char c = (char)b[i];
    if (c == '\r') continue;
    if (len + (lineStart ? (size_t)sl : 0) + 1 >= BUF) {  // the card has not kept up: say how much went missing, don't block
      lostBytes += n - i;
      lineStart = true;  // what comes next starts a line of its own, with its time
      break;
    }
    if (lineStart && c != '\n') {
      memcpy(cur + len, st, sl);
      len += sl;
    }
    cur[len++] = c;
    lineStart = c == '\n';
  }
  portEXIT_CRITICAL(&mux);
}

bool take(const char *&data, size_t &n, size_t &lost) {
  lastTake = millis();
  ask = false;
  if (!cur) return false;
  portENTER_CRITICAL(&mux);
  char *t = cur;
  cur = back;
  back = t;
  n = len;
  lost = lostBytes;
  len = 0;
  lostBytes = 0;
  portEXIT_CRITICAL(&mux);
  data = back;
  return n > 0 || lost > 0;
}
bool due(uint32_t nowMs) {
  if (ask) return true;  // even with nothing waiting: the settings page is waiting to hear it is done
  if (!cur || !len) return false;
  return len > BUF / 2 || nowMs - lastTake > 5000;
}
void askFlush() { ask = true; }
uint32_t flushCount() { return done; }
void flushed() { done++; }

void Tee::begin(unsigned long baud) { Serial.begin(baud); }
void Tee::setTxBufferSize(size_t n) {
#if CONFIG_IDF_TARGET_ESP32P4
  Serial.setTxBufferSize(n);
#else
  (void)n;
#endif
}
size_t Tee::write(const uint8_t *b, size_t n) {
  size_t r = Serial.write(b, n);
  add(b, n);
  return r;
}

}  // namespace logfile
