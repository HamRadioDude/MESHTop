// MESHtop on Linux: a MeshCore companion radio over Bluetooth (the NimBLE half of device/ble_radio.cpp).
//
// The radio runs MeshCore's companion BLE firmware. BlueZ (bluetoothd, Linux's Bluetooth service) does
// the Bluetooth; we talk to it on the system D-Bus with sd-bus from libsystemd. As on the panel: find
// the radio, pair with its PIN, and carry whole companion frames over the Nordic UART service, one frame
// per write and per notification (no '<' '>' framing, unlike USB).
//
// Stricter than the panel, on purpose:
// - Once a radio has been paired, only that radio is connected to. The panel prefers it but would take
//   any other "MeshCore..." radio; here a lookalike with a stronger signal is ignored. Forget radio
//   (settings page) is how you pick a different one.
// - Our pairing agent (what BlueZ asks for the PIN) gives the PIN only to BlueZ, only for the radio we
//   are pairing at that moment, and refuses everything else. It is never the default agent: see
//   registerAgent().
// - The PIN never goes into the log or into a status line.
// - A radio once paired is paired again only after you ask: Forget radio, or a new PIN (good for 10
//   minutes). If it stops accepting this computer's pairing (it was reset or reflashed, or something
//   else now uses its address), we keep trying to connect with the pairing we have and say what to do;
//   pairing again by ourselves would hand the PIN to whatever answers at that address. See connectTo().
//
// Nothing here waits on BlueZ: every D-Bus call is asynchronous with its own timeout, and the radio
// thread runs one event loop (sd-event) for the bus, the radio's data sockets and a 250 ms timer.
#include <Arduino.h>

#include "radio_link.h"

namespace bleradio {
std::string rfkillDir = "/sys/class/rfkill";
}

#if MESHTOP_HAVE_SDBUS

#include <dirent.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <systemd/sd-bus.h>
#include <systemd/sd-event.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <climits>
#include <cstring>
#include <fstream>
#include <functional>
#include <map>
#include <optional>
#include <set>

namespace bleradio {
namespace {

const char *NUS_SVC = "6e400001-b5a3-f393-e0a9-e50e24dcca9e";  // Nordic UART service (BlueZ writes UUIDs in lower case)
const char *NUS_RX = "6e400002-b5a3-f393-e0a9-e50e24dcca9e";   // we write
const char *NUS_TX = "6e400003-b5a3-f393-e0a9-e50e24dcca9e";   // radio notifies
const char *BLUEZ = "org.bluez";
const char *AGENT_PATH = "/meshtop/agent";
const char *DEVICE = "org.bluez.Device1";
const char *ADAPTER = "org.bluez.Adapter1";
const char *CHAR = "org.bluez.GattCharacteristic1";

std::string lower(std::string s) {
  for (auto &c : s) c = (char)tolower((unsigned char)c);
  return s;
}
bool startsWith(const std::string &s, const std::string &p) { return s.compare(0, p.size(), p) == 0; }
bool sameAddr(const std::string &a, const std::string &b) { return !a.empty() && lower(a) == lower(b); }
bool isAddress(const std::string &a) {  // "C0:FF:EE:00:00:01"
  if (a.size() != 17) return false;
  for (size_t i = 0; i < 17; i++)
    if (i % 3 == 2 ? a[i] != ':' : !isxdigit((unsigned char)a[i])) return false;
  return true;
}
// A radio's name is whatever it advertises: keep it printable and short before it reaches the log or
// the screen, without leaving half a UTF-8 character at the end.
std::string clean(const std::string &s) {
  std::string o;
  for (unsigned char c : s) {
    if (o.size() >= 48) break;
    o += c < 0x20 || c == 0x7f ? '?' : (char)c;
  }
  if (o.size() < s.size()) {
    while (!o.empty() && ((unsigned char)o.back() & 0xC0) == 0x80) o.pop_back();
    if (!o.empty() && ((unsigned char)o.back() & 0x80)) o.pop_back();
  }
  return o;
}
// Something to wait for, kept as a start and a length so it stays right when millis() wraps (after
// 49 days; a Pi panel runs for months). due() is true when nothing is pending, and clears it once passed.
struct Timer {
  bool on = false;
  uint32_t from = 0, ms = 0;
  void in(uint32_t t) {
    on = true;
    from = millis();
    ms = t;
  }
  void off() { on = false; }
  bool due() {
    if (on && millis() - from >= ms) on = false;
    return !on;
  }
};
const char *errName(const sd_bus_error *e) { return e && e->name ? e->name : "unknown error"; }
std::string howLong(uint32_t ms) { return ms >= 60000 ? std::to_string(ms / 60000) + " min" : std::to_string(ms / 1000) + " s"; }

// Whether rfkill has Bluetooth switched off on this computer: "hard" (a hardware switch), "soft", or ""
// (neither, or no rfkill). Read only: unblocking is for the user, or pi/install.sh, to do.
std::string firstLine(const std::string &path) {
  std::ifstream f(path);
  std::string s;
  std::getline(f, s);
  return s;
}
std::string rfkillBlock() {
  std::string found;
  if (DIR *d = opendir(rfkillDir.c_str())) {
    while (dirent *e = readdir(d)) {
      std::string dev = rfkillDir + "/" + e->d_name + "/";
      if (e->d_name[0] == '.' || firstLine(dev + "type") != "bluetooth") continue;
      if (firstLine(dev + "hard") == "1") found = "hard";
      else if (firstLine(dev + "soft") == "1" && found.empty()) found = "soft";
    }
    closedir(d);
  }
  return found;
}

// ---- reading what BlueZ sends. Only the properties we use are read, each only when it has the type
// BlueZ documents; anything else is skipped and noted, never guessed at.
struct Props {
  std::optional<bool> connected, resolved, paired, bonded, powered, notifying, notifyAcquired;
  std::optional<int16_t> rssi;
  std::optional<uint16_t> mtu;
  std::optional<std::string> address, name, uuid, device, service;
  std::optional<std::vector<std::string>> uuids, flags;
  std::optional<std::vector<uint8_t>> value;
  std::string wrongType;  // the first property that came with an undocumented type
};
using Interfaces = std::map<std::string, Props>;   // interface -> properties
using Objects = std::map<std::string, Interfaces>;  // object path -> its interfaces

int readStrings(sd_bus_message *m, std::vector<std::string> &out) {
  int r = sd_bus_message_enter_container(m, 'a', "s");
  if (r < 0) return r;
  const char *s;
  while ((r = sd_bus_message_read(m, "s", &s)) > 0) out.push_back(s);
  if (r < 0) return r;
  return sd_bus_message_exit_container(m);
}
template <class F>
int readVariant(sd_bus_message *m, const char *key, const char *sig, Props &p, F &&read) {
  char type = 0;
  const char *contents = nullptr;
  int r = sd_bus_message_peek_type(m, &type, &contents);
  if (r <= 0) return r < 0 ? r : -EBADMSG;
  if (type != 'v' || !contents || strcmp(contents, sig) != 0) {
    if (p.wrongType.empty()) p.wrongType = key;
    return sd_bus_message_skip(m, "v");
  }
  if ((r = sd_bus_message_enter_container(m, 'v', sig)) < 0) return r;
  if ((r = read()) < 0) return r;
  return sd_bus_message_exit_container(m);
}
int readProps(sd_bus_message *m, Props &p) {  // a{sv}
  int r = sd_bus_message_enter_container(m, 'a', "{sv}");
  if (r < 0) return r;
  while ((r = sd_bus_message_enter_container(m, 'e', "sv")) > 0) {
    const char *k;
    if ((r = sd_bus_message_read(m, "s", &k)) < 0) return r;
    auto boolean = [&](std::optional<bool> &o) {
      return readVariant(m, k, "b", p, [&] {
        int v = 0;
        int rr = sd_bus_message_read(m, "b", &v);
        if (rr > 0) o = v != 0;
        return rr;
      });
    };
    auto text = [&](std::optional<std::string> &o, const char *sig) {
      return readVariant(m, k, sig, p, [&] {
        const char *v = nullptr;
        int rr = sd_bus_message_read(m, sig, &v);
        if (rr > 0 && v) o = v;
        return rr;
      });
    };
    auto strings = [&](std::optional<std::vector<std::string>> &o) {
      return readVariant(m, k, "as", p, [&] {
        std::vector<std::string> v;
        int rr = readStrings(m, v);
        if (rr >= 0) o = std::move(v);
        return rr;
      });
    };
    std::string key = k;
    if (key == "Connected") r = boolean(p.connected);
    else if (key == "ServicesResolved") r = boolean(p.resolved);
    else if (key == "Paired") r = boolean(p.paired);
    else if (key == "Bonded") r = boolean(p.bonded);
    else if (key == "Powered") r = boolean(p.powered);
    else if (key == "Notifying") r = boolean(p.notifying);
    else if (key == "NotifyAcquired") r = boolean(p.notifyAcquired);
    else if (key == "Address") r = text(p.address, "s");
    else if (key == "Name") r = text(p.name, "s");
    else if (key == "UUID") r = text(p.uuid, "s");
    else if (key == "Device") r = text(p.device, "o");
    else if (key == "Service") r = text(p.service, "o");
    else if (key == "UUIDs") r = strings(p.uuids);
    else if (key == "Flags") r = strings(p.flags);
    else if (key == "RSSI")
      r = readVariant(m, k, "n", p, [&] {
        int16_t v = 0;
        int rr = sd_bus_message_read(m, "n", &v);
        if (rr > 0) p.rssi = v;
        return rr;
      });
    else if (key == "MTU")
      r = readVariant(m, k, "q", p, [&] {
        uint16_t v = 0;
        int rr = sd_bus_message_read(m, "q", &v);
        if (rr > 0) p.mtu = v;
        return rr;
      });
    else if (key == "Value")
      r = readVariant(m, k, "ay", p, [&] {
        const void *d = nullptr;
        size_t n = 0;
        int rr = sd_bus_message_read_array(m, 'y', &d, &n);
        if (rr >= 0) p.value = n ? std::vector<uint8_t>((const uint8_t *)d, (const uint8_t *)d + n) : std::vector<uint8_t>();
        return rr;
      });
    else r = sd_bus_message_skip(m, "v");
    if (r < 0) return r;
    if ((r = sd_bus_message_exit_container(m)) < 0) return r;
  }
  if (r < 0) return r;
  return sd_bus_message_exit_container(m);
}
int readInterfaces(sd_bus_message *m, Interfaces &ifs) {  // a{sa{sv}}
  int r = sd_bus_message_enter_container(m, 'a', "{sa{sv}}");
  if (r < 0) return r;
  while ((r = sd_bus_message_enter_container(m, 'e', "sa{sv}")) > 0) {
    const char *iface;
    if ((r = sd_bus_message_read(m, "s", &iface)) < 0) return r;
    if ((r = readProps(m, ifs[iface])) < 0) return r;
    if ((r = sd_bus_message_exit_container(m)) < 0) return r;
  }
  if (r < 0) return r;
  return sd_bus_message_exit_container(m);
}
int readObjects(sd_bus_message *m, Objects &objs) {  // a{oa{sa{sv}}}
  int r = sd_bus_message_enter_container(m, 'a', "{oa{sa{sv}}}");
  if (r < 0) return r;
  while ((r = sd_bus_message_enter_container(m, 'e', "oa{sa{sv}}")) > 0) {
    const char *path;
    if ((r = sd_bus_message_read(m, "o", &path)) < 0) return r;
    if ((r = readInterfaces(m, objs[path])) < 0) return r;
    if ((r = sd_bus_message_exit_container(m)) < 0) return r;
  }
  if (r < 0) return r;
  return sd_bus_message_exit_container(m);
}

// A device BlueZ knows of, as far as choosing a radio needs.
struct Dev {
  std::string address;  // "" until BlueZ gives a well-formed one
  std::string name;     // the name it advertises ("" if none)
  bool nus = false;     // advertises the Nordic UART service
  bool paired = false, resolved = false;
  bool connected = false;  // BlueZ has a link up to it: ours, another program's, or one left behind (see checkLink())
  std::optional<bool> bonded;  // newer BlueZ: Paired can be true for a pairing whose keys weren't kept
  int16_t rssi = -127;
  bool heard = false;   // gave a signal level since the current scan started
  bool bond() const { return bonded ? *bonded : paired; }  // BlueZ keeps keys for it: Connect() alone will do
};
void apply(Dev &d, const Props &p) {
  if (p.address && isAddress(*p.address)) d.address = *p.address;
  if (p.name) d.name = clean(*p.name);
  if (p.uuids) d.nus = std::any_of(p.uuids->begin(), p.uuids->end(), [](const std::string &u) { return lower(u) == NUS_SVC; });
  if (p.connected) d.connected = *p.connected;
  if (p.paired) d.paired = *p.paired;
  if (p.bonded) d.bonded = *p.bonded;
  if (p.resolved) d.resolved = *p.resolved;
  if (p.rssi) {
    d.rssi = *p.rssi;
    d.heard = true;
  }
}
bool has(const std::vector<std::string> &v, const char *s) { return std::find(v.begin(), v.end(), s) != v.end(); }
// Whether a program on this computer is listening to the radio at devPath: BlueZ has its Nordic UART
// notification characteristic acquired for one (AcquireNotify, as MESHtop does) or notifying for one
// (StartNotify). BlueZ ends either when that program lets go or dies.
bool listenedTo(const Objects &objs, const std::string &devPath) {
  std::set<std::string> nus;  // the radio's Nordic UART service (one, normally)
  for (auto &[path, ifs] : objs) {
    auto s = ifs.find("org.bluez.GattService1");
    if (s != ifs.end() && s->second.uuid && lower(*s->second.uuid) == NUS_SVC && s->second.device && *s->second.device == devPath) nus.insert(path);
  }
  for (auto &[path, ifs] : objs) {
    auto c = ifs.find(CHAR);
    if (c == ifs.end() || !c->second.uuid || lower(*c->second.uuid) != NUS_TX || !c->second.service || !nus.count(*c->second.service)) continue;
    if (c->second.notifyAcquired.value_or(false) || c->second.notifying.value_or(false)) return true;
  }
  return false;
}

class Ble {
 public:
  Ble(bool (*usbWanted)(), std::vector<std::string> &unpair) : usbWanted_(usbWanted), unpair_(unpair) {}
  ~Ble() {
    closeData();
    if (tick_) sd_event_source_unref(tick_);
    if (wake_) sd_event_source_unref(wake_);
    if (bus_) {
      sd_bus_detach_event(bus_);
      sd_bus_flush_close_unref(bus_);  // its pending calls go with it, unanswered
    }
    for (Call *c : calls_) delete c;
    if (ev_) sd_event_unref(ev_);
  }

