// MESHtop on Linux: the companion radio link (replaces device/ble_radio.cpp).
//
// Two ways to reach a MeshCore companion radio, behind the same bleradio:: functions and events:
//   - USB (radio_serial.cpp): a radio running companion USB firmware, plugged into a USB port.
//   - Bluetooth (radio_ble.cpp): a radio running companion BLE firmware, through BlueZ, as the panel does.
// Everything above this file (companion.cpp's protocol, the UI) is the panel's own code: this only
// carries whole frames between it and the radio.
//
// Which one, decided again each time the link drops (and on each try while none is up):
//   MESHTOP_RADIO=ble          Bluetooth only
//   MESHTOP_RADIO=serial       USB only, on the first USB serial port found
//   MESHTOP_RADIO=/dev/...     USB, that port (as is the "Radio name" setting when it starts with /dev/)
//   (any other MESHTOP_RADIO is logged and ignored)
//   otherwise                  Bluetooth if a Bluetooth radio is paired (radio_addr is saved). If not, a
//                              USB serial port (/dev/serial/by-id/*, /dev/ttyACM*, /dev/ttyUSB*) is tried,
//                              and kept only if it answers like a MeshCore radio within 10 s. One that
//                              doesn't, or can't be opened twice 2 s apart, is skipped until it is
//                              unplugged: a GPS receiver, say, or a BLE radio charging from this computer.
//                              Else Bluetooth.
//                              A port plugged in while Bluetooth is still looking for an unpaired radio
//                              is tried; a connected Bluetooth radio is kept until it drops.
#include <strings.h>
#include <sys/eventfd.h>
#include <sys/stat.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <climits>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <map>
#include <mutex>
#include <thread>

#include <Arduino.h>
#include <Preferences.h>

#include "radio_link.h"

