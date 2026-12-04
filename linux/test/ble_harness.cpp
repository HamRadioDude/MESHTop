// Test harness for the radio link: the real link code (ble_linux.cpp, radio_serial.cpp, radio_ble.cpp,
// compat/preferences.cpp) without the UI, driven by test/run_ble_tests.py one command per line on stdin.
// Every event the link posts is printed as an "event ..." line (frames by length only); every command
// ends with one line starting "ok" or "fail".
//
//   configure <0|1> <pin> <radio name, or - for none>
//   forget
//   write <hex>
//   expect <FRAME|CONNECTED|DISCONNECTED|STATUS> <timeout ms> [<state>|*] [text the event must contain]
//   frame <hex> <timeout ms>     the next frame must be exactly these bytes
//   quiet <type> <ms>            no event of that type for that long
//   dropped                      droppedFrames(): frames from the radio lost
//   dropped_out                  frames for the radio lost
//   stop <ms>                    what MESHtop does as it quits: stop(), waiting at most <ms>; answers
//                                "ok stopped in <n> ms" or "ok still running after <n> ms"
//   quit                         leaves at once, without stop(): as MESHtop killed (or before stop()) does
//
// HARNESS_SERIAL_DIR: look for USB radios only in that folder (every entry is a port), not in /dev.
// HARNESS_RFKILL_DIR: read rfkill's switches there, not in /sys/class/rfkill.
// HARNESS_REPAIR_WINDOW_MS: how long a new PIN's go-ahead to pair again lasts (normally 10 min).
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <thread>

#include <Arduino.h>

#include "paths.h"
#include "radio_link.h"

// What main_linux.cpp gives the link code, without the rest of the program. HARNESS_MILLIS_START sets
// where millis() starts, to run the link as if MESHtop had been up for weeks (it wraps after 49.7 days).
SerialPort Serial;
static const auto t0 = std::chrono::steady_clock::now();
static const uint32_t millisStart = getenv("HARNESS_MILLIS_START") ? (uint32_t)strtoul(getenv("HARNESS_MILLIS_START"), nullptr, 0) : 0;
uint32_t millis() {
  return millisStart + (uint32_t)std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
}
void delay(uint32_t ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }
namespace lx {
const std::string &dataDir() {
  static const std::string d = getenv("MESHTOP_DATA") ? getenv("MESHTOP_DATA") : "/tmp/meshtop-ble-test";
  return d;
}
void makeParents(const std::string &path) {
  for (size_t i = 1; i < path.size(); i++)
    if (path[i] == '/') mkdir(path.substr(0, i).c_str(), 0755);
}
}  // namespace lx

static const char *TYPES[] = {"FRAME", "CONNECTED", "DISCONNECTED", "STATUS"};
static const char *STATES[] = {"R_OFF", "R_SCANNING", "R_CONNECTING", "R_PAIRING", "R_SYNCING", "R_READY", "R_ERROR"};

static std::string hex(const std::vector<uint8_t> &d) {
  static const char *h = "0123456789abcdef";
  std::string s;
  for (uint8_t b : d) {
    s += h[b >> 4];
    s += h[b & 15];
  }
  return s;
}
static bool unhex(const std::string &s, std::vector<uint8_t> &out) {
  if (s.size() % 2) return false;
  out.clear();
  for (size_t i = 0; i < s.size(); i += 2) {
    char *end = nullptr;
    std::string byte = s.substr(i, 2);
    long v = strtol(byte.c_str(), &end, 16);
    if (*end) return false;
    out.push_back((uint8_t)v);
  }
  return true;
}
static std::string describe(const bleradio::Event &e) {
  std::string s = std::string(TYPES[e.type]);
  if (e.type == bleradio::BE_STATUS) s += std::string(" ") + (e.state <= st::R_ERROR ? STATES[e.state] : "?");
  if (e.type == bleradio::BE_FRAME) s += " len=" + std::to_string(e.data.size());
  else s += " " + e.text;
  return s;
}
// The next event, printed as it arrives; false when none came before the deadline.
static bool next(bleradio::Event &out, uint32_t until) {
  for (;;) {
    bleradio::Event *e;
    if (bleradio::poll(e)) {
      out = *e;
      delete e;
      printf("event %s\n", describe(out).c_str());
      return true;
    }
    if ((int32_t)(millis() - until) >= 0) return false;
    delay(5);
  }
}
static int typeOf(const std::string &t) {
  for (int i = 0; i < 4; i++)
    if (t == TYPES[i]) return i;
  return -1;
}