  // Runs until the radio is switched off or USB takes over (the answer), or the system bus can't be
  // reached or drops (nothing: the caller tries again in a while).
  std::optional<BleEnd> run();

  // ---- the pairing agent's methods (org.bluez.Agent1), called by BlueZ on our bus connection
  static int agentPasskey(sd_bus_message *m, void *ud, sd_bus_error *err);
  static int agentRefuse(sd_bus_message *m, void *ud, sd_bus_error *err);
  static int agentRelease(sd_bus_message *m, void *ud, sd_bus_error *err);
  static int agentCancel(sd_bus_message *m, void *ud, sd_bus_error *err);

 private:
  enum class St { NoBlueZ, Listing, NoAdapter, PowerOn, Idle, Scanning, Connecting, Resolving, Setup, Linked, Closing };
  enum class Fail { Connect, Pin, NotMeshCore, KeyRejected };

  bool (*usbWanted_)();
  std::vector<std::string> &unpair_;
  sd_event *ev_ = nullptr;
  sd_bus *bus_ = nullptr;
  sd_event_source *tick_ = nullptr, *wake_ = nullptr;
  std::optional<BleEnd> ending_;
  int closing_ = 0;  // calls still out while closing down
  Timer closeBy_;
  bool broken_ = false;  // a signal subscription failed: start over on a new connection
  bool saidBad_ = false;
  std::set<std::string> saidWrongType_;

  St st_ = St::NoBlueZ;
  std::string owner_;   // BlueZ's unique bus name; "" while it isn't running
  uint32_t epoch_ = 0;  // changes whenever BlueZ goes or comes, so a late answer from an old one is ignored
  bool saidNoBlueZ_ = false;
  Timer ownerRetry_;  // while BlueZ seems not to be running: ask the bus again now and then
  bool agentUp_ = false, agentAsking_ = false;
  Timer agentRetry_;
  std::string adapter_;
  bool objectsAsking_ = false;
  std::optional<std::string> saidPower_;  // the rfkill block last logged with a failure to switch the adapter on
  Timer adapterRetry_;
  // the last error each repeated call gave, so a lasting failure is logged once, not every few seconds
  std::string agentErr_, listErr_, filterErr_, scanErr_, closeErr_;
  std::map<std::string, Dev> devs_;  // the devices under our adapter, by object path

  // finding the radio (the panel's timing: a 5 s scan, then 5 s between scans doubling to 1 min)
  bool scanning_ = false;
  uint32_t scanBackoff_ = 5000;
  Timer scanEnd_, nextScan_, nextTry_;  // nextTry_: the pause after a failed connection
  std::string saved_;                   // the paired radio's address, read when each scan starts
  Timer usbCheck_;
  // a link up to the saved radio that isn't ours (see checkLink())
  bool checkingLink_ = false;  // its check, or the Disconnect that closes it, is out: no scan until it answers
  std::string otherLink_;      // the radio's object path while another program on this computer is using it

  // the radio we're connecting or connected to
  uint32_t attempt_ = 0;  // one number per attempt, so answers about an abandoned one are ignored
  std::string devPath_, devAddr_, devName_;
  std::string pairingPath_;  // set only while our Pair() call is out: the one device the agent answers for
  bool attemptWasPair_ = false;  // this attempt pairs (else it connects with the pairing BlueZ has)
  Timer deadline_;

  // pairing again (see connectTo())
  std::string rejected_;     // the radio that last refused our pairing key ("" = none since the last link)
  std::string lastPinFail_;  // the radio whose last pairing failed on the PIN
  bool repairOk_ = false;    // the user's go-ahead (a new PIN): used up by one Pair(), or gone after repairWindowMs
  uint32_t repairAt_ = 0;    // when the user gave it (millis())
  bool repairRemoved_ = false;  // the old pairing was removed under that go-ahead
  uint32_t rejectBackoff_ = 5000;
  std::string saidUnpaired_;
  // What to do ("tap Forget radio ..."), while it waits for the user: routine "looking"/"connecting"
  // lines don't replace it, and it comes back after an error line (BlueZ restarting, say) has cleared.
  std::optional<std::pair<st::RadioState, std::string>> held_;
  std::pair<st::RadioState, std::string> shown_{st::R_OFF, ""};  // the status this link last posted
  std::string txPath_, rxPath_;
  bool rxWnr_ = false, rxWrite_ = false, notifyByValue_ = false;
  std::optional<uint16_t> rxMtu_;
  const char *writeType_ = "request";
  int nfd_ = -1, wfd_ = -1;  // AcquireNotify / AcquireWrite sockets, when BlueZ gives them
  sd_event_source *nsrc_ = nullptr, *wsrc_ = nullptr;
  std::vector<uint8_t> out_;  // a frame the write socket couldn't take yet
  bool writing_ = false;      // a WriteValue call is out
  Timer writeHold_;
  std::string notifyHow_, writeHow_;
  uint32_t linkedAt_ = 0, frames_ = 0;
  bool warned_ = false, saidEmpty_ = false;
  uint16_t minMtu_ = 0;  // the smallest MTU BlueZ reported for this connection (0: none)

  // ---- asynchronous calls
  using Reply = std::function<void(sd_bus_message *, const sd_bus_error *)>;
  struct Call {
    Ble *self;
    Reply fn;
  };
  std::set<Call *> calls_;
  std::vector<std::pair<Reply, std::string>> unsent_;  // calls that couldn't be sent: answered as errors next tick

  static int onReply(sd_bus_message *m, void *ud, sd_bus_error *) {
    Call *c = (Call *)ud;
    Ble *self = c->self;
    Reply fn = std::move(c->fn);
    self->calls_.erase(c);
    delete c;
    fn(m, sd_bus_message_is_method_error(m, nullptr) ? sd_bus_message_get_error(m) : nullptr);
    return 0;
  }
  // One method call. args appends its arguments (may be empty); fn gets the reply, or the error
  // (BlueZ's own, or NoReply when timeoutMs passes). fn is never called from inside call().
  void call(const std::string &dest, const std::string &path, const char *iface, const char *member, uint32_t timeoutMs,
            const std::function<int(sd_bus_message *)> &args, Reply fn) {
    sd_bus_message *m = nullptr;
    int r = sd_bus_message_new_method_call(bus_, &m, dest.c_str(), path.c_str(), iface, member);
    if (r >= 0 && args) r = args(m);
    Call *c = nullptr;
    if (r >= 0) {
      c = new Call{this, std::move(fn)};
      r = sd_bus_call_async(bus_, nullptr, m, onReply, c, (uint64_t)timeoutMs * 1000);
    }
    sd_bus_message_unref(m);
    if (r >= 0) {
      calls_.insert(c);
      return;
    }
    Serial.printf("[ble] couldn't send %s.%s: %s\n", iface, member, strerror(-r));
    unsent_.emplace_back(c ? std::move(c->fn) : std::move(fn), member);
    delete c;
  }
  void bz(const std::string &path, const char *iface, const char *member, uint32_t timeoutMs,
          const std::function<int(sd_bus_message *)> &args, Reply fn) {
    call(owner_, path, iface, member, timeoutMs, args, std::move(fn));
  }
  static void ignore(sd_bus_message *, const sd_bus_error *) {}

