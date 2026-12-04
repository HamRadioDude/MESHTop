// MESHtop on Linux: Preferences, kept as text files (see Preferences.h).
#include "Preferences.h"

#include <fcntl.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <mutex>

#include "../paths.h"

// One lock for all namespaces, held from begin() to end(): the UI thread and the network thread both
// use Preferences, and two of them editing the same file at once would lose one side's changes.
// (Today every caller opens one namespace and closes it before the next; the lock is recursive only so
// that a future nested open on the same thread would work instead of freezing.)
static std::recursive_mutex prefsMtx;

static std::string fileFor(const std::string &ns) { return lx::dataDir() + "/nvs/" + ns + ".txt"; }

// key<TAB>value, one per line; backslash, newline and tab in values are escaped
static std::string esc(const std::string &s) {
  std::string o;
  for (char c : s) {
    if (c == '\\') o += "\\\\";
    else if (c == '\n') o += "\\n";
    else if (c == '\t') o += "\\t";
    else if (c == '\r') o += "\\r";
    else o += c;
  }
  return o;
}
static std::string unesc(const std::string &s) {
  std::string o;
  for (size_t i = 0; i < s.size(); i++) {
    if (s[i] != '\\' || i + 1 == s.size()) {
      o += s[i];
      continue;
    }
    char n = s[++i];
    o += n == 'n' ? '\n' : n == 't' ? '\t' : n == 'r' ? '\r' : n;
  }
  return o;
}

bool Preferences::begin(const char *ns, bool readOnly) {
  end();
  prefsMtx.lock();
  ns_ = ns;
  readOnly_ = readOnly;
  open_ = true;
  dirty_ = false;
  kv_.clear();
  std::ifstream f(fileFor(ns_));
  std::string line;
  while (std::getline(f, line)) {
    size_t tab = line.find('\t');
    if (tab == std::string::npos || tab == 0) continue;
    kv_[line.substr(0, tab)] = unesc(line.substr(tab + 1));
  }
  return true;
}

// Saving: write a new file beside the old one, flush it to the card, then swap it in with rename().
// A power cut (common on a Pi) leaves either the old settings or the new ones, never a half-written
// file; and if the write fails (card full, card pulled) the old file is left as it was.
static bool writeFile(const std::string &path, const std::map<std::string, std::string> &kv) {
  std::string tmp = path + ".new";
  lx::makeParents(path);
  FILE *f = fopen(tmp.c_str(), "w");
  if (!f) return false;
  bool ok = true;
  for (auto &e : kv) ok = fprintf(f, "%s\t%s\n", e.first.c_str(), esc(e.second).c_str()) > 0 && ok;
  ok = fflush(f) == 0 && ok;
  ok = fsync(fileno(f)) == 0 && ok;  // on the card before the swap, not just in the OS's cache
  ok = fclose(f) == 0 && ok;
  if (ok && std::rename(tmp.c_str(), path.c_str()) == 0) {
    // The rename itself lives in the folder: flush that too, or a power cut right after a save can
    // still bring back the old file. (Failing here doesn't matter: the new file is already in place.)
    std::string dir = path.substr(0, path.rfind('/'));
    int dfd = open(dir.empty() ? "/" : dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dfd >= 0) {
      fsync(dfd);
      close(dfd);
    }
    return true;
  }
  unlink(tmp.c_str());
  return false;
}

void Preferences::end() {
  if (!open_) return;
  if (dirty_ && !readOnly_ && !writeFile(fileFor(ns_), kv_))
    fprintf(stderr, "[prefs] couldn't save %s: %s (the previous settings are kept)\n", fileFor(ns_).c_str(), strerror(errno));
  open_ = false;
  kv_.clear();
  prefsMtx.unlock();  // taken in begin(): one namespace open at a time, process-wide
}

bool Preferences::clear() {
  if (!open_ || readOnly_) return false;
  kv_.clear();
  dirty_ = true;
  return true;
}
bool Preferences::isKey(const char *k) { return open_ && kv_.count(k); }
bool Preferences::remove(const char *k) {
  if (!open_ || readOnly_ || !kv_.erase(k)) return false;
  dirty_ = true;
  return true;
}
String Preferences::getString(const char *k, const char *def) {
  auto it = kv_.find(k);
  return it == kv_.end() ? String(def) : String(it->second);
}
int32_t Preferences::getInt(const char *k, int32_t def) {
  auto it = kv_.find(k);
  return it == kv_.end() ? def : (int32_t)strtol(it->second.c_str(), nullptr, 10);
}
bool Preferences::getBool(const char *k, bool def) {
  auto it = kv_.find(k);
  return it == kv_.end() ? def : it->second == "1";
}
uint8_t Preferences::getUChar(const char *k, uint8_t def) {
  auto it = kv_.find(k);
  return it == kv_.end() ? def : (uint8_t)strtoul(it->second.c_str(), nullptr, 10);
}
size_t Preferences::put(const char *k, const std::string &v) {
  if (!open_ || readOnly_) return 0;
  auto it = kv_.find(k);
  if (it == kv_.end() || it->second != v) {
    kv_[k] = v;
    dirty_ = true;
  }
  return v.size() ? v.size() : 1;
}
size_t Preferences::putString(const char *k, const char *v) { return put(k, v ? v : ""); }
size_t Preferences::putInt(const char *k, int32_t v) { return put(k, std::to_string(v)); }
size_t Preferences::putBool(const char *k, bool v) { return put(k, v ? "1" : "0"); }
size_t Preferences::putUChar(const char *k, uint8_t v) { return put(k, std::to_string(v)); }
