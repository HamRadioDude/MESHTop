// MESHtop on Linux: the companion radio link (replaces device/ble_radio.cpp).
//
// This first version talks to a MeshCore companion radio running USB (serial) firmware, plugged into
// a USB port: a Heltec V3, a RAK, a T-Beam... Bluetooth (BlueZ) comes later and will feed the same
// events. Everything above this file (companion.cpp's protocol, the UI) is the panel's own code: this
// only carries whole frames between it and the radio.
//
// MeshCore's USB framing (its ArduinoSerialInterface): every frame is a start byte, a 2-byte length
// (low byte first), then that many bytes. We send '<' frames; the radio sends '>' frames.
//
// Which port: MESHTOP_RADIO=/dev/ttyUSB0 (or the panel's "Radio name" setting, when it starts with
// /dev/), else the first of /dev/serial/by-id/*, /dev/ttyACM*, /dev/ttyUSB*. The account running
// MESHtop needs to be in the "dialout" group to open it.
#include "device/ble_radio.h"

#include <dirent.h>
#include <fcntl.h>
#include <poll.h>
#include <termios.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <thread>

#include <Arduino.h>

namespace bleradio {

static constexpr size_t MAX_FRAME = 176;  // MeshCore's MAX_FRAME_SIZE (172 + 4 for region transport codes)

// ---- radio -> UI events, and UI -> radio frames. The UI thread polls/writes; the radio thread does
// all the serial work, so the UI never waits on the port.
static std::mutex qMtx;
static std::deque<Event *> evQ;
static std::deque<std::vector<uint8_t>> wrQ;
static std::atomic<uint32_t> dropped{0};

static void post(Event *e) {
  std::lock_guard<std::mutex> g(qMtx);
  if (evQ.size() >= 256) {  // a sync burst from the radio fits; more means the UI has stalled
    delete e;
    dropped++;
    return;
  }
  evQ.push_back(e);
}
static void status(st::RadioState s, const std::string &t) {
  Event *e = new Event();
  e->type = BE_STATUS;
  e->state = s;
  e->text = t;
  post(e);
}
bool poll(Event *&e) {
  std::lock_guard<std::mutex> g(qMtx);
  if (evQ.empty()) return false;
  e = evQ.front();
  evQ.pop_front();
  return true;
}
uint32_t droppedFrames() { return dropped; }
void write(const std::vector<uint8_t> &f) {
  if (f.empty() || f.size() > MAX_FRAME) return;  // the radio would truncate it anyway
  std::lock_guard<std::mutex> g(qMtx);
  if (wrQ.size() < 32) wrQ.push_back(f);
}

// ---- settings from the UI (the PIN only matters for Bluetooth)
static std::mutex cfgMtx;
static bool enabled = false;
static std::string nameSetting;
static std::atomic<bool> reopen{false};

void configure(bool on, uint32_t, const std::string &name) {
  std::lock_guard<std::mutex> g(cfgMtx);
  if (name != nameSetting) reopen = true;
  enabled = on;
  nameSetting = name;
}
void forget() { reopen = true; }  // nothing is paired over USB: just start over with the port

// ---- finding and opening the port
static std::vector<std::string> listDir(const std::string &dir, const std::string &prefix) {
  std::vector<std::string> out;
  if (DIR *d = opendir(dir.c_str())) {
    while (dirent *e = readdir(d))
      if (e->d_name[0] != '.' && strncmp(e->d_name, prefix.c_str(), prefix.size()) == 0) out.push_back(dir + "/" + e->d_name);
    closedir(d);
  }
  std::sort(out.begin(), out.end());
  return out;
}
static std::string findPort(const std::string &setting) {
  if (const char *env = getenv("MESHTOP_RADIO"); env && *env) return env;
  if (setting.rfind("/dev/", 0) == 0) return setting;
  // by-id names stay the same whichever USB port the radio is in, and say what the device is
  for (auto &p : listDir("/dev/serial/by-id", "")) return p;
  for (auto &p : listDir("/dev", "ttyACM")) return p;
  for (auto &p : listDir("/dev", "ttyUSB")) return p;
  return "";
}
static std::string shortName(const std::string &port) {
  std::string n = port.substr(port.rfind('/') + 1);
  if (n.rfind("usb-", 0) == 0) n = n.substr(4);  // "usb-Silicon_Labs_CP2102_..." -> "Silicon_Labs_CP2102_..."
  size_t cut = n.find("-if0");
  return cut == std::string::npos ? n : n.substr(0, cut);
}
// Raw bytes, 115200 baud, 8N1, no flow control, no echo or line handling.
static int openPort(const std::string &port, std::string &err) {
  int fd = open(port.c_str(), O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
  if (fd < 0) {
    err = errno == EACCES ? "no permission to open " + port + " (add this account to the dialout group)" : port + ": " + strerror(errno);
    return -1;
  }
  termios t{};
  if (tcgetattr(fd, &t) != 0) {
    err = port + " isn't a serial port";
    close(fd);
    return -1;
  }
  cfmakeraw(&t);
  cfsetispeed(&t, B115200);
  cfsetospeed(&t, B115200);
  t.c_cflag |= CLOCAL | CREAD;
  t.c_cflag &= ~(CRTSCTS | CSTOPB);
  t.c_cc[VMIN] = 0;
  t.c_cc[VTIME] = 0;
  if (tcsetattr(fd, TCSANOW, &t) != 0) {
    err = port + ": can't set the serial settings";
    close(fd);
    return -1;
  }
  return fd;
}
// Send one frame: '<', length (low byte first), the bytes. A full USB buffer waits briefly, never long.
static bool sendFrame(int fd, const std::vector<uint8_t> &f) {
  std::vector<uint8_t> out = {'<', (uint8_t)(f.size() & 0xFF), (uint8_t)(f.size() >> 8)};
  out.insert(out.end(), f.begin(), f.end());
  size_t at = 0;
  uint32_t t0 = millis();
  while (at < out.size()) {
    ssize_t w = ::write(fd, out.data() + at, out.size() - at);
    if (w > 0) {
      at += (size_t)w;
      continue;
    }
    if (w < 0 && errno != EAGAIN && errno != EINTR) return false;
    if (millis() - t0 > 2000) return false;
    pollfd p{fd, POLLOUT, 0};
    ::poll(&p, 1, 50);
  }
  return true;
}

// ---- the radio thread
static void task() {
  int fd = -1;
  std::string port, name;
  bool wasOn = false;
  uint32_t retryAt = 0;
  // the incoming frame being assembled: waiting for '>', then 2 length bytes, then the payload
  int stage = 0;
  size_t want = 0;
  std::vector<uint8_t> frame;
  // for the log: is the radio answering at all? (the panel's own code logs very little)
  uint32_t openedAt = 0, frames = 0, rawBytes = 0;
  bool warned = false;

  auto hangUp = [&](const std::string &why) {
    if (fd >= 0) close(fd);
    fd = -1;
    stage = 0;
    Event *e = new Event();
    e->type = BE_DISCONNECTED;
    e->text = why;
    post(e);
    retryAt = millis() + 2000;
  };

  for (;;) {
    bool on;
    std::string setting;
    {
      std::lock_guard<std::mutex> g(cfgMtx);
      on = enabled;
      setting = nameSetting;
    }
    if (reopen.exchange(false) && fd >= 0) hangUp("starting over");
    if (!on) {
      if (fd >= 0) {
        close(fd);
        fd = -1;
      }
      if (wasOn) status(st::R_OFF, "Radio off");
      wasOn = false;
      delay(300);
      continue;
    }
    wasOn = true;

    if (fd < 0) {
      if ((int32_t)(millis() - retryAt) < 0) {
        delay(100);
        continue;
      }
      port = findPort(setting);
      if (port.empty()) {
        status(st::R_SCANNING, "No USB radio found. Plug in a MeshCore radio with companion USB firmware.");
        retryAt = millis() + 3000;
        continue;
      }
      name = shortName(port);
      status(st::R_CONNECTING, "Opening " + name + "...");
      std::string err;
      fd = openPort(port, err);
      if (fd < 0) {
        Serial.printf("[radio] %s\n", err.c_str());
        status(st::R_ERROR, "Can't open the radio: " + err);
        retryAt = millis() + 5000;
        continue;
      }
      // Opening the port resets most ESP32 boards (the Heltec V3 among them): give the radio time to
      // start, then drop whatever it printed while booting, so the first frames reach a radio that's up.
      Serial.printf("[radio] opened %s\n", port.c_str());
      delay(2500);
      tcflush(fd, TCIOFLUSH);
      {
        std::lock_guard<std::mutex> g(qMtx);
        wrQ.clear();  // anything queued for the previous connection is stale
      }
      stage = 0;
      openedAt = millis();
      frames = rawBytes = 0;
      warned = false;
      Event *e = new Event();
      e->type = BE_CONNECTED;
      e->text = name;
      post(e);
    }
    if (!frames && !warned && millis() - openedAt > 10000) {
      warned = true;
      Serial.printf("[radio] no answer from %s after 10 s (%u bytes received, none of them a MeshCore frame). "
                    "Is it running companion USB firmware (not BLE or repeater)?\n",
                    port.c_str(), (unsigned)rawBytes);
    }

    // frames the UI wants sent
    for (;;) {
      std::vector<uint8_t> f;
      {
        std::lock_guard<std::mutex> g(qMtx);
        if (wrQ.empty()) break;
        f = std::move(wrQ.front());
        wrQ.pop_front();
      }
      if (!sendFrame(fd, f)) {
        Serial.printf("[radio] write to %s failed: %s\n", port.c_str(), strerror(errno));
        hangUp("write failed");
        break;
      }
    }
    if (fd < 0) continue;

    // whatever the radio sent; a port that's gone (unplugged) shows up as an error or hang-up here
    pollfd p{fd, POLLIN, 0};
    int pr = ::poll(&p, 1, 10);
    if (pr < 0 && errno != EINTR) {
      hangUp("poll failed");
      continue;
    }
    if (pr <= 0) continue;
    if (p.revents & (POLLERR | POLLHUP | POLLNVAL)) {
      Serial.printf("[radio] %s went away (unplugged?)\n", port.c_str());
      hangUp("unplugged");
      continue;
    }
    uint8_t buf[512];
    ssize_t n = read(fd, buf, sizeof buf);
    if (n < 0 && (errno == EAGAIN || errno == EINTR)) continue;
    if (n <= 0) {
      Serial.printf("[radio] %s went away (unplugged?)\n", port.c_str());
      hangUp("unplugged");
      continue;
    }
    rawBytes += (uint32_t)n;
    for (ssize_t i = 0; i < n; i++) {
      uint8_t c = buf[i];
      switch (stage) {
        case 0:  // anything before a '>' (boot messages, noise) is skipped
          if (c == '>') stage = 1;
          break;
        case 1:
          want = c;
          stage = 2;
          break;
        case 2:
          want |= (size_t)c << 8;
          frame.clear();
          // an impossible length means we latched onto a stray '>': look for the next one
          stage = want > 0 && want <= MAX_FRAME ? 3 : 0;
          break;
        default:
          frame.push_back(c);
          if (frame.size() == want) {
            if (!frames++)
              Serial.printf("[radio] %s is answering (first reply after %u ms, code %u)\n", name.c_str(),
                            (unsigned)(millis() - openedAt), (unsigned)frame[0]);
            Event *e = new Event();
            e->type = BE_FRAME;
            e->data = frame;
            post(e);
            stage = 0;
          }
      }
    }
  }
}

void start() { std::thread(task).detach(); }

}  // namespace bleradio