  bool fromBlueZ(sd_bus_message *m) const {
    const char *s = sd_bus_message_get_sender(m);
    return s && !owner_.empty() && owner_ == s;
  }
  bool busy() const { return st_ == St::Connecting || st_ == St::Resolving || st_ == St::Setup || st_ == St::Linked; }
  bool isOurDevice(const std::string &path) const {
    std::string pre = adapter_ + "/dev_";
    return !adapter_.empty() && startsWith(path, pre) && path.find('/', pre.size()) == std::string::npos;
  }
  void badMessage(const char *what) {
    if (!saidBad_) Serial.printf("[ble] ignored a %s from BlueZ that didn't have the documented form\n", what);
    saidBad_ = true;
  }

  // ---- signals
  static int onMatchInstalled(sd_bus_message *m, void *ud, sd_bus_error *) {
    if (sd_bus_message_is_method_error(m, nullptr)) {
      Serial.printf("[ble] the system bus refused a Bluetooth event subscription (%s): starting over\n", errName(sd_bus_message_get_error(m)));
      ((Ble *)ud)->broken_ = true;
    }
    return 0;
  }
  int addMatches() {
    // Signals are matched by path and interface only; each handler then checks the sender is BlueZ's
    // current unique name, so another program on the bus can't fake a disconnect or a frame.
    int r = sd_bus_add_match_async(bus_, nullptr,
                                   "type='signal',sender='org.freedesktop.DBus',path='/org/freedesktop/DBus',"
                                   "interface='org.freedesktop.DBus',member='NameOwnerChanged',arg0='org.bluez'",
                                   onOwnerChanged, onMatchInstalled, this);
    if (r >= 0)
      r = sd_bus_add_match_async(bus_, nullptr, "type='signal',path='/',interface='org.freedesktop.DBus.ObjectManager'", onObjectsChanged,
                                 onMatchInstalled, this);
    if (r >= 0)
      r = sd_bus_add_match_async(bus_, nullptr,
                                 "type='signal',interface='org.freedesktop.DBus.Properties',member='PropertiesChanged',path_namespace='/org/bluez'",
                                 onProps, onMatchInstalled, this);
    // Device1.Disconnected(reason, message): the only place BlueZ says a link ended because the radio
    // refused our key. Older BlueZ doesn't send it; then the call that failed says so, or nothing does.
    if (r >= 0)
      r = sd_bus_add_match_async(bus_, nullptr, "type='signal',interface='org.bluez.Device1',member='Disconnected',path_namespace='/org/bluez'",
                                 onDisconnected, onMatchInstalled, this);
    return r;
  }
  static int onOwnerChanged(sd_bus_message *m, void *ud, sd_bus_error *) {
    Ble *b = (Ble *)ud;
    const char *snd = sd_bus_message_get_sender(m);
    const char *name, *was, *now;
    if (b->ending_ || !snd || strcmp(snd, "org.freedesktop.DBus") != 0) return 0;  // only the bus itself says who owns a name
    if (sd_bus_message_read(m, "sss", &name, &was, &now) < 0 || strcmp(name, BLUEZ) != 0) return 0;
    if (*was && b->owner_ == was) b->bluezGone();
    if (*now) b->bluezUp(now);
    return 0;
  }
  static int onObjectsChanged(sd_bus_message *m, void *ud, sd_bus_error *) {
    Ble *b = (Ble *)ud;
    if (b->ending_ || !b->fromBlueZ(m)) return 0;
    const char *path = nullptr;
    if (sd_bus_message_is_signal(m, "org.freedesktop.DBus.ObjectManager", "InterfacesAdded")) {
      Interfaces ifs;
      if (sd_bus_message_read(m, "o", &path) < 0 || readInterfaces(m, ifs) < 0) {
        b->badMessage("InterfacesAdded");
        return 0;
      }
      b->added(path, ifs);
    } else if (sd_bus_message_is_signal(m, "org.freedesktop.DBus.ObjectManager", "InterfacesRemoved")) {
      std::vector<std::string> ifs;
      if (sd_bus_message_read(m, "o", &path) < 0 || readStrings(m, ifs) < 0) {
        b->badMessage("InterfacesRemoved");
        return 0;
      }
      b->removed(path, ifs);
    }
    return 0;
  }
  static int onProps(sd_bus_message *m, void *ud, sd_bus_error *) {
    Ble *b = (Ble *)ud;
    if (b->ending_ || !b->fromBlueZ(m)) return 0;
    const char *path = sd_bus_message_get_path(m), *iface = nullptr;
    Props p;
    std::vector<std::string> gone;
    if (!path || sd_bus_message_read(m, "s", &iface) < 0 || readProps(m, p) < 0 || readStrings(m, gone) < 0) {
      b->badMessage("PropertiesChanged");
      return 0;
    }
    b->changed(path, iface, p, gone);
    return 0;
  }

  static int onDisconnected(sd_bus_message *m, void *ud, sd_bus_error *) {
    Ble *b = (Ble *)ud;
    if (b->ending_ || !b->fromBlueZ(m)) return 0;
    const char *path = sd_bus_message_get_path(m), *reason = nullptr, *text = nullptr;
    if (!path || sd_bus_message_read(m, "ss", &reason, &text) < 0) {
      b->badMessage("Disconnected signal");
      return 0;
    }
    b->disconnected(path, reason);
    return 0;
  }
  void disconnected(const std::string &path, const std::string &reason) {
    if (path != devPath_ || reason != "org.bluez.Reason.Authentication") return;
    if (!pairingPath_.empty() || attemptWasPair_) return;  // a failed Pair(): its own answer says why (a wrong PIN, mostly)
    if (busy()) return failed(Fail::KeyRejected, "it refused this computer's pairing key");
    keyRejected();  // the link's end arrived first and was taken for an ordinary failure
  }

  void added(const std::string &path, const Interfaces &ifs) {
    auto d = ifs.find(DEVICE);
    if (d != ifs.end() && isOurDevice(path)) {
      apply(devs_[path], d->second);
      if (st_ == St::Scanning) checkEarly();
    }
    if (ifs.count(ADAPTER) && st_ == St::NoAdapter) findAdapter();
  }
  void removed(const std::string &path, const std::vector<std::string> &ifs) {
    if (path == adapter_ && has(ifs, ADAPTER)) return adapterGone();
    if (has(ifs, DEVICE) && isOurDevice(path)) {
      if (path == devPath_ && busy()) {
        if (st_ == St::Linked) dropLink("the radio was removed from Bluetooth", false);
        else failed(Fail::Connect, "the radio was removed from Bluetooth");
      }
      devs_.erase(path);
    }
    if (has(ifs, CHAR) && st_ == St::Linked && (path == txPath_ || path == rxPath_)) dropLink("the radio's services went away", true);
  }
  void changed(const std::string &path, const std::string &iface, const Props &p, const std::vector<std::string> &gone) {
    if (!p.wrongType.empty() && saidWrongType_.insert(p.wrongType).second)  // once per property, or a bad BlueZ floods the log
      Serial.printf("[ble] ignored BlueZ's %s on %s: not the type BlueZ documents\n", p.wrongType.c_str(), path.c_str());
    if (iface == DEVICE && isOurDevice(path)) {
      Dev &d = devs_[path];
      apply(d, p);
      if (has(gone, "RSSI")) d.heard = false;
      if (path == otherLink_ && p.connected && !*p.connected) {  // the other program closed its link: the radio is free
        Serial.printf("[ble] the other program's link to %s is down: looking for the radio\n", savedLabel().c_str());
        otherDone();
        if (st_ == St::Idle) nextTry_.off();
      }
      if (path == devPath_) {
        if (p.connected && !*p.connected) {
          if (st_ == St::Resolving || st_ == St::Setup) return failed(Fail::Connect, "the radio disconnected while connecting");
          if (st_ == St::Linked) return dropLink("the radio disconnected", false);
        }
        if (p.resolved && !*p.resolved && st_ == St::Linked) return dropLink("the radio's services went away", true);
        if (p.resolved && *p.resolved && st_ == St::Resolving) return setupGatt();
      }
      if (st_ == St::Scanning) checkEarly();
    } else if (iface == ADAPTER && path == adapter_) {
      if (p.powered && !*p.powered) adapterOff();
    } else if (iface == CHAR && path == txPath_ && st_ == St::Linked && notifyByValue_) {
      if (p.value) gotFrame(p.value->data(), p.value->size());
    }
  }

  // ---- BlueZ coming and going
  void askOwner() {
    ownerRetry_.in(10000);
    call("org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus", "GetNameOwner", 10000,
         [](sd_bus_message *m) { return sd_bus_message_append(m, "s", BLUEZ); },
         [this](sd_bus_message *m, const sd_bus_error *e) {
           const char *o = nullptr;
           if (!e && sd_bus_message_read(m, "s", &o) > 0 && o && *o) return bluezUp(o);
           if (owner_.empty()) noBlueZ();
         });
  }
  // BlueZ's start is a signal; the bus is asked again every 10 s as well, so a lost signal or a failed
  // GetNameOwner can't leave us waiting for ever.
  void noBlueZ() {
    if (!saidNoBlueZ_) Serial.println("[ble] BlueZ (the bluetooth service) isn't running: waiting for it");
    saidNoBlueZ_ = true;
    st_ = St::NoBlueZ;
    show(st::R_ERROR, "Bluetooth isn't running on this computer (the bluetooth service). Waiting for it...");
  }
  void bluezUp(const std::string &o) {
    if (o == owner_) return;
    if (!owner_.empty()) bluezGone();
    owner_ = o;
    epoch_++;
    saidNoBlueZ_ = false;
    Serial.println("[ble] BlueZ is running");
    st_ = St::Listing;
    registerAgent();
    findAdapter();
  }
  void bluezGone() {
    Serial.println("[ble] BlueZ stopped: waiting for it to come back");
    if (busy()) dropLink("Bluetooth stopped", false);
    owner_.clear();
    epoch_++;
    agentUp_ = agentAsking_ = objectsAsking_ = scanning_ = checkingLink_ = false;  // answers still out are ignored now (epoch_)
    adapter_.clear();
    devs_.clear();
    otherDone();  // BlueZ stopping ended every link
    noBlueZ();
  }

