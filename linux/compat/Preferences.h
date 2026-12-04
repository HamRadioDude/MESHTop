// MESHtop on Linux: Arduino's Preferences (flash key/value store) as one small text file per namespace,
// <data>/nvs/<namespace>.txt. The key names are the panel's own, so the settings mean the same thing.
#pragma once
#include <cstdint>
#include <map>
#include <string>

#include "Arduino.h"

class Preferences {
 public:
  ~Preferences() { end(); }
  bool begin(const char *ns, bool readOnly = false);
  void end();
  bool clear();
  bool isKey(const char *k);
  bool remove(const char *k);
  String getString(const char *k, const char *def = "");
  int32_t getInt(const char *k, int32_t def = 0);
  bool getBool(const char *k, bool def = false);
  uint8_t getUChar(const char *k, uint8_t def = 0);
  size_t putString(const char *k, const char *v);
  size_t putInt(const char *k, int32_t v);
  size_t putBool(const char *k, bool v);
  size_t putUChar(const char *k, uint8_t v);

 private:
  std::string ns_;
  bool open_ = false, readOnly_ = true, dirty_ = false;
  std::map<std::string, std::string> kv_;
  size_t put(const char *k, const std::string &v);
};
