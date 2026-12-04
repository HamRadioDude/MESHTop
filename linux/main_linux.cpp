// MESHtop on Linux: runs src/main.cpp (the panel's own setup() and loop(), unchanged) on a normal
// computer, a Raspberry Pi for example. This file adds what the ESP32's Arduino core provided.
#include <Arduino.h>
#include <WiFi.h>
#include <esp_heap_caps.h>

#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <csignal>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <string>
#include <thread>

#include "paths.h"
#include "radio_link.h"

SerialPort Serial;
EspClass ESP;
WiFiClass WiFi;

static const auto t0 = std::chrono::steady_clock::now();
uint32_t millis() {
  return (uint32_t)std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
}
void delay(uint32_t ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

size_t heap_caps_get_free_size(unsigned) {  // MemAvailable, for the log lines main.cpp prints
  std::ifstream f("/proc/meminfo");
  std::string k;
  size_t v = 0;
  while (f >> k >> v) {
    if (k == "MemAvailable:") return v * 1024;
    f.ignore(256, '\n');
  }
  return 0;
}

// main.cpp moves the ESP32's TLS buffers to PSRAM with this; nothing to do here
extern "C" int mbedtls_platform_set_calloc_free(void *(*)(size_t, size_t), void (*)(void *)) { return 0; }

namespace lx {
const std::string &dataDir() {
  static const std::string dir = [] {
    std::string d;
    if (const char *e = getenv("MESHTOP_DATA"); e && *e) d = e;
    else if (const char *x = getenv("XDG_DATA_HOME"); x && *x) d = std::string(x) + "/meshtop";
    else if (const char *h = getenv("HOME"); h && *h) d = std::string(h) + "/.local/share/meshtop";
    else d = "/var/lib/meshtop";
    while (d.size() > 1 && d.back() == '/') d.pop_back();
    makeParents(d + "/x");
    return d;
  }();
  return dir;
}
void makeParents(const std::string &path) {
  for (size_t i = 1; i < path.size(); i++)
    if (path[i] == '/') mkdir(path.substr(0, i).c_str(), 0755);  // EEXIST is fine
}
int httpPort() {
  const char *p = getenv("MESHTOP_PORT");
  int n = p ? atoi(p) : 0;
  return n > 0 && n < 65536 ? n : 8080;
}
// Settings are already on disk (each save writes its file), so a quick exit loses nothing, but the radio
// link is closed first: BlueZ keeps a Bluetooth link up after the program that made it has gone, and a
// connected radio doesn't advertise, so the next start couldn't find it. That takes as long as BlueZ
// takes to answer (moments, normally); 4 s at most, so stopping the service never hangs.
void quit(int code) {
  if (!bleradio::stop(4000)) Serial.println("[linux] the radio link didn't close within 4 s: quitting anyway");
  fflush(stdout);
  std::_Exit(code);
}
}  // namespace lx

void EspClass::restart() { lx::quit(3); }  // as before; pi/meshtop.service starts MESHtop again on any exit

void setup();
void loop();

int main() {
  // A network peer that hangs up mid-reply must not kill the program: by default Linux ends a process
  // that writes to a closed connection (SIGPIPE). Our own sends already ask not to be signalled; this
  // covers every library too. Writes then just fail, and the code handles that.
  signal(SIGPIPE, SIG_IGN);
  setvbuf(stdout, nullptr, _IOLBF, 0);  // one log line at a time, so journald sees each as it happens
  printf("[linux] data folder %s\n", lx::dataDir().c_str());
  if (access(lx::dataDir().c_str(), W_OK) != 0)  // maps, chats and settings would all silently not save
    printf("[linux] WARNING: can't write to the data folder (%s); set MESHTOP_DATA to a folder you own\n", strerror(errno));
  setup();
  for (;;) loop();
}