  // Our pairing agent. BlueZ asks the agent of the program that called Device1.Pair() for that pairing:
  // "If the application has registered its own agent, then that specific agent will be used. Otherwise
  // it will use the default agent" (BlueZ's org.bluez.Device docs). We always pair with Pair(), so
  // registering is enough, and we never call RequestDefaultAgent: as the default agent BlueZ would
  // send us every pairing on this computer, a keyboard's or a phone's included. The one thing only the
  // default agent would see is the radio asking to pair again by itself after a plain Connect(), when
  // it has lost the bond we kept: that connection fails, and connectTo() says what to do.
  void registerAgent() {
    agentAsking_ = true;
    uint32_t ep = epoch_;
    bz("/org/bluez", "org.bluez.AgentManager1", "RegisterAgent", 10000,
       [](sd_bus_message *m) { return sd_bus_message_append(m, "os", AGENT_PATH, "KeyboardOnly"); },
       [this, ep](sd_bus_message *, const sd_bus_error *e) {
         if (ep != epoch_) return;
         agentAsking_ = false;
         if (e && strcmp(errName(e), "org.bluez.Error.AlreadyExists") != 0) {
           if (agentErr_ != errName(e))
             Serial.printf("[ble] BlueZ didn't take our pairing agent (%s): trying again every 5 s\n", errName(e));
           agentErr_ = errName(e);
           agentRetry_.in(5000);
           return;
         }
         agentUp_ = true;
         agentErr_.clear();
         Serial.println("[ble] pairing agent registered (keyboard only; it answers only for the radio we're pairing)");
       });
  }

  // ---- the adapter
  void findAdapter() {
    if (objectsAsking_) return;
    objectsAsking_ = true;
    adapterRetry_.in(5000);
    getObjects([this](bool ok, Objects &objs) {
      objectsAsking_ = false;
      if (ok) return pickAdapter(objs);
      // tick() asks again; only an adapter we already had (NoAdapter, PowerOn) keeps its own message
      if (st_ != St::Listing) return;
      show(st::R_ERROR, "Can't read Bluetooth's devices (permission?), retrying");
      adapterRetry_.in(5000);
    });
  }
  void getObjects(std::function<void(bool, Objects &)> fn) {
    uint32_t ep = epoch_;
    bz("/", "org.freedesktop.DBus.ObjectManager", "GetManagedObjects", 10000, nullptr,
       [this, ep, fn](sd_bus_message *m, const sd_bus_error *e) {
         if (ep != epoch_) return;
         Objects objs;
         bool ok = !e && readObjects(m, objs) >= 0;
         if (e) {
           if (listErr_ != errName(e)) Serial.printf("[ble] couldn't list BlueZ's objects: %s\n", errName(e));
           listErr_ = errName(e);
         } else if (!ok) {
           badMessage("object list");
         } else if (!listErr_.empty()) {
           Serial.println("[ble] BlueZ's objects can be listed again");
           listErr_.clear();
         }
         fn(ok, objs);
       });
  }
  void pickAdapter(Objects &objs) {
    std::string pick;
    bool powered = false;
    for (auto &[path, ifs] : objs) {  // the first adapter, or the one we were using if it's still there
      auto a = ifs.find(ADAPTER);
      if (a == ifs.end() || (!pick.empty() && path != adapter_)) continue;
      pick = path;
      powered = a->second.powered.value_or(false);
      if (path == adapter_) break;
    }
    if (pick.empty()) return noAdapter();
    if (pick != adapter_) Serial.printf("[ble] using the Bluetooth adapter %s\n", pick.c_str());
    adapter_ = pick;
    devs_.clear();
    for (auto &[path, ifs] : objs) {
      auto d = ifs.find(DEVICE);
      if (d != ifs.end() && isOurDevice(path)) apply(devs_[path], d->second);
    }
    if (powered) return adapterReady();
    // Off: switch it on (it is off after every BlueZ restart on some systems). Refused = rfkill or the like.
    st_ = St::PowerOn;
    uint32_t ep = epoch_;
    bz(adapter_, "org.freedesktop.DBus.Properties", "Set", 10000,
       [](sd_bus_message *m) { return sd_bus_message_append(m, "ssv", ADAPTER, "Powered", "b", 1); },
       [this, ep](sd_bus_message *, const sd_bus_error *e) {
         if (ep != epoch_ || st_ != St::PowerOn) return;
         if (e) {
           std::string block = rfkillBlock();  // looked at again each time: the user may be undoing it
           if (saidPower_ != block)
             Serial.printf("[ble] couldn't switch the Bluetooth adapter on: %s%s\n", errName(e),
                           block.empty() ? "" : (" (rfkill: " + block + " block)").c_str());
           saidPower_ = block;
           show(st::R_ERROR, block == "hard"   ? "Bluetooth is blocked by a hardware switch on this computer (rfkill hard block)"
                             : block == "soft" ? "Bluetooth is turned off on this computer (rfkill soft block). Run: sudo rfkill unblock bluetooth"
                                               : "The Bluetooth adapter is off and couldn't be switched on (is it blocked?)");
           adapterRetry_.in(5000);
           return;
         }
         Serial.println("[ble] switched the Bluetooth adapter on");
         saidPower_.reset();
         adapterReady();
       });
  }
  void adapterReady() {
    st_ = St::Idle;
    reshow();
    removeUnpaired();
  }
  void noAdapter() {
    if (st_ != St::NoAdapter) {
      Serial.println("[ble] no Bluetooth adapter: checking again every few seconds");
      show(st::R_ERROR, "No Bluetooth adapter. Is Bluetooth switched off on this computer?");
    }
    st_ = St::NoAdapter;
    adapterRetry_.in(5000);
  }
  void adapterGone() {
    Serial.printf("[ble] the Bluetooth adapter %s went away\n", adapter_.c_str());
    if (busy()) dropLink("the Bluetooth adapter went away", false);
    scanning_ = false;
    adapter_.clear();
    devs_.clear();
    otherDone();  // its links went with it
    noAdapter();
  }
  void adapterOff() {
    // Already known to be off (BlueZ can say so more than once, e.g. as it stops): not a new event.
    if (st_ == St::PowerOn) return;
    Serial.println("[ble] the Bluetooth adapter was switched off");
    if (busy()) dropLink("Bluetooth was switched off", false);
    scanning_ = false;
    st_ = St::PowerOn;
    adapterRetry_.in(2000);  // tick() looks again, and switches it back on
  }

