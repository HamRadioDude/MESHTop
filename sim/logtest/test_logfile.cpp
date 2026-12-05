// Test of the log buffer (src/device/logfile.cpp) on a computer, with stand-ins for the panel's libraries:
//   mkdir -p /tmp/lf && cp src/device/logfile.* /tmp/lf/ && g++ -std=c++20 -Isim/logtest -I/tmp/lf sim/logtest/test_logfile.cpp /tmp/lf/logfile.cpp -o /tmp/lf/t && /tmp/lf/t
// (from a copy, because src/device has a limits.h of its own)
#include "logfile.h"
#include <cassert>
#include <ctime>
uint32_t fakeMs = 67000;
RealPort Serial;
static time_t fakeT = 0;
extern "C" time_t time(time_t *t) { if (t) *t = fakeT; return fakeT; }
int main() {
  using namespace logfile;
  const char *d; size_t n, lost;
  assert(!take(d, n, lost));
  tee.println("\nMESHtop v3.1.49");
  tee.print("[a] half");
  tee.print(" line\n");
  assert(Serial.got == "\nMESHtop v3.1.49\r\n[a] half line\n");       // the USB port gets exactly what it got before
  assert(due(fakeMs + 6000) && !due(fakeMs));
  assert(take(d, n, lost) && lost == 0);
  std::string s(d, n);
  printf("%s", s.c_str());
  assert(s == "\n+00:01:07 MESHtop v3.1.49\n+00:01:07 [a] half line\n");  // stamped per line, no \r, blank line left blank
  fakeT = 1796466190; setenv("TZ", "UTC", 1); tzset();
  tee.print("[b] clock set\n");
  assert(take(d, n, lost)); s.assign(d, n); printf("%s", s.c_str());
  assert(s.size() == 15 + 14 && s[2] == '-' && s.substr(15) == "[b] clock set\n");
  // overflow: the card not keeping up loses lines but never blocks or overruns
  std::string big(1000, 'x'); big += "\n";
  for (int i = 0; i < 100; i++) tee.print(big.c_str());
  assert(take(d, n, lost)); assert(n < BUF && lost > 60000 && n > BUF - 1100);
  printf("kept %zu, lost %zu\n", n, lost);
  tee.print("after\n"); assert(take(d, n, lost) && lost == 0 && std::string(d, n).substr(15) == "after\n");
  // switched off: nothing kept, what was waiting is dropped
  tee.print("x\n"); wanted(false); assert(!take(d, n, lost)); tee.print("y\n"); assert(!take(d, n, lost));
  wanted(true); cardThere(false); tee.print("z\n"); assert(!take(d, n, lost) && !keeping());
  cardThere(true); askFlush(); assert(due(fakeMs)); uint32_t c = flushCount(); take(d, n, lost); flushed(); assert(flushCount() == c + 1 && !due(fakeMs));
  puts("logfile host test ok");
}
