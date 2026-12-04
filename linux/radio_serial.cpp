// MESHtop on Linux: a MeshCore companion radio running USB (serial) firmware, plugged into a USB port:
// a Heltec V3, a RAK, a T-Beam... (ble_linux.cpp decides when this is used.)
//
// MeshCore's USB framing (its ArduinoSerialInterface): every frame is a start byte, a 2-byte length
// (low byte first), then that many bytes. We send '<' frames; the radio sends '>' frames.
//
// Which port: MESHTOP_RADIO=/dev/ttyUSB0 (or the panel's "Radio name" setting, when it starts with
// /dev/), else one of /dev/serial/by-id/*, /dev/ttyACM*, /dev/ttyUSB*. A port found rather than named
// has to answer like a MeshCore radio to be kept (ble_linux.cpp's choose()). The account running
// MESHtop needs to be in the "dialout" group to open it.
#include <dirent.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/stat.h>
#include <termios.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstring>

#include <Arduino.h>

#include "radio_link.h"

namespace bleradio {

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
// by-id names first: they stay the same whichever USB port the radio is in, and say what the device is
std::vector<std::pair<std::string, std::string>> serialSearch = {{"/dev/serial/by-id", ""}, {"/dev", "ttyACM"}, {"/dev", "ttyUSB"}};
std::vector<std::string> serialPorts() {
  std::vector<std::string> out;
  struct stat st;
  for (auto &w : serialSearch)
    for (auto &p : listDir(w.first, w.second))
      if (stat(p.c_str(), &st) == 0) out.push_back(p);  // a by-id link left behind by a device that's gone isn't a port
  return out;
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

// ---- one connection to the port, from opening it until it ends
SerialEnd runSerial(const std::string &port, bool check) {
  SerialEnd end;
  std::string name = shortName(port);
  status(st::R_CONNECTING, "Opening " + name + "...");
  std::string err;
  int fd = openPort(port, err);
  if (fd < 0) {
    Serial.printf("[radio] %s\n", err.c_str());
    status(st::R_ERROR, "Can't open the radio: " + err);
    if (check) {  // only found, not named: tried once more in 2 s (a port only just plugged in may not
                  // have its group yet), then skipped, so Bluetooth isn't kept waiting for ever
      end.openFailed = true;
      end.why = "can't open it";
      end.retryMs = 2000;
    } else {
      end.retryMs = 5000;
    }
    return end;
  }
  // Opening the port resets most ESP32 boards (the Heltec V3 among them): give the radio time to
  // start, then drop whatever it printed while booting, so the first frames reach a radio that's up.
  Serial.printf("[radio] opened %s\n", port.c_str());
  delay(2500);
  tcflush(fd, TCIOFLUSH);
  clearWrites();  // anything queued for the previous connection is stale
  // the incoming frame being assembled: waiting for '>', then 2 length bytes, then the payload
  int stage = 0;
  size_t want = 0;
  std::vector<uint8_t> frame;
  // for the log: is the radio answering at all? (the panel's own code logs very little)
  uint32_t openedAt = millis(), frames = 0, rawBytes = 0;
  bool warned = false;
  // Said even for a port that is still on trial (check): the companion protocol is the app asking and
  // the radio answering, and the UI asks its first question (companion.cpp's connected()) only on this.
  // A port that isn't a radio is hung up on below, and the UI goes back to "reconnecting".
  postLink(BE_CONNECTED, name);

  auto hangUp = [&](const std::string &why) -> SerialEnd {
    close(fd);
    postLink(BE_DISCONNECTED, why);
    end.retryMs = 2000;
    return end;
  };

  for (;;) {
    if (!settings().on || stopReq) {  // switched off, or MESHtop is quitting (stop())
      close(fd);
      return end;
    }
    if (reopenReq || forgetReq) return hangUp("starting over");  // ble_linux.cpp takes both flags
    if (!frames && !warned && millis() - openedAt > 10000) {
      warned = true;
      Serial.printf("[radio] no answer from %s after 10 s (%u bytes received, none of them a MeshCore frame). "
                    "Is it running companion USB firmware (not BLE or repeater)?\n",
                    port.c_str(), (unsigned)rawBytes);
      if (check) {
        hangUp("no answer from " + name);
        end.retryMs = 0;  // choose again now: Bluetooth, or the next port
        end.notRadio = true;
        end.why = "no MeshCore reply in 10 s";
        return end;
      }
    }

    // frames the UI wants sent
    std::vector<uint8_t> f;
    while (takeWrite(f)) {
      if (!sendFrame(fd, f)) {
        Serial.printf("[radio] write to %s failed: %s\n", port.c_str(), strerror(errno));
        return hangUp("write failed");
      }
    }

    // whatever the radio sent; a port that's gone (unplugged) shows up as an error or hang-up here
    pollfd p{fd, POLLIN, 0};
    int pr = ::poll(&p, 1, 10);
    if (pr < 0 && errno != EINTR) return hangUp("poll failed");
    if (pr <= 0) continue;
    if (p.revents & (POLLERR | POLLHUP | POLLNVAL)) {
      Serial.printf("[radio] %s went away (unplugged?)\n", port.c_str());
      return hangUp("unplugged");
    }
    uint8_t buf[512];
    ssize_t n = read(fd, buf, sizeof buf);
    if (n < 0 && (errno == EAGAIN || errno == EINTR)) continue;
    if (n <= 0) {
      Serial.printf("[radio] %s went away (unplugged?)\n", port.c_str());
      return hangUp("unplugged");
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
            postFrame(frame.data(), frame.size());
            stage = 0;
          }
      }
    }
  }
}

}  // namespace bleradio