  // ---- finding the radio
  std::string savedLabel() {
    for (auto &[path, d] : devs_)
      if (sameAddr(d.address, saved_) && !d.name.empty()) return d.name + " (" + saved_ + ")";
    return saved_;
  }
  void show(st::RadioState s, const std::string &t) {
    shown_ = {s, t};
    status(s, t);
  }
  void hold(st::RadioState s, const std::string &t) {  // what the user has to do: kept on screen (say())
    held_ = std::make_pair(s, t);
    show(s, t);
  }
  // What to do, shown again if an error line replaced it: once the error has cleared (adapterReady()),
  // and in place of every routine line meanwhile.
  void reshow() {
    if (held_ && shown_ != *held_) show(held_->first, held_->second);
  }
  // A routine status. While what to do is held, that is shown instead.
  void say(st::RadioState s, const std::string &t) {
    if (held_) reshow();
    else show(s, t);
  }
  // A link up to the saved radio while we have none of our own: startScan() runs only when we're idle,
  // and BlueZ's answer is used only if we still are. A connected radio doesn't advertise, so no scan could
  // hear it, and BlueZ keeps an LE link up until someone ends it, whether or not a program still uses it
  // (before this: "isn't in range yet" until the radio itself gave up on the link, 26 minutes once on a
  // T1000-E). So before each scan, whose link is it? BlueZ says whether a program on this computer is
  // listening to the radio (listenedTo()):
  //   - one is (another MESHtop, say): its link is left alone and the user told, and it is looked at again
  //     every 5 s, so the radio is ours once that program closes its link or dies;
  //   - none is (an earlier MESHtop killed or crashed, or an older one that didn't close its link on
  //     quitting): the link is closed, so the radio advertises again, and looked for straight away.
  // The saved radio only: a link to anything else isn't ours to end. Asked afresh each time (a listing of
  // BlueZ's objects): the radio's characteristics aren't followed otherwise.
  void checkLink(const std::string &path) {
    checkingLink_ = true;
    std::string addr = devs_[path].address;
    getObjects([this, path, addr](bool ok, Objects &objs) {
      checkingLink_ = false;
      // Still idle and still the saved radio: a link of our own, the adapter going, or Forget meanwhile
      // changes the question (tick() asks it again).
      if (st_ != St::Idle || !sameAddr(addr, savedRadio())) return;
      if (!ok) {  // getObjects() logged why
        nextTry_.in(5000);
        return;
      }
      bool up = false;
      if (auto o = objs.find(path); o != objs.end())
        if (auto dev = o->second.find(DEVICE); dev != o->second.end()) up = dev->second.connected.value_or(false);
      if (!up) {  // the link went down meanwhile: scan (the next tick)
        if (auto d = devs_.find(path); d != devs_.end()) d->second.connected = false;
        return;
      }
      if (listenedTo(objs, path)) return leaveAlone(path);
      closeUnusedLink(path);
    });
  }
  void leaveAlone(const std::string &path) {
    bool first = otherLink_ != path;
    if (first) Serial.printf("[ble] %s is connected to another program on this computer: leaving it alone\n", savedLabel().c_str());
    otherLink_ = path;
    if (first || !held_)
      hold(st::R_ERROR, "Your radio " + savedLabel() +
                            " is connected to another program on this computer. Close that program to use it here, or tap Forget radio to use a different radio.");
    else reshow();
    nextTry_.in(5000);
  }
  void closeUnusedLink(const std::string &path) {
    otherDone();  // if another program had it, that program has gone without closing it
    if (closeErr_.empty())  // else said already, and BlueZ refused: not every 5 s
      Serial.printf("[ble] BlueZ has a link up to %s that no program on this computer is using: closing it so the radio can be found again\n",
                    savedLabel().c_str());
    // No scan until BlueZ answers (it does once the link is down; the call's own limit is 10 s): the radio
    // only advertises again after that.
    checkingLink_ = true;
    uint32_t ep = epoch_;
    bz(path, DEVICE, "Disconnect", 10000, nullptr, [this, ep, path](sd_bus_message *, const sd_bus_error *e) {
      if (ep != epoch_) return;  // BlueZ stopped meanwhile, which ended the link (bluezGone() reset the rest)
      checkingLink_ = false;
      if (e) {
        if (closeErr_ != errName(e)) Serial.printf("[ble] BlueZ didn't close that link: %s (trying again every 5 s)\n", errName(e));
        closeErr_ = errName(e);
        nextTry_.in(5000);
        return;
      }
      closeErr_.clear();
      auto d = devs_.find(path);
      if (d != devs_.end()) d->second.connected = false;  // BlueZ's Connected signal can arrive just after this answer
    });  // and the next tick looks for the radio
  }
  // The other program's link is over, or no longer ours to wait for: its status goes.
  void otherDone() {
    if (otherLink_.empty()) return;
    otherLink_.clear();
    held_.reset();
  }
  void startScan() {
    saved_ = savedRadio();
    for (auto &[path, d] : devs_)
      if (d.connected && sameAddr(d.address, saved_)) return checkLink(path);
    otherDone();  // its radio went from BlueZ (no Connected signal comes then)
    if (saved_.empty()) say(st::R_SCANNING, "Looking for your MeshCore radio...");
    else say(st::R_SCANNING, "Looking for your radio " + savedLabel() + ". To use a different radio, tap Forget radio on the settings page.");
    st_ = St::Scanning;
    for (auto &[path, d] : devs_) d.heard = false;  // only what this scan hears counts
    scanEnd_.in(15000);  // until BlueZ answers StartDiscovery; then 5 s from that
    uint32_t ep = epoch_;
    bz(adapter_, ADAPTER, "SetDiscoveryFilter", 5000,
       [](sd_bus_message *m) { return sd_bus_message_append(m, "a{sv}", 1, "Transport", "s", "le"); },
       [this](sd_bus_message *, const sd_bus_error *e) {
         std::string n = e ? errName(e) : "";
         if (e && n != filterErr_) Serial.printf("[ble] BlueZ didn't take the scan filter (%s): scanning without it\n", n.c_str());
         filterErr_ = n;
       });
    bz(adapter_, ADAPTER, "StartDiscovery", 10000, nullptr, [this, ep](sd_bus_message *, const sd_bus_error *e) {
      if (ep != epoch_ || st_ != St::Scanning) return;
      if (e && strcmp(errName(e), "org.bluez.Error.InProgress") != 0) {  // InProgress: we already have a scan going
        if (scanErr_ != errName(e)) Serial.printf("[ble] couldn't start a Bluetooth scan: %s (trying again every 5 s)\n", errName(e));
        scanErr_ = errName(e);
        show(st::R_ERROR, std::string("Bluetooth can't scan right now (") + errName(e) + "). Retrying...");
        st_ = St::Idle;
        nextTry_.in(5000);
        return;
      }
      scanErr_.clear();
      scanning_ = true;
      scanEnd_.in(5000);
      // Radios BlueZ already heard in this discovery (another program's, say) are in its object list
      // with a signal level; anything heard from now on arrives as signals.
      getObjects([this, ep](bool ok, Objects &objs) {
        if (!ok || ep != epoch_ || st_ != St::Scanning) return;
        for (auto &[path, ifs] : objs) {
          auto d = ifs.find(DEVICE);
          if (d != ifs.end() && isOurDevice(path)) apply(devs_[path], d->second);
        }
        checkEarly();
      });
    });
  }
  void checkEarly() {  // the paired radio is all we're looking for: no need to wait out the scan
    if (st_ != St::Scanning || !scanning_ || saved_.empty()) return;
    for (auto &[path, d] : devs_)
      if (sameAddr(d.address, saved_) && d.heard) return finishScan();
  }
  void stopScan() {
    if (!scanning_) return;
    scanning_ = false;
    bz(adapter_, ADAPTER, "StopDiscovery", 5000, nullptr, ignore);
  }
  void finishScan() {
    stopScan();
    std::string name = settings().name;
    std::string filter = lower(name.rfind("/dev/", 0) == 0 ? "" : name);
    std::string target;
    int best = INT_MIN;
    for (auto &[path, d] : devs_) {
      if (d.address.empty() || !d.heard) continue;
      if (!saved_.empty()) {  // locked to the paired radio: nothing else, however strong its signal
        if (sameAddr(d.address, saved_)) target = path;
        continue;
      }
      bool meshcore = d.nus || startsWith(lower(d.name), "meshcore");
      if (!meshcore || (!filter.empty() && lower(d.name).find(filter) == std::string::npos)) continue;
      if (d.rssi > best) {
        best = d.rssi;
        target = path;
      }
    }
    if (target.empty()) {
      st_ = St::Idle;
      if (!saved_.empty())
        say(st::R_SCANNING, "Your radio " + savedLabel() +
                                " isn't in range yet. Is it on, and disconnected from the phone app? To use a different radio, tap Forget radio on the settings page.");
      else
        say(st::R_SCANNING, filter.empty() ? "No MeshCore radio found yet. Is it on, and disconnected from the phone app?"
                                           : "No radio matching \"" + filter + "\" found yet");
      scanBackoff_ = std::min<uint32_t>(scanBackoff_ * 2, 60000);  // 5 s, 10 s, 20 s ... 1 min
      nextScan_.in(scanBackoff_);
      return;
    }
    scanBackoff_ = 5000;
    nextScan_.in(scanBackoff_);
    connectTo(target);
  }

