// MESHtop on Linux: what the radio link's three files share.
//   ble_linux.cpp     the bleradio:: functions main.cpp calls, the queues, and which link to use (USB or Bluetooth)
//   radio_serial.cpp  a radio plugged in by USB (companion USB firmware)
//   radio_ble.cpp     a radio over Bluetooth, through BlueZ (companion BLE firmware)
// Everything here runs on the one radio thread, except where it says otherwise.
#pragma once
#include <atomic>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "device/ble_radio.h"

namespace bleradio {

// MeshCore's MAX_FRAME_SIZE since its "+4 for transport codes" change (firmware before that: 172)
static constexpr size_t MAX_FRAME = 176;

// ---- radio -> UI
void post(Event *e);
void status(st::RadioState s, const std::string &t);
void postFrame(const uint8_t *data, size_t len);
void postLink(EvType type, const std::string &text);  // BE_CONNECTED (text = radio name) or BE_DISCONNECTED (why)
void countDropped();       // a frame from the radio lost, for a reason the log line gives (droppedFrames())
void countDroppedWrite();  // a frame for the radio lost, likewise
uint32_t droppedWrites();

// ---- UI -> radio
bool takeWrite(std::vector<uint8_t> &f);  // the oldest frame the UI wants sent
void clearWrites();                       // on a new connection: anything queued for the last one is stale

// ---- the settings, as the radio thread sees them
struct Settings {
  bool on = false;
  uint32_t pin = 123456;  // 0 in the settings means MeshCore's default, 123456
  std::string name;       // the "Radio name" setting: a /dev path (USB) or part of a Bluetooth name
};
Settings settings();
extern std::atomic<bool> reopenReq;  // the radio name changed: start the link over (and choose again)
extern std::atomic<bool> forgetReq;  // forget(): drop the remembered radio
// A new PIN: the user's go-ahead to pair the remembered radio again, given at millis() repairAt and good
// for repairWindowMs (10 min; tests shorten it). Forget radio needs none: it makes the next pairing a first one.
extern std::atomic<bool> repairReq;
extern std::atomic<uint32_t> repairAt;
extern uint32_t repairWindowMs;
extern std::atomic<bool> stopReq;    // stop(): MESHtop is quitting. Close the link and end the radio thread
int wakeFd();                        // readable after the UI calls write(), configure(), forget() or stop()
void drainWake();

// ---- MESHtop quitting (lx::quit() calls this: on the UI thread, or the network task's for Reset Wi-Fi)
// Closes the radio link and ends the radio thread, waiting at most waitMs for that. True once it has
// ended (or if it never started). Why it matters: BlueZ keeps a Bluetooth link up after the program
// that made it has gone, and a connected radio doesn't advertise, so the next start couldn't find it.
bool stop(uint32_t waitMs);

// ---- the remembered Bluetooth radio ("radio_addr" in the "scopething" settings, as on the panel)
std::string savedRadio();
void saveRadio(const std::string &addr);
std::string forgetSavedRadio();  // removes it; returns what it was ("" if none)

// ---- USB
// Where USB radios are looked for, in order: (folder, name prefix). Tests point it at a folder of their own.
extern std::vector<std::pair<std::string, std::string>> serialSearch;
std::vector<std::string> serialPorts();  // every port found there, in that order
struct SerialEnd {
  uint32_t retryMs = 0;     // how long to wait before choosing a link again
  bool notRadio = false;    // check mode only: this port isn't a MeshCore radio (it stayed silent)
  bool openFailed = false;  // check mode only: it couldn't be opened (ble_linux.cpp decides whether to skip it)
  std::string why;
};
// Runs the USB link on one port until it ends. check: the port was found, not named by the user, so it
// has to answer like a MeshCore radio within 10 s to be kept.
SerialEnd runSerial(const std::string &port, bool check);

// ---- Bluetooth
bool bluetoothBuilt();          // false when built without libsystemd (sd-bus)
extern std::string rfkillDir;  // where rfkill's switches are read (only read): /sys/class/rfkill; tests use their own
enum class BleEnd { Off, Usb };
// Runs the Bluetooth link until the radio is switched off or MESHtop is quitting (Off), or usbWanted()
// says USB should take over (asked while no Bluetooth radio is connected, and when the radio name
// changes). unpair: addresses Forget dropped while on USB, for BlueZ to remove; runBle takes them off
// the list as it does.
BleEnd runBle(bool (*usbWanted)(), std::vector<std::string> &unpair);

}  // namespace bleradio