namespace bleradio {

// ---- radio -> UI events, and UI -> radio frames. The UI thread polls/writes; the radio thread does
// all the radio work, so the UI never waits on it.
static std::mutex qMtx;
static std::deque<Event *> evQ;
static std::deque<std::vector<uint8_t>> wrQ;
static std::atomic<uint32_t> dropped{0};     // frames from the radio lost: droppedFrames(), main.cpp's "radio frames lost"
static std::atomic<uint32_t> droppedOut{0};  // frames for the radio lost
static uint32_t refusedRun = 0;              // writes refused in a row because the queue was full (under qMtx)

void post(Event *e) {
  std::lock_guard<std::mutex> g(qMtx);
  if (evQ.size() >= 256) {  // a sync burst from the radio fits; more means the UI has stalled
    delete e;
    dropped++;
    return;
  }
  evQ.push_back(e);
}
void status(st::RadioState s, const std::string &t) {
  Event *e = new Event();
  e->type = BE_STATUS;
  e->state = s;
  e->text = t;
  post(e);
}
void postFrame(const uint8_t *data, size_t len) {
  Event *e = new Event();
  e->type = BE_FRAME;
  e->data.assign(data, data + len);
  post(e);
}
void postLink(EvType type, const std::string &text) {
  Event *e = new Event();
  e->type = type;
  e->text = text;
  post(e);
}
void countDropped() { dropped++; }
void countDroppedWrite() { droppedOut++; }
uint32_t droppedWrites() { return droppedOut; }
bool poll(Event *&e) {
  std::lock_guard<std::mutex> g(qMtx);
  if (evQ.empty()) return false;
  e = evQ.front();
  evQ.pop_front();
  return true;
}
uint32_t droppedFrames() { return dropped; }

// The radio thread's event loop (Bluetooth) sleeps on this; write(), configure(), forget() and stop() wake it.
int wakeFd() {
  static const int fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
  return fd;
}
static void wake() {
  uint64_t one = 1;
  if (wakeFd() >= 0 && ::write(wakeFd(), &one, sizeof one) < 0) {
    // EAGAIN only: the counter is already set, so the loop wakes anyway
  }
}
void drainWake() {
  uint64_t n;
  if (wakeFd() >= 0 && ::read(wakeFd(), &n, sizeof n) < 0) {
    // EAGAIN: nothing was pending
  }
}

void write(const std::vector<uint8_t> &f) {
  if (f.empty()) return;
  if (f.size() > MAX_FRAME) {  // the radio would refuse it: drop it whole and say so, never cut it short
    droppedOut++;
    Serial.printf("[radio] not sending a %u-byte frame: bigger than a MeshCore frame (%u)\n", (unsigned)f.size(), (unsigned)MAX_FRAME);
    return;
  }
  bool full;
  uint32_t refused;
  {
    std::lock_guard<std::mutex> g(qMtx);
    full = wrQ.size() >= 32;  // the radio has stopped taking frames; the link drop will follow
    refused = full ? ++refusedRun : refusedRun;
    if (!full) {
      refusedRun = 0;
      wrQ.push_back(f);
    }
  }
  if (full) {
    droppedOut++;
    // the UI keeps writing while the radio is gone: say it once, then how many when there's room again
    if (refused == 1) Serial.println("[radio] the radio isn't taking frames (32 waiting): dropping new ones until it does");
    return;
  }
  if (refused) Serial.printf("[radio] %u frames for the radio were dropped while it wasn't taking them\n", (unsigned)refused);
  wake();
}
bool takeWrite(std::vector<uint8_t> &f) {
  std::lock_guard<std::mutex> g(qMtx);
  if (wrQ.empty()) return false;
  f = std::move(wrQ.front());
  wrQ.pop_front();
  return true;
}
void clearWrites() {
  std::lock_guard<std::mutex> g(qMtx);
  wrQ.clear();
}

// ---- settings from the UI
static std::mutex cfgMtx;
static Settings cfg;
std::atomic<bool> reopenReq{false};
std::atomic<bool> forgetReq{false};
std::atomic<bool> repairReq{false};
std::atomic<uint32_t> repairAt{0};
uint32_t repairWindowMs = 10 * 60 * 1000;
static bool configured = false;  // under cfgMtx

void configure(bool on, uint32_t pin, const std::string &name) {
  {
    std::lock_guard<std::mutex> g(cfgMtx);
    uint32_t p = pin ? pin : 123456;  // as on the panel: 0 means MeshCore's default PIN
    if (name != cfg.name) reopenReq = true;
    // A new PIN is the user's go-ahead to pair a paired radio again (radio_ble.cpp), stamped now: it
    // lasts repairWindowMs from here. The first call is MESHtop starting with its saved settings, and
    // the same PIN typed again is no change: neither is a go-ahead.
    if (configured && p != cfg.pin) {
      repairAt = millis();  // before the flag: whoever sees the flag sees this time
      repairReq = true;
    }
    configured = true;
    cfg.on = on;
    cfg.pin = p;
    cfg.name = name;
  }
  wake();
}
// No go-ahead (repairReq) is needed: with the radio forgotten, the next pairing is a first pairing.
void forget() {
  forgetReq = true;
  wake();
}
Settings settings() {
  std::lock_guard<std::mutex> g(cfgMtx);
  return cfg;
}

// ---- the remembered Bluetooth radio: same namespace and key as the panel
std::string savedRadio() {
  Preferences p;
  p.begin("scopething", true);
  std::string a = p.isKey("radio_addr") ? p.getString("radio_addr", "").c_str() : "";
  p.end();
  return a;
}
void saveRadio(const std::string &addr) {
  Preferences p;
  p.begin("scopething", false);
  p.putString("radio_addr", addr.c_str());
  p.end();
}
std::string forgetSavedRadio() {
  Preferences p;
  p.begin("scopething", false);
  std::string a = p.isKey("radio_addr") ? p.getString("radio_addr", "").c_str() : "";
  p.remove("radio_addr");
  p.end();
  return a;
}

// ---- USB ports that aren't radios
// Found ports (never ones the user named) that stayed silent or couldn't be opened, by the device node
// itself, so a GPS receiver or a charging BLE radio isn't held forever. Skipped until that node is gone:
// unplugging removes it, and plugging back in makes a new one (new inode), which is tried afresh.
struct Node {
  dev_t rdev;
  ino_t ino;
};
static std::map<std::string, Node> notRadio;  // by real path (radio thread only)
static bool nodeOf(const std::string &port, std::string &real, Node &n) {
  char buf[PATH_MAX];
  struct stat st;
  if (!realpath(port.c_str(), buf) || stat(buf, &st) != 0) return false;
  real = buf;
  n = {st.st_rdev, st.st_ino};
  return true;
}
static void markNotRadio(const std::string &port, const std::string &why) {
  std::string real;
  Node n;
  if (!nodeOf(port, real, n)) return;  // already unplugged
  notRadio[real] = n;
  Serial.printf("[radio] not using %s (%s) until it is unplugged\n", port.c_str(), why.c_str());
}
static bool skipped(const std::string &port) {
  std::string real;
  Node n;
  if (!nodeOf(port, real, n)) return false;
  auto it = notRadio.find(real);
  return it != notRadio.end() && it->second.rdev == n.rdev && it->second.ino == n.ino;
}
// A found port that can't be opened is skipped only when it fails again at least 2 s later: just
// after it is plugged in, udev may not yet have given it the group that lets us open it.
static std::map<std::string, std::pair<Node, uint32_t>> openFailures;  // real path -> the node, and when it first failed
static bool failedAgain(const std::string &port) {
  std::string real;
  Node n;
  if (!nodeOf(port, real, n)) return false;  // gone already: nothing to skip
  auto it = openFailures.find(real);
  if (it == openFailures.end() || it->second.first.rdev != n.rdev || it->second.first.ino != n.ino) {
    openFailures[real] = {n, millis()};  // the first failure of this node
    Serial.printf("[radio] trying %s again in 2 s before skipping it\n", port.c_str());
    return false;
  }
  if (millis() - it->second.second < 2000) return false;
  openFailures.erase(it);
  return true;
}
static void openedFine(const std::string &port) {
  std::string real;
  Node n;
  if (nodeOf(port, real, n)) openFailures.erase(real);
}
static void dropUnplugged() {
  for (auto it = notRadio.begin(); it != notRadio.end();) {
    struct stat st;
    if (stat(it->first.c_str(), &st) == 0 && st.st_rdev == it->second.rdev && st.st_ino == it->second.ino) {
      ++it;
      continue;
    }
    Serial.printf("[radio] %s was unplugged: it will be tried again if it comes back\n", it->first.c_str());
    it = notRadio.erase(it);
  }
}

// ---- which link
struct Choice {
  bool usb = false;
  bool forced = false;  // by MESHTOP_RADIO or a /dev/ radio name, not by what's plugged in
  std::string port;     // USB: the port to open ("" = none found)
  std::string why;
};
static bool sameWord(const std::string &a, const char *b) { return strcasecmp(a.c_str(), b) == 0; }
static Choice choose(const std::string &setting) {
  Choice c;
  const char *env = getenv("MESHTOP_RADIO");
  std::string e = env ? env : "";
  if (sameWord(e, "ble")) {
    c.forced = true;
    c.why = "MESHTOP_RADIO=" + e;
    return c;
  }
  if (sameWord(e, "serial") || e.rfind("/dev/", 0) == 0) {
    c.usb = c.forced = true;
    c.why = "MESHTOP_RADIO=" + e;
    if (e.rfind("/dev/", 0) == 0) c.port = e;
    else
      for (auto &p : serialPorts())
        if (c.port.empty()) c.port = p;
    return c;
  }
  static std::string saidBad;  // say it once per value, not on every check
  if (!e.empty() && e != saidBad) Serial.printf("[radio] ignoring MESHTOP_RADIO=%s: it can be ble, serial or a /dev/ path\n", e.c_str());
  saidBad = e;
  if (setting.rfind("/dev/", 0) == 0) {
    c.usb = c.forced = true;
    c.port = setting;
    c.why = "the radio name setting is " + setting;
    return c;
  }
  if (bluetoothBuilt() && !savedRadio().empty()) {  // stay with the radio you paired; Forget radio to change
    c.why = "a Bluetooth radio is paired";
    return c;
  }
  dropUnplugged();
  bool anySkipped = false;
  for (auto &p : serialPorts()) {
    if (!skipped(p)) {
      c.port = p;
      break;
    }
    anySkipped = true;
  }
  c.usb = !c.port.empty() || !bluetoothBuilt();
  if (!c.port.empty()) c.why = "found " + c.port;
  else if (!bluetoothBuilt()) c.why = "built without Bluetooth";
  else c.why = anySkipped ? "the USB ports here aren't MeshCore radios" : "no USB radio plugged in";
  return c;
}
// Asked by the Bluetooth link while no radio is connected over it: would we use USB now?
static bool usbWanted() { return choose(settings().name).usb; }

// ---- MESHtop quitting. Bluetooth closes its link as it does when the radio is switched off
// (radio_ble.cpp's finish(): Disconnect, StopDiscovery, UnregisterAgent, up to 3 s for BlueZ to answer);
// USB just closes the port. The radio thread then ends, and stop() stops waiting.
std::atomic<bool> stopReq{false};
static std::mutex stopMtx;
static std::condition_variable stopDone;
static bool started = false, ended = false;  // the radio thread (under stopMtx)

bool stop(uint32_t waitMs) {
  stopReq = true;
  wake();
  std::unique_lock<std::mutex> g(stopMtx);
  return stopDone.wait_for(g, std::chrono::milliseconds(waitMs), [] { return !started || ended; });
}

// ---- the radio thread
static void task() {
  bool wasOn = false;
  // The pause before the next try, as a start and a length: comparing against an end time breaks once
  // millis() passes 2^31 (24.8 days), and a kiosk runs for months.
  uint32_t pauseFrom = 0, pauseMs = 0;
  std::string said;                // the last "using ..." line, so the log only says it when it changes
  std::vector<std::string> unpair; // Bluetooth radios Forget dropped while on USB: BlueZ removes them later
  while (!stopReq) {  // runSerial() and runBle() return when they see it too
    Settings s = settings();
    if (forgetReq.exchange(false)) {  // Bluetooth handles its own; this is Forget pressed while on USB
      std::string a = forgetSavedRadio();
      if (!a.empty()) unpair.push_back(a);
    }
    if (!s.on) {
      if (wasOn) status(st::R_OFF, "Radio off");
      wasOn = false;
      delay(300);
      continue;
    }
    wasOn = true;
    if (millis() - pauseFrom < pauseMs) {
      delay(100);
      continue;
    }
    reopenReq = false;
    Choice c = choose(s.name);
    std::string line = std::string(c.usb ? "USB" : "Bluetooth") + " (" + c.why + ")";
    if (line != said) Serial.printf("[radio] using %s\n", line.c_str());
    said = line;
    if (c.usb) {
      if (c.port.empty()) {
        status(st::R_SCANNING, "No USB radio found. Plug in a MeshCore radio with companion USB firmware.");
        pauseMs = 3000;
      } else {
        SerialEnd end = runSerial(c.port, !c.forced);
        if (end.openFailed) {  // check mode only, as notRadio is
          if (failedAgain(c.port)) markNotRadio(c.port, end.why);
        } else {
          if (!c.forced) openedFine(c.port);
          if (end.notRadio) markNotRadio(c.port, end.why);
        }
        pauseMs = end.retryMs;
      }
      pauseFrom = millis();
      // A new PIN typed while on USB isn't a go-ahead for a Bluetooth radio used later: that would be
      // a standing order to hand the PIN to whatever answers at the radio's address.
      if (repairReq.exchange(false)) Serial.println("[radio] the PIN changed while on USB: not a go-ahead to pair a Bluetooth radio again");
    } else {
      runBle(usbWanted, unpair);  // returns when the radio is switched off or USB should take over
      pauseMs = 0;
    }
  }
  {
    std::lock_guard<std::mutex> g(stopMtx);
    ended = true;
  }
  stopDone.notify_all();
}

void start() {
  wakeFd();  // made before the UI thread can race to make it
  {
    std::lock_guard<std::mutex> g(stopMtx);
    started = true;
  }
  std::thread(task).detach();
}

}  // namespace bleradio