  // ---- connecting and pairing
  // Pairing hands the PIN to whatever answers at the radio's address, and BlueZ's LE pairing with a
  // fixed PIN gives it away to a device that only pretends to be the radio. So we pair:
  //   - a radio never paired before (no radio_addr saved): the first pairing, trusted as on the panel;
  //   - the saved radio again only after the user said so (repairOk_: a new PIN, for repairWindowMs),
  //     and then once: a radio that stopped accepting our pairing, or that BlueZ no longer has a
  //     pairing for, is otherwise retried with Connect() alone, and the user is told what to do.
  //     (Forget radio needs no go-ahead: it clears the saved radio, so the next pairing is a first one.)
  void connectTo(const std::string &path) {
    const Dev &d = devs_[path];
    devPath_ = path;
    devAddr_ = d.address;
    devName_ = d.name.empty() ? d.address : d.name;
    uint32_t my = ++attempt_;
    bool saved = !saved_.empty();
    consent();  // a go-ahead too old to use is dropped here, not used
    if (d.bond() && repairOk_ && sameAddr(rejected_, devAddr_)) {
      if (!repairRemoved_) {  // the go-ahead, and the radio refuses the pairing we have: start again from nothing
        Serial.printf("[ble] %s refuses our pairing and a new PIN was typed: removing the old pairing first\n", devName_.c_str());
        repairRemoved_ = true;
        removeDevice(path);
        st_ = St::Idle;
        nextTry_.in(1000);  // the next scan finds it unpaired
        return;
      }
      Serial.printf("[ble] BlueZ kept its pairing with %s after RemoveDevice: connecting with it\n", devName_.c_str());
      repairOk_ = false;
    }
    if (!d.bond() && saved && !repairOk_) return waitForUser();
    say(st::R_CONNECTING, "Connecting to " + devName_ + "...");
    if (d.bond()) return connectPaired(my);
    if (!agentUp_) {
      Serial.printf("[ble] can't pair with %s yet: BlueZ hasn't taken our pairing agent\n", devName_.c_str());
      show(st::R_ERROR, "Can't pair with " + devName_ + " yet: Bluetooth hasn't accepted MESHtop's pairing agent. Retrying...");
      st_ = St::Idle;
      nextTry_.in(5000);
      return;
    }
    // Pair() connects, pairs (BlueZ asks our agent for the PIN) and finds the radio's services.
    if (repairOk_) Serial.printf("[ble] pairing with %s again, as asked (a new PIN): once\n", devName_.c_str());
    else Serial.printf("[ble] pairing with %s (%s)\n", devName_.c_str(), devAddr_.c_str());
    repairOk_ = repairRemoved_ = false;  // used up by this one try
    pairingPath_ = path;
    attemptWasPair_ = true;
    st_ = St::Connecting;
    deadline_.in(70000);
    bz(path, DEVICE, "Pair", 60000, nullptr, [this, my](sd_bus_message *, const sd_bus_error *e) {
      if (my != attempt_) return;
      pairingPath_.clear();
      if (!e) return servicesNext();
      std::string n = errName(e);
      if (n == "org.bluez.Error.AlreadyExists") return connectPaired(my);  // it was paired after all
      failed(startsWith(n, "org.bluez.Error.Authentication") ? Fail::Pin : Fail::Connect, n);
    });
  }
  void connectPaired(uint32_t my) {
    Serial.printf("[ble] connecting to %s (%s)\n", devName_.c_str(), devAddr_.c_str());
    st_ = St::Connecting;
    attemptWasPair_ = false;
    deadline_.in(40000);
    bz(devPath_, DEVICE, "Connect", 30000, nullptr, [this, my](sd_bus_message *, const sd_bus_error *e) {
      if (my != attempt_) return;
      if (e) return failed(authError(errName(e)) ? Fail::KeyRejected : Fail::Connect, errName(e));
      servicesNext();
    });
  }
  // BlueZ's answer when the radio refused the pairing we have (its key, or the encryption it needs)
  static bool authError(const std::string &n) {
    return startsWith(n, "org.bluez.Error.Authentication") || n == "org.bluez.Error.NotAuthorized";
  }
  Fail authFail() const { return attemptWasPair_ ? Fail::Connect : Fail::KeyRejected; }  // just paired: not a lost bond
  // The go-ahead to pair again, if the user gave one and it isn't too old. A new PIN typed while the
  // radio was away must not stay a standing order for whatever turns up at its address later on.
  bool consent() {
    if (repairOk_ && millis() - repairAt_ >= repairWindowMs) {
      Serial.printf("[ble] the go-ahead to pair again (the new PIN) is %s old and unused: dropped. "
                    "Tap Forget radio, or change the PIN again, to pair\n",
                    howLong(millis() - repairAt_).c_str());
      repairOk_ = repairRemoved_ = false;
    }
    return repairOk_;
  }
  // The saved radio has no pairing in BlueZ (it was removed outside MESHtop, or a pairing under the
  // user's go-ahead failed): wait for Forget radio or a new PIN, looking again now and then.
  void waitForUser() {
    st_ = St::Idle;
    bool pin = sameAddr(lastPinFail_, devAddr_);
    if (saidUnpaired_ != lower(devAddr_))
      Serial.printf("[ble] %s isn't paired with this computer%s: not pairing again until Forget radio or a new PIN\n", devName_.c_str(),
                    pin ? " (the last pairing failed on the PIN)" : "");
    saidUnpaired_ = lower(devAddr_);
    hold(st::R_ERROR, pin ? pinText(devName_) : devName_ + " isn't paired with this computer any more. " + pairAgainText());
    nextTry_.in(rejectBackoff_);
    rejectBackoff_ = std::min<uint32_t>(rejectBackoff_ * 2, 60000);
  }
  static std::string pairAgainText() { return "Tap Forget radio to pair it again (or Change PIN, if the radio's PIN changed)."; }
  static std::string pinText(const std::string &name) {
    return "Pairing with " + name + " failed: wrong PIN? Tap Change PIN and type the PIN your radio shows (or the one set in the MeshCore app).";
  }
  // The radio refused the pairing we have. Connect() alone is tried again, never Pair(), unless the
  // user has already said to pair again.
  void keyRejected() {
    rejected_ = lower(devAddr_);
    if (consent()) {
      Serial.printf("[ble] %s refused our pairing key: pairing again, as asked\n", devName_.c_str());
      nextTry_.in(1000);
      return;
    }
    Serial.printf("[ble] %s refused our pairing key (reset or reflashed, or another device using its address): "
                  "trying again in %u s, without pairing\n",
                  devName_.c_str(), (unsigned)(rejectBackoff_ / 1000));
    hold(st::R_ERROR, devName_ + " no longer accepts this panel's pairing (was it reset or reflashed?). " + pairAgainText());
    nextTry_.in(rejectBackoff_);
    rejectBackoff_ = std::min<uint32_t>(rejectBackoff_ * 2, 60000);
  }
  void servicesNext() {  // connected: wait for BlueZ to have read the radio's services
    st_ = St::Resolving;
    deadline_.in(20000);
    auto d = devs_.find(devPath_);
    if (d != devs_.end() && d->second.resolved) setupGatt();
  }
  void setupGatt() {
    st_ = St::Setup;
    deadline_.in(20000);
    uint32_t my = attempt_;
    getObjects([this, my](bool ok, Objects &objs) {
      if (my != attempt_ || st_ != St::Setup) return;
      if (!ok) return failed(Fail::Connect, "couldn't list the radio's services");
      std::string svc;
      for (auto &[path, ifs] : objs) {
        auto s = ifs.find("org.bluez.GattService1");
        if (s != ifs.end() && s->second.uuid && lower(*s->second.uuid) == NUS_SVC && s->second.device && *s->second.device == devPath_) {
          svc = path;
          break;
        }
      }
      std::vector<std::string> txFlags, rxFlags;
      txPath_.clear();
      rxPath_.clear();
      rxMtu_.reset();
      minMtu_ = 0;
      for (auto &[path, ifs] : objs) {
        auto c = ifs.find(CHAR);
        if (svc.empty() || c == ifs.end() || !c->second.uuid || !c->second.service || *c->second.service != svc) continue;
        std::string u = lower(*c->second.uuid);
        if (u == NUS_TX && txPath_.empty()) {
          txPath_ = path;
          txFlags = c->second.flags.value_or(std::vector<std::string>());
        } else if (u == NUS_RX && rxPath_.empty()) {
          rxPath_ = path;
          rxFlags = c->second.flags.value_or(std::vector<std::string>());
          rxMtu_ = c->second.mtu;
        }
      }
      rxWnr_ = has(rxFlags, "write-without-response");
      rxWrite_ = has(rxFlags, "write");
      if (txPath_.empty() || rxPath_.empty() || !(has(txFlags, "notify") || has(txFlags, "indicate")) || !(rxWnr_ || rxWrite_))
        return failed(Fail::NotMeshCore, "no Nordic UART service with a notify and a write characteristic");
      acquireNotify(my);
    });
  }
  // A socket from AcquireNotify/AcquireWrite: ours to keep (the message owns the one it carries), and it
  // must keep each notification and each write whole, one packet each.
  static int takeSocket(int fd) {
    int type = 0;
    socklen_t len = sizeof type;
    if (fd < 0 || getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &len) != 0 || type != SOCK_SEQPACKET) return -1;
    int mine = fcntl(fd, F_DUPFD_CLOEXEC, 3);
    if (mine >= 0) fcntl(mine, F_SETFL, fcntl(mine, F_GETFL) | O_NONBLOCK);
    return mine;
  }
  void acquireNotify(uint32_t my) {
    bz(txPath_, CHAR, "AcquireNotify", 10000, [](sd_bus_message *m) { return sd_bus_message_append(m, "a{sv}", 0); },
       [this, my](sd_bus_message *m, const sd_bus_error *e) {
         if (my != attempt_ || st_ != St::Setup) return;
         int fd = -1;
         uint16_t mtu = 0;
         if (!e && sd_bus_message_read(m, "hq", &fd, &mtu) > 0 && (nfd_ = takeSocket(fd)) >= 0) {
           if (sd_event_add_io(ev_, &nsrc_, nfd_, EPOLLIN, onNotifySocket, this) < 0) return failed(Fail::Connect, "couldn't watch the notification socket");
           sd_event_source_set_enabled(nsrc_, SD_EVENT_OFF);  // frames count from BE_CONNECTED on: linked() turns it on
           notifyHow_ = "AcquireNotify (MTU " + std::to_string(mtu) + ")";
           noteMtu(mtu);
           return acquireWrite(my);
         }
         if (e && authError(errName(e))) return failed(authFail(), std::string("couldn't subscribe to the radio: ") + errName(e));
         Serial.printf("[ble] AcquireNotify isn't usable (%s): using StartNotify\n", e ? errName(e) : "no packet socket in the answer");
         bz(txPath_, CHAR, "StartNotify", 10000, nullptr, [this, my](sd_bus_message *, const sd_bus_error *e2) {
           if (my != attempt_ || st_ != St::Setup) return;
           if (e2)
             return failed(authError(errName(e2)) ? authFail() : Fail::Connect, std::string("couldn't subscribe to the radio: ") + errName(e2));
           notifyByValue_ = true;
           notifyHow_ = "StartNotify";
           acquireWrite(my);
         });
       });
  }
  void acquireWrite(uint32_t my) {
    writeType_ = rxWrite_ ? "request" : "command";
    writeHow_ = std::string("WriteValue (") + writeType_ + ")";
    // An ATT write carries MTU - 3 bytes and a frame must go in one write. With a smaller MTU,
    // WriteValue lets BlueZ use a long write instead.
    if (rxMtu_) noteMtu(*rxMtu_);
    if (!rxWnr_ || (rxMtu_ && *rxMtu_ < MAX_FRAME + 3)) return linked();
    bz(rxPath_, CHAR, "AcquireWrite", 10000, [](sd_bus_message *m) { return sd_bus_message_append(m, "a{sv}", 0); },
       [this, my](sd_bus_message *m, const sd_bus_error *e) {
         if (my != attempt_ || st_ != St::Setup) return;
         int fd = -1;
         uint16_t mtu = 0;
         if (e || sd_bus_message_read(m, "hq", &fd, &mtu) <= 0 || (wfd_ = takeSocket(fd)) < 0) {
           Serial.printf("[ble] AcquireWrite isn't usable (%s): using WriteValue\n", e ? errName(e) : "no packet socket in the answer");
           return linked();
         }
         noteMtu(mtu);
         if (mtu < MAX_FRAME + 3) {
           Serial.printf("[ble] the radio's MTU (%u) is too small to send a whole frame without a response: using WriteValue\n", (unsigned)mtu);
           close(wfd_);
           wfd_ = -1;
           writeHold_.in(500);  // BlueZ takes its write lock back when it sees the socket close
           return linked();
         }
         if (sd_event_add_io(ev_, &wsrc_, wfd_, 0, onWriteSocket, this) < 0) return failed(Fail::Connect, "couldn't watch the write socket");
         writeHow_ = "AcquireWrite (MTU " + std::to_string(mtu) + ")";
         linked();
       });
  }
  void noteMtu(uint16_t mtu) {
    if (mtu && (!minMtu_ || mtu < minMtu_)) minMtu_ = mtu;
  }
  void linked() {
    st_ = St::Linked;
    saveRadio(lower(devAddr_));
    rejected_.clear();
    lastPinFail_.clear();
    saidUnpaired_.clear();
    repairOk_ = repairRemoved_ = attemptWasPair_ = false;
    held_.reset();
    rejectBackoff_ = 5000;
    clearWrites();  // anything queued for the previous connection is stale
    linkedAt_ = millis();
    frames_ = 0;
    warned_ = saidEmpty_ = false;
    if (nsrc_) sd_event_source_set_enabled(nsrc_, SD_EVENT_ON);
    Serial.printf("[ble] connected to %s (%s): frames in by %s, out by %s\n", devName_.c_str(), devAddr_.c_str(), notifyHow_.c_str(),
                  writeHow_.c_str());
    // ATT carries MTU - 3 bytes a packet. MeshCore's ESP32 firmware asks for an MTU of 176 itself, so
    // its frames of 174-176 bytes never arrive whole whatever we do; a smaller MTU cuts more of them.
    if (minMtu_ && minMtu_ < MAX_FRAME + 3)
      Serial.printf("[ble] the link's MTU is %u: a notification carries at most %u bytes, so the radio's longest frames (up to %u) can arrive cut short\n",
                    (unsigned)minMtu_, (unsigned)minMtu_ - 3, (unsigned)MAX_FRAME);
    auto d = devs_.find(devPath_);
    if (d != devs_.end() && d->second.bonded && !*d->second.bonded)
      Serial.printf("[ble] BlueZ paired with %s without keeping the pairing (is the adapter's Bondable off?): "
                    "after this link it will need Forget radio or a new PIN\n", devName_.c_str());
    postLink(BE_CONNECTED, devName_);
  }
  // A failed try. The pairing BlueZ holds is never removed here: out of range, a timeout or a refused
  // key all leave it as it is (see connectTo()).
  void failed(Fail kind, const std::string &why) {
    std::string name = devName_;
    Serial.printf("[ble] %s %s failed: %s\n", kind == Fail::Pin ? "pairing with" : "connecting to", name.c_str(), why.c_str());
    dropLink(why, true);
    if (kind == Fail::KeyRejected) return keyRejected();
    if (kind == Fail::NotMeshCore) {
      show(st::R_ERROR, name + " doesn't look like MeshCore companion firmware");
      nextTry_.in(6000);
      return;
    }
    if (kind == Fail::Pin) {
      lastPinFail_ = lower(devAddr_);
      show(st::R_ERROR, pinText(name));
    } else {
      say(st::R_ERROR, "Couldn't connect to " + name + ", retrying...");
    }
    nextTry_.in(kind == Fail::Pin ? 6000 : 3000);
  }
  // Ends the connection or attempt. disconnect: also tell BlueZ to drop the link (not needed when it
  // told us the link is gone).
  void dropLink(const std::string &why, bool disconnect) {
    bool wasLinked = st_ == St::Linked;
    // A StartNotify session belongs to our bus connection, not to the link: end it, or it could look
    // like another program listening to the radio (checkLink()) if BlueZ connects the radio again.
    if (notifyByValue_ && !txPath_.empty() && !owner_.empty()) bz(txPath_, CHAR, "StopNotify", 5000, nullptr, ignore);
    closeData();
    if (disconnect && !devPath_.empty() && !owner_.empty()) {
      if (!pairingPath_.empty()) bz(devPath_, DEVICE, "CancelPairing", 5000, nullptr, ignore);
      bz(devPath_, DEVICE, "Disconnect", 10000, nullptr, ignore);
    }
    pairingPath_.clear();
    attempt_++;
    st_ = St::Idle;
    usbCheck_.off();  // a USB radio plugged in meanwhile takes over now
    if (wasLinked) {
      Serial.printf("[ble] lost the link to %s (%s)\n", devName_.c_str(), why.c_str());
      postLink(BE_DISCONNECTED, why);
    }
  }
  void closeData() {
    if (!out_.empty()) countDroppedWrite();  // half way into the write socket: lost with the link
    if (nsrc_) nsrc_ = sd_event_source_unref(nsrc_);
    if (wsrc_) wsrc_ = sd_event_source_unref(wsrc_);
    if (nfd_ >= 0) close(nfd_);
    if (wfd_ >= 0) close(wfd_);
    nfd_ = wfd_ = -1;
    out_.clear();
    writing_ = notifyByValue_ = false;
    txPath_.clear();
    rxPath_.clear();
  }
  void removeDevice(const std::string &path) {
    if (path.empty() || adapter_.empty() || owner_.empty()) return;
    bz(adapter_, ADAPTER, "RemoveDevice", 10000, [path](sd_bus_message *m) { return sd_bus_message_append(m, "o", path.c_str()); },
       [path](sd_bus_message *, const sd_bus_error *e) {
         if (e) Serial.printf("[ble] BlueZ couldn't remove %s: %s\n", path.c_str(), errName(e));
         else Serial.printf("[ble] removed %s from BlueZ, with its pairing\n", path.c_str());
       });
  }
  // Forget pressed while on USB (or before an adapter was found): remove those radios now. A radio
  // BlueZ has no object for has no pairing to remove either.
  void removeUnpaired() {
    std::set<std::string> paths;  // each once, though Forget may have listed it twice
    for (auto &a : unpair_)
      for (auto &[path, d] : devs_)
        if (sameAddr(d.address, a)) paths.insert(path);
    for (auto &p : paths) removeDevice(p);
    unpair_.clear();
  }
  void doForget() {
    std::string a = forgetSavedRadio();
    Serial.printf("[ble] forgetting the paired radio%s\n", a.empty() ? " (none was saved)" : "");
    if (!a.empty()) unpair_.push_back(a);
    if (busy() && !devAddr_.empty()) unpair_.push_back(devAddr_);
    if (!rejected_.empty() && !sameAddr(rejected_, a)) unpair_.push_back(rejected_);  // a radio that refused us, saved or not
    if (busy()) dropLink("forgotten", true);
    if (st_ == St::Scanning) {
      stopScan();
      st_ = St::Idle;
    }
    rejected_.clear();
    lastPinFail_.clear();
    saidUnpaired_.clear();
    repairOk_ = repairRemoved_ = false;
    held_.reset();
    otherDone();  // nothing to wait for: the radio is no longer ours (and BlueZ is told to remove it)
    rejectBackoff_ = 5000;
    scanBackoff_ = 5000;
    nextScan_.off();
    nextTry_.off();
    if (st_ == St::Idle) removeUnpaired();  // else when the adapter is ready
  }

