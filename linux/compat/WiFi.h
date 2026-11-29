// MESHtop on Linux: the operating system owns the network, so the Wi-Fi calls main.cpp makes do nothing.
#pragma once
enum WiFiMode_t { WIFI_OFF = 0, WIFI_STA = 1 };
struct WiFiClass {
  void mode(WiFiMode_t) {}
  void disconnect(bool = false, bool = false) {}
};
extern WiFiClass WiFi;