int main() {
  setvbuf(stdout, nullptr, _IOLBF, 0);
  if (const char *d = getenv("HARNESS_SERIAL_DIR")) bleradio::serialSearch = {{d, ""}};
  if (const char *d = getenv("HARNESS_RFKILL_DIR")) bleradio::rfkillDir = d;
  if (const char *w = getenv("HARNESS_REPAIR_WINDOW_MS")) bleradio::repairWindowMs = (uint32_t)strtoul(w, nullptr, 0);
  bleradio::start();
  std::string line;
  while (std::getline(std::cin, line)) {
    std::istringstream in(line);
    std::string cmd;
    in >> cmd;
    if (cmd == "configure") {
      int on = 0;
      unsigned long pin = 0;
      std::string name;
      in >> on >> pin >> name;
      bleradio::configure(on != 0, (uint32_t)pin, name == "-" ? "" : name);
      printf("ok\n");
    } else if (cmd == "forget") {
      bleradio::forget();
      printf("ok\n");
    } else if (cmd == "write") {
      std::string h;
      std::vector<uint8_t> f;
      in >> h;
      if (!unhex(h, f)) {
        printf("fail bad hex\n");
        continue;
      }
      bleradio::write(f);
      printf("ok\n");
    } else if (cmd == "expect") {
      std::string type, state, text;
      uint32_t ms = 0;
      in >> type >> ms >> state;
      std::getline(in, text);
      if (!text.empty() && text[0] == ' ') text.erase(0, 1);
      int t = typeOf(type);
      if (t < 0) {
        printf("fail unknown type %s\n", type.c_str());
        continue;
      }
      uint32_t until = millis() + ms;
      bleradio::Event e;
      bool found = false;
      while (!found && next(e, until))
        found = e.type == t && (state.empty() || state == "*" || (e.type == bleradio::BE_STATUS && state == STATES[e.state])) &&
                e.text.find(text) != std::string::npos;
      if (found) printf("ok %s\n", describe(e).c_str());
      else printf("fail no %s %s \"%s\" within %u ms\n", type.c_str(), state.c_str(), text.c_str(), (unsigned)ms);
    } else if (cmd == "frame") {
      std::string h;
      uint32_t ms = 0;
      in >> h >> ms;
      uint32_t until = millis() + ms;
      bleradio::Event e;
      bool got = false;
      while (!got && next(e, until)) got = e.type == bleradio::BE_FRAME;
      if (!got) printf("fail no frame within %u ms\n", (unsigned)ms);
      else if (hex(e.data) != h) printf("fail the frame was %u bytes, not the %u expected, or different bytes\n", (unsigned)e.data.size(), (unsigned)(h.size() / 2));
      else printf("ok frame of %u bytes, exact\n", (unsigned)e.data.size());
    } else if (cmd == "quiet") {
      std::string type;
      uint32_t ms = 0;
      in >> type >> ms;
      int t = typeOf(type);
      uint32_t until = millis() + ms;
      bleradio::Event e;
      bool seen = false;
      while (!seen && next(e, until)) seen = e.type == t;
      if (seen) printf("fail got %s\n", describe(e).c_str());
      else printf("ok no %s for %u ms\n", type.c_str(), (unsigned)ms);
    } else if (cmd == "dropped") {
      printf("ok %u\n", (unsigned)bleradio::droppedFrames());
    } else if (cmd == "dropped_out") {
      printf("ok %u\n", (unsigned)bleradio::droppedWrites());
    } else if (cmd == "stop") {
      uint32_t ms = 0;
      in >> ms;
      uint32_t t = millis();
      bool done = bleradio::stop(ms);
      t = millis() - t;
      if (done) printf("ok stopped in %u ms\n", (unsigned)t);
      else printf("ok still running after %u ms\n", (unsigned)t);
    } else if (cmd == "quit") {
      printf("ok bye\n");
      fflush(stdout);
      _exit(0);  // the radio thread never ends: leave without running destructors under it
    } else {
      printf("fail unknown command %s\n", cmd.c_str());
    }
  }
  fflush(stdout);
  _exit(0);
}