  // ---- the radio's data
  static int onNotifySocket(sd_event_source *, int fd, uint32_t revents, void *ud) {
    Ble *b = (Ble *)ud;
    if (b->st_ != St::Linked || fd != b->nfd_) return 0;
    uint8_t buf[512];
    for (;;) {
      ssize_t n = recv(fd, buf, sizeof buf, MSG_DONTWAIT | MSG_TRUNC);  // MSG_TRUNC: n is the packet's real size
      if (n < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) break;
        b->dropLink(std::string("notification socket: ") + strerror(errno), true);
        return 0;
      }
      if (n == 0) {  // an empty packet, or BlueZ closed its end (then the hang-up below says so)
        if (!(revents & (EPOLLHUP | EPOLLERR))) b->gotFrame(buf, 0);
        break;
      }
      b->gotFrame((size_t)n <= sizeof buf ? buf : nullptr, (size_t)n);
    }
    if (revents & (EPOLLHUP | EPOLLERR)) b->dropLink("the radio disconnected", true);
    return 0;
  }
  void gotFrame(const uint8_t *d, size_t n) {
    if (n == 0) {  // carries no frame, as a 0-length frame on USB: skipped, not counted (said once a link)
      if (!saidEmpty_) Serial.printf("[ble] ignored an empty notification from %s\n", devName_.c_str());
      saidEmpty_ = true;
      return;
    }
    if (!d || n > MAX_FRAME) {  // never passed on cut short: dropped whole, counted and logged
      countDropped();
      Serial.printf("[ble] dropped a %u-byte notification from the radio: bigger than a MeshCore frame (%u)\n", (unsigned)n, (unsigned)MAX_FRAME);
      return;
    }
    if (!frames_++)  // the same line as USB's (radio_serial.cpp)
      Serial.printf("[ble] %s is answering (first reply after %u ms, code %u)\n", devName_.c_str(), (unsigned)(millis() - linkedAt_), (unsigned)d[0]);
    postFrame(d, n);
  }
  static int onWriteSocket(sd_event_source *, int fd, uint32_t revents, void *ud) {
    Ble *b = (Ble *)ud;
    if (b->st_ != St::Linked || fd != b->wfd_) return 0;
    if (revents & (EPOLLHUP | EPOLLERR)) b->dropLink("the radio disconnected", true);
    else b->pumpWrites();
    return 0;
  }
  void pumpWrites() {
    if (st_ != St::Linked || !writeHold_.due()) return;
    if (wfd_ >= 0) {
      for (;;) {
        if (out_.empty() && !takeWrite(out_)) break;
        ssize_t n = send(wfd_, out_.data(), out_.size(), MSG_DONTWAIT | MSG_NOSIGNAL);
        if (n == (ssize_t)out_.size()) {
          out_.clear();
          continue;
        }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
          sd_event_source_set_io_events(wsrc_, EPOLLOUT);  // wait until it takes more
          return;
        }
        Serial.printf("[ble] writing to %s failed: %s\n", devName_.c_str(), n < 0 ? strerror(errno) : "part of a frame was sent");
        return dropLink("write failed", true);  // closeData() counts the frame
      }
      sd_event_source_set_io_events(wsrc_, 0);
      return;
    }
    if (writing_) return;  // one WriteValue at a time, in order
    std::vector<uint8_t> f;
    if (!takeWrite(f)) return;
    writing_ = true;
    uint32_t my = attempt_;
    size_t len = f.size();
    const char *type = writeType_;
    bz(rxPath_, CHAR, "WriteValue", 10000,
       [&f, type](sd_bus_message *m) {
         int r = sd_bus_message_append_array(m, 'y', f.data(), f.size());
         return r < 0 ? r : sd_bus_message_append(m, "a{sv}", 1, "type", "s", type);
       },
       [this, my, len](sd_bus_message *, const sd_bus_error *e) {
         if (my != attempt_) return;
         writing_ = false;
         if (e) {  // the link going down arrives as its own signal; this frame is lost either way
           countDroppedWrite();
           Serial.printf("[ble] a %u-byte write to the radio failed: %s\n", (unsigned)len, errName(e));
         }
         pumpWrites();
       });
  }

  // ---- the event loop's own sources
  static int onWake(sd_event_source *, int, uint32_t, void *ud) {
    Ble *b = (Ble *)ud;
    drainWake();
    if (!b->ending_) b->check();
    if (!b->ending_) b->pumpWrites();
    return 0;
  }
  static int onTick(sd_event_source *s, uint64_t, void *ud) {
    ((Ble *)ud)->tick();
    sd_event_source_set_time_relative(s, 250 * 1000);
    sd_event_source_set_enabled(s, SD_EVENT_ONESHOT);
    return 0;
  }
  // What the UI asked for: MESHtop quitting, radio off, a new radio name, Forget; and whether USB should
  // take over.
  void check() {
    if (stopReq) return finish(BleEnd::Off, "MESHtop is stopping");
    Settings s = settings();
    if (!s.on) return finish(BleEnd::Off, "the radio was switched off");
    if (reopenReq.exchange(false)) {  // the radio name changed
      if (usbWanted_()) return finish(BleEnd::Usb, "the radio name is now a USB port");
      scanBackoff_ = 5000;  // a new name to look for: look now
      nextScan_.off();
    }
    if (forgetReq.exchange(false)) doForget();
    if (repairReq.exchange(false)) {  // a new PIN: the go-ahead to pair once more, for a while
      uint32_t at = repairAt;
      if (st_ == St::Linked) {
        Serial.println("[ble] a new PIN: the radio is connected with the pairing it has, so nothing changes");
      } else {
        Serial.printf("[ble] a new PIN: the next try may pair the radio again, once, within %s\n", howLong(repairWindowMs).c_str());
        repairOk_ = true;
        repairAt_ = at;
        repairRemoved_ = false;
        held_.reset();
        saidUnpaired_.clear();
        rejectBackoff_ = scanBackoff_ = 5000;
        nextScan_.off();
        nextTry_.off();
      }
    }
    if (!busy() && usbCheck_.due()) {
      usbCheck_.in(3000);
      if (usbWanted_()) return finish(BleEnd::Usb, "a USB radio was plugged in");
    }
  }
  void tick() {
    while (!unsent_.empty()) {
      auto u = std::move(unsent_.front());
      unsent_.erase(unsent_.begin());
      sd_bus_error e = SD_BUS_ERROR_MAKE_CONST(SD_BUS_ERROR_FAILED, "not sent");
      u.first(nullptr, &e);
    }
    if (ending_) {
      if (closing_ <= 0 || closeBy_.due()) sd_event_exit(ev_, 0);
      return;
    }
    if (broken_ || sd_bus_is_open(bus_) <= 0) {
      Serial.println("[ble] lost the connection to the system bus: reconnecting");
      if (st_ == St::Linked) postLink(BE_DISCONNECTED, "lost the system bus");
      closeData();
      sd_event_exit(ev_, 0);
      return;
    }
    check();
    if (ending_) return;
    consent();  // says when an unused go-ahead runs out
    if (!owner_.empty() && !agentUp_ && !agentAsking_ && agentRetry_.due()) registerAgent();
    switch (st_) {
      case St::NoBlueZ:
        if (ownerRetry_.due()) askOwner();
        break;
      case St::Listing:
      case St::NoAdapter:
      case St::PowerOn:
        if (adapterRetry_.due()) findAdapter();
        break;
      case St::Idle:
        if (!unpair_.empty()) removeUnpaired();
        if (!checkingLink_ && nextTry_.due() && nextScan_.due()) startScan();
        break;
      case St::Scanning:
        if (scanEnd_.due()) finishScan();
        break;
      case St::Connecting:
      case St::Resolving:
      case St::Setup:
        if (deadline_.due()) failed(Fail::Connect, "timed out");
        break;
      case St::Linked:
        if (!frames_ && !warned_ && millis() - linkedAt_ > 10000) {
          warned_ = true;
          Serial.printf("[ble] no frames from %s after 10 s. Is it running companion BLE firmware?\n", devName_.c_str());
        }
        pumpWrites();
        break;
      default:
        break;
    }
  }
  // Stop: let go of the radio and of BlueZ (disconnect, stop scanning, unregister the agent), give
  // those calls up to 3 s, then leave the loop.
  void finish(BleEnd end, const char *why) {
    if (ending_) return;
    ending_ = end;
    Serial.printf("[ble] stopping: %s\n", why);
    bool wasLinked = st_ == St::Linked;
    closeData();
    auto closingCall = [this](const std::string &path, const char *iface, const char *member, std::function<int(sd_bus_message *)> args) {
      closing_++;
      bz(path, iface, member, 3000, args, [this](sd_bus_message *, const sd_bus_error *) {
        if (--closing_ <= 0) sd_event_exit(ev_, 0);
      });
    };
    if (!owner_.empty()) {
      if (busy() && !devPath_.empty()) {
        if (!pairingPath_.empty()) closingCall(devPath_, DEVICE, "CancelPairing", nullptr);
        closingCall(devPath_, DEVICE, "Disconnect", nullptr);
      }
      if (scanning_) closingCall(adapter_, ADAPTER, "StopDiscovery", nullptr);
      if (agentUp_)
        closingCall("/org/bluez", "org.bluez.AgentManager1", "UnregisterAgent",
                    [](sd_bus_message *m) { return sd_bus_message_append(m, "o", AGENT_PATH); });
    }
    pairingPath_.clear();
    attempt_++;
    st_ = St::Closing;
    closeBy_.in(3000);
    if (wasLinked) postLink(BE_DISCONNECTED, why);
    if (closing_ <= 0) sd_event_exit(ev_, 0);
  }
};

