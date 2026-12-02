// MESHtop on Linux: the operating system owns the network, so the Wi-Fi calls main.cpp makes do nothing.
#pragma once
enum WiFiMode_t { WIFI_OFF = 0, WIFI_STA = 1 };
enum wl_status_t { WL_CONNECTED = 3, WL_DISCONNECTED = 6 };
struct WiFiClass {
  void mode(WiFiMode_t) {}
  void disconnect(bool = false, bool = false) {}
  // main.cpp asks before it sends map tile requests that need the internet (3.1.39). The network thread
  // already handles being offline for every request, so the answer here is always yes.
  wl_status_t status() { return WL_CONNECTED; }
};
extern WiFiClass WiFi;