const sd_bus_vtable agentVtable[] = {
    SD_BUS_VTABLE_START(0),
    // UNPRIVILEGED: sd-bus would otherwise refuse callers without CAP_SYS_ADMIN, and bluetoothd usually
    // runs without it. Who may call is checked in each method instead: BlueZ's unique name only.
    SD_BUS_METHOD("Release", "", "", Ble::agentRelease, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("RequestPinCode", "o", "s", Ble::agentRefuse, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("DisplayPinCode", "os", "", Ble::agentRefuse, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("RequestPasskey", "o", "u", Ble::agentPasskey, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("DisplayPasskey", "ouq", "", Ble::agentRefuse, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("RequestConfirmation", "ou", "", Ble::agentRefuse, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("RequestAuthorization", "o", "", Ble::agentRefuse, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("AuthorizeService", "os", "", Ble::agentRefuse, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("Cancel", "", "", Ble::agentCancel, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_VTABLE_END};

int refuse(sd_bus_error *err, const char *method, const char *dev, const char *why) {
  Serial.printf("[ble] pairing agent: refused %s for %s: %s\n", method ? method : "?", dev && *dev ? dev : "-", why);
  return sd_bus_error_set(err, "org.bluez.Error.Rejected", "Refused by MESHtop");
}
// The PIN goes to BlueZ for the radio we are pairing, and to nothing and no one else.
int Ble::agentPasskey(sd_bus_message *m, void *ud, sd_bus_error *err) {
  Ble *b = (Ble *)ud;
  const char *dev = nullptr;
  int r = sd_bus_message_read(m, "o", &dev);
  if (r < 0) return r;
  if (!b->fromBlueZ(m)) return refuse(err, "RequestPasskey", dev, "the request didn't come from BlueZ");
  if (b->pairingPath_.empty() || b->pairingPath_ != dev) return refuse(err, "RequestPasskey", dev, "it isn't the radio we're pairing");
  uint32_t pin = settings().pin;
  if (pin > 999999) return refuse(err, "RequestPasskey", dev, "the PIN setting has more than 6 digits");
  b->show(st::R_PAIRING, "Pairing with " + b->devName_ + "...");
  Serial.printf("[ble] gave our PIN to BlueZ for %s, the radio we're pairing\n", b->devName_.c_str());
  return sd_bus_reply_method_return(m, "u", pin);
}
// Everything else an agent can be asked would grant something (a PIN code, a yes to a passkey shown on
// another device, a service or a pairing for someone else), or needs a display we don't have: refused.
// LE passkey pairing, the radio's kind, only ever uses RequestPasskey.
int Ble::agentRefuse(sd_bus_message *m, void *, sd_bus_error *err) {
  const char *dev = nullptr;
  const char *sig = sd_bus_message_get_signature(m, 1);
  if (sig && sig[0] == 'o' && sd_bus_message_read(m, "o", &dev) < 0) dev = nullptr;
  return refuse(err, sd_bus_message_get_member(m), dev, "MESHtop answers only PIN requests for its own radio");
}
int Ble::agentRelease(sd_bus_message *m, void *ud, sd_bus_error *err) {
  Ble *b = (Ble *)ud;
  if (!b->fromBlueZ(m)) return refuse(err, "Release", nullptr, "the request didn't come from BlueZ");
  b->agentUp_ = false;  // BlueZ dropped it: tick() registers it again
  b->agentRetry_.in(1000);
  Serial.println("[ble] BlueZ released our pairing agent");
  return sd_bus_reply_method_return(m, "");
}
int Ble::agentCancel(sd_bus_message *m, void *ud, sd_bus_error *err) {
  Ble *b = (Ble *)ud;
  if (!b->fromBlueZ(m)) return refuse(err, "Cancel", nullptr, "the request didn't come from BlueZ");
  Serial.println("[ble] BlueZ cancelled its PIN request");
  return sd_bus_reply_method_return(m, "");
}

std::optional<BleEnd> Ble::run() {
  static bool saidNoBus = false;  // every 5 s until it's there: say it once
  int r = sd_event_new(&ev_);
  if (r >= 0) r = sd_bus_open_system(&bus_);
  if (r < 0) {
    if (!saidNoBus) Serial.printf("[ble] can't reach the system bus (D-Bus): %s. Bluetooth needs it\n", strerror(-r));
    saidNoBus = true;
    show(st::R_ERROR, "Can't reach Bluetooth: the system message bus (D-Bus) isn't available. Retrying...");
    return std::nullopt;
  }
  saidNoBus = false;
  const char *step = "attach to the event loop";
  if ((r = sd_bus_attach_event(bus_, ev_, SD_EVENT_PRIORITY_NORMAL)) >= 0 && (step = "subscribe to BlueZ's signals") && (r = addMatches()) >= 0 &&
      (step = "offer the pairing agent") && (r = sd_bus_add_object_vtable(bus_, nullptr, AGENT_PATH, "org.bluez.Agent1", agentVtable, this)) >= 0 &&
      (step = "watch for the UI") && (r = sd_event_add_io(ev_, &wake_, wakeFd(), EPOLLIN, onWake, this)) >= 0 && (step = "start the timer"))
    r = sd_event_add_time_relative(ev_, &tick_, CLOCK_MONOTONIC, 250 * 1000, 50 * 1000, onTick, this);
  if (r < 0) {
    Serial.printf("[ble] couldn't %s: %s\n", step, strerror(-r));
    return std::nullopt;
  }
  askOwner();
  r = sd_event_loop(ev_);
  if (r < 0) Serial.printf("[ble] the event loop stopped: %s\n", strerror(-r));
  return ending_;
}

}  // namespace

bool bluetoothBuilt() { return true; }

BleEnd runBle(bool (*usbWanted)(), std::vector<std::string> &unpair) {
  for (;;) {
    std::optional<BleEnd> end;
    {
      Ble b(usbWanted, unpair);
      end = b.run();
    }
    if (end) return *end;
    // no system bus, or it dropped: try again in 5 s, unless told to stop meanwhile
    for (uint32_t t0 = millis(); millis() - t0 < 5000; delay(250)) {
      if (!settings().on || stopReq) return BleEnd::Off;
      if (usbWanted()) return BleEnd::Usb;
    }
  }
}

}  // namespace bleradio

#else  // built without libsystemd: USB only

namespace bleradio {

bool bluetoothBuilt() { return false; }

// Only reached with MESHTOP_RADIO=ble: otherwise ble_linux.cpp's choose() stays on USB.
BleEnd runBle(bool (*usbWanted)(), std::vector<std::string> &) {
  static bool said = false;
  if (!said) Serial.println("[ble] this MESHtop was built without Bluetooth (libsystemd-dev wasn't installed): USB radios only");
  said = true;
  status(st::R_ERROR, "Bluetooth support wasn't built (install libsystemd-dev and rebuild)");
  for (;;) {
    if (!settings().on || stopReq) return BleEnd::Off;
    if (usbWanted()) return BleEnd::Usb;
    if (forgetReq.exchange(false)) forgetSavedRadio();
    delay(500);
  }
}

}  // namespace bleradio

#endif
