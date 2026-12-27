// MESHtop on Linux: the network side (replaces device/net.cpp): CoreScope (REST + live feed), place
// search, map tiles from the data folder and the internet, saved chats, and the settings web page.
//
// The CoreScope parsing below is device/net.cpp's own, copied as it is (only the ESP32 memory and task
// calls are gone), so both builds read CoreScope the same way. The transport is libcurl. Wi-Fi belongs
// to the operating system.
//
// Privacy (see CONTRIBUTING.md and tools/privacy_check.py): nothing from the radio is ever sent to the
// network. This file never includes the radio, only GETs, and never sends on the live feed (it answers
// the server's pings, which the WebSocket protocol requires). Every CoreScope request goes through
// getJson() or startWs(), and both stop first when CoreScope is off (radio only).
#include "core/tilemem.h"
#include "core/server.h"
#include "core/webpage.h"
#include "device/net.h"

#include <ArduinoJson.h>
#include <curl/curl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <poll.h>
#include <sys/statvfs.h>
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <fstream>
#include <limits>
#include <map>
#include <mutex>
#include <thread>

#include <Arduino.h>

#include "core/chatlog.h"
#include "core/tiles.h"
#include "device/limits.h"
#include "device/logfile.h"
#include "device/web.h"
#include "paths.h"

#ifndef SCOPETHING_VERSION
#define SCOPETHING_VERSION "dev"
#endif

namespace net {

static const char *UA = "MESHtop/" SCOPETHING_VERSION " (Linux; +https://github.com/HamRadioDude/MESHTop)";

static std::atomic<uint8_t> connState{st::CONN_WAIT};
static std::atomic<bool> clockOk{false};
static std::atomic<uint32_t> tileGen{1};
static std::mutex msgMtx;
static std::string msg = "Starting";

static std::mutex cfgMtx;
static store::DeviceCfg cfg;  // the network thread's copy
static store::DeviceCfg cfgCopy() {
  std::lock_guard<std::mutex> g(cfgMtx);
  return cfg;
}

static void setStatus(st::ConnState s, const std::string &m) {
  static const char *names[] = {"CONNECTING", "LIVE", "OFFLINE", "DEMO"};
  if (connState.exchange(s) != s) Serial.printf("[net] status %s: %s\n", names[s], m.c_str());
  std::lock_guard<std::mutex> g(msgMtx);
  msg = m;
}
st::ConnState conn() { return (st::ConnState)connState.load(); }
std::string connMsg() {
  std::lock_guard<std::mutex> g(msgMtx);
  return msg;
}
bool timeValid() { return clockOk; }
// The panel sets its clock from the radio when it has no internet time. Here the OS owns the clock (NTP, or
// fake-hwclock on a Pi) and the service may not change it, so the radio's time is not used.
bool setTimeFromRadio(uint32_t) { return false; }
bool wifiBusy() { return false; }  // the OS joins networks; Bluetooth never needs to wait for us

// ---- the machine's address (first non-loopback IPv4), for STATUS and the settings link
static std::string ifName, ifAddr;
static bool lookupAddress() {
  ifaddrs *list = nullptr;
  std::string name, addr;
  if (getifaddrs(&list) == 0) {
    for (ifaddrs *i = list; i; i = i->ifa_next) {
      if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET || (i->ifa_flags & IFF_LOOPBACK) || !(i->ifa_flags & IFF_UP)) continue;
      char b[INET_ADDRSTRLEN];
      inet_ntop(AF_INET, &((sockaddr_in *)i->ifa_addr)->sin_addr, b, sizeof b);
      name = i->ifa_name;
      addr = b;
      break;
    }
    freeifaddrs(list);
  }
  std::lock_guard<std::mutex> g(msgMtx);
  ifName = name;
  ifAddr = addr;
  return !addr.empty();
}
static int wifiSignal(const std::string &dev) {  // dBm from /proc/net/wireless, 0 = not Wi-Fi
  std::ifstream f("/proc/net/wireless");
  std::string line;
  while (std::getline(f, line)) {
    size_t c = line.find(':');
    if (c == std::string::npos) continue;
    std::string n = line.substr(0, c);
    n.erase(0, n.find_first_not_of(' '));
    if (n != dev) continue;
    int status = 0;
    float link = 0, level = 0;
    if (sscanf(line.c_str() + c + 1, "%x %f %f", &status, &link, &level) == 3) return (int)level;
  }
  return 0;
}
std::string netInfo() {
  std::string n, a;
  {
    std::lock_guard<std::mutex> g(msgMtx);
    n = ifName;
    a = ifAddr;
  }
  if (a.empty()) return "No network";
  char host[64] = "";
  gethostname(host, sizeof host - 1);
  int dbm = wifiSignal(n);
  char b[160];
  if (dbm) snprintf(b, sizeof b, "%s  %s  %d dBm  %s", host, n.c_str(), dbm, a.c_str());
  else snprintf(b, sizeof b, "%s  %s  %s", host, n.c_str(), a.c_str());
  return b;
}
std::string settingsUrl() {
  std::lock_guard<std::mutex> g(msgMtx);
  std::string host = ifAddr.empty() ? "localhost" : ifAddr;
  int port = lx::httpPort();
  return "http://" + host + (port == 80 ? "" : ":" + std::to_string(port));
}
static std::mutex sdInfoMtx;
static std::string sdInfo = "Looking for maps...";
std::string cardInfo() {
  std::lock_guard<std::mutex> g(sdInfoMtx);
  return sdInfo;
}

// ================================================================ queues
// Four threads talk through these (the ESP32 build used FreeRTOS queues):
//   evQ  results -> the UI (main.cpp's loop() polls it)
//   rqQ  UI requests for CoreScope -> the network thread
//   sdQ  tile reads and chat files -> the card worker
//   dlQ  tiles the data folder didn't have -> the downloader
// Each holds at most 96 items. When one is full the newest item is dropped: the UI must never block.
// A dropped live packet is simply missed; a dropped tile is asked for again by main.cpp after 90 s
// if it's still on screen. Results that matter more (a settings save, a search answer...) wait up to
// 200 ms for room first, as the ESP32 build does; only live packets are dropped straight away.
template <class T>
struct Queue {
  std::mutex m;
  std::condition_variable cv, room;  // cv: something to take; room: space to put
  std::deque<T> q;
  size_t cap = 96;
  bool push(T v, int waitMs = 0, bool always = false) {  // always: past the limit, for what must never be dropped
    {
      std::unique_lock<std::mutex> g(m);
      if (!always && q.size() >= cap &&
          (waitMs <= 0 || !room.wait_for(g, std::chrono::milliseconds(waitMs), [this] { return q.size() < cap; })))
        return false;
      q.push_back(v);
    }
    cv.notify_one();
    return true;
  }
  bool pop(T &v) {
    {
      std::lock_guard<std::mutex> g(m);
      if (q.empty()) return false;
      v = q.front();
      q.pop_front();
    }
    room.notify_one();
    return true;
  }
  bool waitPop(T &v, int ms) {
    {
      std::unique_lock<std::mutex> g(m);
      if (!cv.wait_for(g, std::chrono::milliseconds(ms), [this] { return !q.empty(); })) return false;
      v = q.front();
      q.pop_front();
    }
    room.notify_one();
    return true;
  }
  size_t size() {
    std::lock_guard<std::mutex> g(m);
    return q.size();
  }
};
static Queue<Event *> evQ;
static Queue<Req *> rqQ, sdQ, dlQ;

// Settings numbers (3.1.50, as device/net.cpp): main.cpp numbers the settings each time the server, area, radius
// or data source changes, and leaves out what was fetched under an older number. wantedGen is the number the UI
// has asked for (set at once, from the UI thread); activeGen is the one the network thread works under (from
// the RQ_CONFIG that carries it). Everything posted carries activeGen. Between the two, a node list in progress
// stops, and loads again under the new settings.
static std::atomic<uint32_t> wantedGen{0}, activeGen{0};
void wantDataGen(uint32_t g) { wantedGen = g; }
static bool superseded() { return wantedGen.load() != activeGen.load(); }
static bool dirStopped = false;  // the node list was stopped because the settings changed: not a failure

void post(Event *e) {
  e->dataGen = activeGen;
  if (!evQ.push(e, e->type == EV_PACKET ? 0 : 200)) {
    free(e->pix);
    delete e;
  }
}
bool poll(Event *&e) { return evQ.pop(e); }
void request(Req *r) {
  // map tiles go to the card worker first: reading the disk never waits behind a download
  bool card = (r->type == RQ_TILE && !r->sdTried) || r->type == RQ_APPEND || r->type == RQ_READ || r->type == RQ_CHAT_CLEAR;
  Queue<Req *> &q = card ? sdQ : r->type == RQ_TILE ? dlQ : rqQ;
  // a settings change is never lost to a full queue (the node list waits for it: wantDataGen)
  if (!q.push(r, 0, r->type == RQ_CONFIG)) delete r;
}
void dropTiles() { tileGen++; }
// A CARTO key is set, and CARTO's light map is wanted by day too. main.cpp says so here when the settings
// change, before the map asks for tiles again; start() and RQ_CONFIG set them from the settings as well.
static std::atomic<bool> hasCarto{false}, cartoDay{false};
void cartoKeySet(bool has, bool day) {
  hasCarto = has;
  cartoDay = day;
}
// The ESP32-P4 panels' separate Wi-Fi/Bluetooth chip: there's none here, so never a note.
std::string chipNote() { return ""; }
uint32_t currentTileGen() { return tileGen; }

// ================================================================ HTTP (libcurl)
static size_t sinkBody(char *p, size_t sz, size_t n, void *ud) {
  auto *out = (std::string *)ud;
  if (out->size() + sz * n > 8 * 1024 * 1024) return 0;  // too big: abort
  out->append(p, sz * n);
  return sz * n;
}
// GET url into body; returns the HTTP status, or a negative curl error
static int httpGet(CURL *c, const std::string &url, std::string &body, int timeoutMs, const char *accept = nullptr) {
  body.clear();
  curl_easy_reset(c);
  curl_easy_setopt(c, CURLOPT_URL, url.c_str());
  curl_easy_setopt(c, CURLOPT_USERAGENT, UA);
  curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
  curl_easy_setopt(c, CURLOPT_MAXREDIRS, 3L);
  curl_easy_setopt(c, CURLOPT_PROTOCOLS_STR, "http,https");
  curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT_MS, 8000L);
  curl_easy_setopt(c, CURLOPT_TIMEOUT_MS, (long)timeoutMs);
  curl_easy_setopt(c, CURLOPT_ACCEPT_ENCODING, "");  // gzip etc. when the server offers it
  curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
  curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, sinkBody);
  curl_easy_setopt(c, CURLOPT_WRITEDATA, &body);
  curl_slist *hdr = nullptr;
  if (accept) hdr = curl_slist_append(hdr, (std::string("Accept: ") + accept).c_str());
  if (hdr) curl_easy_setopt(c, CURLOPT_HTTPHEADER, hdr);
  CURLcode rc = curl_easy_perform(c);
  long code = 0;
  curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &code);
  if (hdr) curl_slist_free_all(hdr);
  if (rc != CURLE_OK) {
    // log the address but never a CARTO API key (CARTO tiles carry it as ...?key=)
    std::string shown = url.substr(0, url.find("key="));
    Serial.printf("[http] %s%s: %s\n", shown.c_str(), shown.size() < url.size() ? "key=..." : "", curl_easy_strerror(rc));
    return -(int)rc;
  }
  return (int)code;
}

// ================================================================ helpers (from device/net.cpp)
static double num(JsonVariantConst v, double def = NAN) {
  if (v.is<double>() || v.is<long>() || v.is<int>()) return v.as<double>();
  if (v.is<const char *>()) {
    const char *s = v.as<const char *>();
    char *end = nullptr;
    double d = strtod(s, &end);
    if (end != s) return d;
  }
  return def;
}
static std::string str(JsonVariantConst v) {
  if (v.is<const char *>()) return v.as<const char *>();
  if (v.is<long>() || v.is<double>()) {
    char b[32];
    snprintf(b, sizeof b, "%g", v.as<double>());
    return b;
  }
  return "";
}
static bool validLL(double lat, double lon) {
  return !std::isnan(lat) && !std::isnan(lon) && std::fabs(lat) <= 90 && std::fabs(lon) <= 180 && !(lat == 0 && lon == 0);
}
static int64_t daysFromCivil(int y, unsigned m, unsigned d) {
  y -= m <= 2;
  const int64_t era = (y >= 0 ? y : y - 399) / 400;
  const unsigned yoe = (unsigned)(y - era * 400);
  const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
  const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return era * 146097 + (int64_t)doe - 719468;
}
static int64_t parseTime(JsonVariantConst v) {
  if (v.is<double>() || v.is<long>()) {
    double d = v.as<double>();
    return (int64_t)(d > 1e12 ? d : d * 1000);
  }
  if (!v.is<const char *>()) return 0;
  const char *s = v.as<const char *>();
  int Y, M, D, h = 0, mi = 0;
  double sec = 0;
  if (sscanf(s, "%d-%d-%d%*c%d:%d:%lf", &Y, &M, &D, &h, &mi, &sec) < 3) return 0;
  int64_t t = (daysFromCivil(Y, M, D) * 86400 + h * 3600 + mi * 60) * 1000 + (int64_t)(sec * 1000);
  const char *tz = strpbrk(s + 10, "Z+-");
  if (tz && (*tz == '+' || *tz == '-')) {
    int th = 0, tm = 0;
    if (sscanf(tz + 1, "%d:%d", &th, &tm) >= 1) t -= (*tz == '+' ? 1 : -1) * (int64_t)(th * 60 + tm) * 60000;
  }
  return t;
}
static std::string urlEnc(const std::string &s) {
  std::string o;
  char b[4];
  for (unsigned char c : s) {
    if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') o += (char)c;
    else {
      snprintf(b, sizeof b, "%%%02X", c);
      o += b;
    }
  }
  return o;
}
// Radio only: CoreScope is never contacted. Enforced at the two places every CoreScope request goes
// through (getJson for the REST API, startWs for the live feed).
static bool coreScopeOff() { return cfgCopy().s.radioOnly(); }

static std::string base() {
  std::string s = st::cleanServer(cfgCopy().s.server);  // settings saved before 3.1.41 may hold a pasted page address
  if (s.rfind("http", 0) != 0) s = "https://" + s;
  return s;
}

static CURL *apiCurl() {
  static thread_local CURL *c = curl_easy_init();
  return c;
}
static int getJson(const std::string &url, JsonDocument &doc, const JsonDocument *filter, int timeoutMs = 15000) {
  if (coreScopeOff() && url.rfind(base(), 0) == 0) return -100;  // radio only: CoreScope stays untouched
  uint32_t t0 = millis();
  std::string body;
  int code = httpGet(apiCurl(), url, body, timeoutMs, "application/json");
  if (code == 200) {
    DeserializationError err = DeserializationError::EmptyInput;
    bool page = webpage::looksLike(body.data(), body.size());  // see core/webpage.h: a filtered read would call it fine
    if (page)
      err = DeserializationError::InvalidInput;
    else if (!body.empty())
      err = filter ? deserializeJson(doc, body.data(), body.size(), DeserializationOption::Filter(*filter)) : deserializeJson(doc, body.data(), body.size());
    Serial.printf("[http] %s: %u bytes in %u ms, %s %s\n", url.c_str(), (unsigned)body.size(), (unsigned)(millis() - t0),
                  page ? "a web page, not" : "JSON", page ? "JSON" : err.c_str());
    if (err) code = page ? webpage::CODE : -2;
  } else if (code > 0) {
    Serial.printf("[http] %s -> %d\n", url.c_str(), code);
  }
  return code;
}
static int getJsonRetry(const std::string &url, JsonDocument &doc, const JsonDocument *filter, int timeoutMs = 15000) {
  int code = 0;
  for (int attempt = 0; attempt < 3; attempt++) {
    if (attempt) {
      if (superseded()) break;  // the settings changed meanwhile: this server may not be wanted any more
      Serial.printf("[http] retrying (%d/2) in %d s\n", attempt, attempt * 2);
      delay(2000 * attempt);
    }
    code = getJson(url, doc, filter, timeoutMs);
    bool transient = (code < 0 && code != -100 && code != webpage::CODE) || code >= 500;
    if (!transient) break;
  }
  return code;
}

// ================================================================ parsing (from device/net.cpp)
static RawNode rawNode(JsonObjectConst o) {
  RawNode n;
  n.key = str(o["public_key"]);
  if (n.key.empty()) n.key = str(o["pubKey"]);
  for (auto &c : n.key) c = (char)tolower(c);
  n.name = str(o["name"]);
  n.role = str(o["role"]);
  double lat = num(o["lat"]), lon = num(o["lon"]);
  if (validLL(lat, lon)) {
    n.hasLoc = true;
    n.lat = lat;
    n.lon = lon;
  }
  n.last = std::max(parseTime(o["last_heard"]), parseTime(o["last_seen"]));
  return n;
}
static void nodeFilter(JsonDocument &f, const char *arr) {
  JsonObject n = f[arr][0].to<JsonObject>();
  for (const char *k : {"public_key", "name", "role", "lat", "lon", "last_seen", "last_heard"}) n[k] = true;
}
static void strList(JsonVariantConst v, std::vector<std::string> &out) {
  if (v.is<JsonArrayConst>()) {
    for (JsonVariantConst e : v.as<JsonArrayConst>()) out.push_back(str(e));
  } else if (v.is<const char *>()) {
    const char *s = v.as<const char *>();
    if (s[0] == '[') {
      JsonDocument d;
      if (!deserializeJson(d, s))
        for (JsonVariantConst e : d.as<JsonArrayConst>()) out.push_back(str(e));
    }
  }
}

static void onWsText(const uint8_t *payload, size_t len) {
  if (len == 20 && !memcmp(payload, "{\"type\":\"heartbeat\"}", 20)) return;
  static JsonDocument filter;
  if (filter.isNull()) {
    filter["type"] = true;
    JsonObject d = filter["data"].to<JsonObject>();
    for (const char *k : {"hash", "observer_id", "observer_name", "snr", "path_json", "resolved_path", "decoded_json"}) d[k] = true;
    d["decoded"]["header"]["payloadTypeName"] = true;
    d["decoded"]["path"]["hops"] = true;
    JsonObject pl = d["decoded"]["payload"].to<JsonObject>();
    for (const char *k : {"pubKey", "name", "lat", "lon", "channel", "sender", "text"}) pl[k] = true;
  }
  JsonDocument doc;
  if (deserializeJson(doc, payload, len, DeserializationOption::Filter(filter))) return;
  if (strcmp(doc["type"] | "", "packet") != 0) return;
  JsonObjectConst d = doc["data"];
  Event *e = new Event();
  e->type = EV_PACKET;
  st::PacketIn &p = e->pkt;
  p.hash = str(d["hash"]);
  p.observerId = str(d["observer_id"]);
  p.observerName = str(d["observer_name"]);
  double snr = num(d["snr"]);
  if (!std::isnan(snr)) {
    p.hasSnr = true;
    p.snr = (float)snr;
  }
  p.typeName = d["decoded"]["header"]["payloadTypeName"] | "UNKNOWN";
  JsonDocument pj;
  JsonObjectConst pl = d["decoded"]["payload"];
  if (pl.isNull() && d["decoded_json"].is<const char *>()) {
    if (!deserializeJson(pj, d["decoded_json"].as<const char *>())) pl = pj.as<JsonObjectConst>();
  }
  p.pubKey = str(pl["pubKey"]);
  p.name = str(pl["name"]);
  p.channel = str(pl["channel"]);
  p.sender = str(pl["sender"]);
  p.text = str(pl["text"]);
  double lat = num(pl["lat"]), lon = num(pl["lon"]);
  if (validLL(lat, lon)) {
    p.hasLoc = true;
    p.lat = lat;
    p.lon = lon;
  }
  strList(d["path_json"], p.hops);
  if (p.hops.empty()) strList(d["decoded"]["path"]["hops"], p.hops);
  strList(d["resolved_path"], p.resolved);
  if (p.resolved.size() != p.hops.size()) p.resolved.clear();
  post(e);
}

// ================================================================ live feed (WebSocket over libcurl)
// A small read-only WebSocket client on curl's CONNECT_ONLY socket: curl does the TCP + TLS, we do
// the handshake and read the frames. It sends nothing but the replies the protocol requires (pong to
// a ping, close to a close). Works with any libcurl, including ones built without WebSocket support.
namespace wsc {
static CURL *c = nullptr;
static bool open = false;
static std::string rx, msgBuf;
static uint8_t msgOp = 0;
static uint32_t lastMsg = 0, retryAt = 0;
static bool started = false;
static std::string url;  // http(s)://host[:port]/path/ws

static void closeConn() {
  if (c) curl_easy_cleanup(c);
  c = nullptr;
  open = false;
  rx.clear();
  msgBuf.clear();
}
static bool sendAll(const uint8_t *p, size_t n) {
  uint32_t t0 = millis();
  while (n) {
    size_t sent = 0;
    CURLcode rc = curl_easy_send(c, p, n, &sent);
    if (rc == CURLE_AGAIN) {
      if (millis() - t0 > 5000) return false;
      delay(2);
      continue;
    }
    if (rc != CURLE_OK) return false;
    p += sent;
    n -= sent;
  }
  return true;
}
// a control frame from us: clients must mask what they send
static void control(uint8_t op, const std::string &payload) {
  uint8_t mask[4];
  for (auto &m : mask) m = (uint8_t)(rand() & 0xFF);
  std::vector<uint8_t> f = {(uint8_t)(0x80 | op), (uint8_t)(0x80 | std::min<size_t>(payload.size(), 125))};
  f.insert(f.end(), mask, mask + 4);
  for (size_t i = 0; i < payload.size() && i < 125; i++) f.push_back((uint8_t)payload[i] ^ mask[i & 3]);
  sendAll(f.data(), f.size());
}
// recv whatever is waiting; false when the connection is gone
static bool pull() {
  char buf[16384];
  for (int i = 0; i < 64; i++) {
    size_t got = 0;
    CURLcode rc = curl_easy_recv(c, buf, sizeof buf, &got);
    if (rc == CURLE_AGAIN) return true;
    if (rc != CURLE_OK || got == 0) return false;
    rx.append(buf, got);
    if (rx.size() > 4 * 1024 * 1024) return false;
  }
  return true;
}
static bool connect() {
  closeConn();
  c = curl_easy_init();
  if (!c) return false;
  bool tls = url.rfind("https", 0) == 0;
  std::string rest = url.substr(tls ? 8 : 7);
  size_t slash = rest.find('/');
  std::string hostPort = rest.substr(0, slash), path = slash == std::string::npos ? "/" : rest.substr(slash);
  curl_easy_setopt(c, CURLOPT_URL, url.c_str());
  curl_easy_setopt(c, CURLOPT_CONNECT_ONLY, 1L);
  curl_easy_setopt(c, CURLOPT_HTTP_VERSION, (long)CURL_HTTP_VERSION_1_1);  // no HTTP/2: the socket is ours after the TLS handshake
  curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT_MS, 10000L);
  curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
  CURLcode rc = curl_easy_perform(c);
  if (rc != CURLE_OK) {
    Serial.printf("[ws] connect %s: %s\n", url.c_str(), curl_easy_strerror(rc));
    return false;
  }
  uint8_t keyRaw[16];
  for (auto &k : keyRaw) k = (uint8_t)(rand() & 0xFF);
  static const char *b64 = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string key;
  for (int i = 0; i < 16; i += 3) {
    uint32_t v = keyRaw[i] << 16 | (i + 1 < 16 ? keyRaw[i + 1] << 8 : 0) | (i + 2 < 16 ? keyRaw[i + 2] : 0);
    key += b64[(v >> 18) & 63];
    key += b64[(v >> 12) & 63];
    key += i + 1 < 16 ? b64[(v >> 6) & 63] : '=';
    key += i + 2 < 16 ? b64[v & 63] : '=';
  }
  std::string req = "GET " + path + " HTTP/1.1\r\nHost: " + hostPort + "\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: " + key +
                    "\r\nSec-WebSocket-Version: 13\r\nUser-Agent: " + UA + "\r\n\r\n";
  if (!sendAll((const uint8_t *)req.data(), req.size())) return false;
  uint32_t t0 = millis();
  size_t end;
  while ((end = rx.find("\r\n\r\n")) == std::string::npos) {
    if (!pull() || millis() - t0 > 10000) {
      Serial.printf("[ws] no handshake reply from %s\n", url.c_str());
      return false;
    }
    delay(10);
  }
  std::string status = rx.substr(0, rx.find("\r\n"));
  if (status.find(" 101") == std::string::npos) {
    Serial.printf("[ws] %s refused: %s\n", url.c_str(), status.c_str());
    return false;
  }
  // (The server's Sec-WebSocket-Accept isn't checked: it guards against confused proxies, and this
  // client only ever reads what arrives.)
  rx.erase(0, end + 4);  // anything after the reply is already the first frames
  open = true;
  return true;
}
// Take every complete frame out of rx (RFC 6455 framing). A frame is a 2-byte header, an optional
// longer length, an optional mask, then the payload. A message can be split over several frames:
// the first carries the type (text/binary) and the rest are continuations (opcode 0), until one has
// the FIN bit. Only whole text messages reach onWsText. Returns false when the server closes.
static bool frames() {
  for (;;) {
    if (rx.size() < 2) return true;
    const uint8_t *p = (const uint8_t *)rx.data();
    bool fin = p[0] & 0x80, masked = p[1] & 0x80;
    uint8_t op = p[0] & 0x0F;
    uint64_t len = p[1] & 0x7F;
    size_t at = 2;
    if (len == 126) {
      if (rx.size() < 4) return true;
      len = (uint64_t)p[2] << 8 | p[3];
      at = 4;
    } else if (len == 127) {
      if (rx.size() < 10) return true;
      len = 0;
      for (int i = 0; i < 8; i++) len = len << 8 | p[2 + i];
      at = 10;
    }
    if (len > 4 * 1024 * 1024) return false;
    uint8_t mk[4] = {0, 0, 0, 0};
    if (masked) {
      if (rx.size() < at + 4) return true;
      memcpy(mk, p + at, 4);
      at += 4;
    }
    if (rx.size() < at + len) return true;
    std::string payload = rx.substr(at, (size_t)len);
    if (masked)
      for (size_t i = 0; i < payload.size(); i++) payload[i] ^= mk[i & 3];
    rx.erase(0, at + (size_t)len);
    if (op == 0x9) control(0xA, payload);  // ping -> pong (required by the protocol)
    else if (op == 0x8) {                  // the server is closing
      control(0x8, payload.substr(0, 2));
      return false;
    } else if (op == 0x1 || op == 0x2 || op == 0x0) {
      if (op != 0) {
        msgOp = op;
        msgBuf.clear();
      }
      msgBuf += payload;
      if (msgBuf.size() > 4 * 1024 * 1024) return false;
      if (fin) {
        lastMsg = millis();
        if (msgOp == 0x1) onWsText((const uint8_t *)msgBuf.data(), msgBuf.size());
        msgBuf.clear();
      }
    }
  }
}
}  // namespace wsc

static std::string serverShort() {
  std::string s = st::cleanServer(cfgCopy().s.server);
  size_t at = s.find("//");
  return at == std::string::npos ? s : s.substr(at + 2);
}
static void wsDisconnect() {
  wsc::closeConn();
  wsc::started = false;
}
static void startWs() {
  if (coreScopeOff()) return;  // radio only: no live feed from CoreScope
  wsc::url = base() + "/ws";
  wsc::closeConn();
  wsc::started = true;
  wsc::retryAt = millis();  // not 0: after 24.8 days of uptime "now - 0" counts as the past no longer
  wsc::lastMsg = millis();
  setStatus(st::CONN_WAIT, "Connecting to live feed...");
}
// keep the live feed going: (re)connect, read what has arrived
static void wsPump() {
  if (!wsc::started) return;
  if (!wsc::open) {
    if ((int32_t)(millis() - wsc::retryAt) < 0) return;
    if (coreScopeOff()) return;
    if (wsc::connect()) {
      wsc::lastMsg = millis();
      setStatus(st::CONN_LIVE, "Live from " + serverShort());
      Serial.printf("[ws] live feed connected: %s\n", wsc::url.c_str());
    } else {
      wsc::closeConn();
      wsc::retryAt = millis() + 5000;
      setStatus(st::CONN_WAIT, "Live feed disconnected, retrying...");
    }
    return;
  }
  // Read, then always handle the whole messages that arrived, even when the server closed right
  // after sending them: only then deal with the connection being gone.
  bool alive = wsc::pull();
  bool ok = wsc::frames();
  if (!alive || !ok) {
    Serial.println("[ws] live feed dropped");
    wsc::closeConn();
    wsc::retryAt = millis() + 5000;
    setStatus(st::CONN_WAIT, "Live feed disconnected, retrying...");
  } else if (millis() - wsc::lastMsg > 120000) {  // stale: force a reconnect
    Serial.println("[ws] live feed silent for 2 minutes: reconnecting");
    wsc::closeConn();
    wsc::retryAt = millis();
  }
}

// ================================================================ CoreScope REST (from device/net.cpp)
// While the live feed is up, the hourly refresh of the node list must not touch the status: the feed is
// what the status reports, and the old list stays in use until the new one arrives. Only the first
// load (and a reload after a new server) shows its progress and its errors.
#ifndef MESHTOP_DIR_REFRESH_MS
#define MESHTOP_DIR_REFRESH_MS (60 * 60000u)  // the node list refresh (a test build may shorten it)
#endif
static bool dirQuiet = false;
static void dirStatus(st::ConnState s, const std::string &m) {
  if (dirQuiet) Serial.printf("[corescope] node list refresh: %s\n", m.c_str());
  else setStatus(s, m);
}
// Nodes asked for per page. The panel asks for 100 (its memory); here 500 makes fewer, larger requests.
static constexpr int NODE_PAGE_LINUX = 500;
// The settings were changed while the node list loaded: it is for the server or area before (3.1.50). Not a
// failure: netThread loads the list again at once, under the new settings.
static bool stoppedForNewSettings(int page) {
  Serial.printf("[nodes] stopped before page %d: the settings were changed\n", page);
  dirStopped = true;
  return false;
}
static bool loadDirectory() {
  dirStatus(st::CONN_WAIT, "Loading observers...");
  {
    JsonDocument f, doc;
    JsonObject o = f["observers"][0].to<JsonObject>();
    for (const char *k : {"id", "name", "iata", "lat", "lon", "last_seen", "last_packet_at", "packetsLastHour"}) o[k] = true;
    int code = getJsonRetry(base() + "/api/observers", doc, &f);
    if (code != 200 && superseded()) return stoppedForNewSettings(0);  // a server given up on: no error for it
    if (code != 200) {
      std::string why = code == 404 ? "server says not found - check the address" : code > 0 ? "server error " + std::to_string(code)
                        : code == -2 ? "reply couldn't be read" : std::string("no connection (") + curl_easy_strerror((CURLcode)-code) + ")";
      dirStatus(st::CONN_ERR, code == webpage::CODE ? std::string(webpage::MESSAGE) : "Server: " + why);
      return false;
    }
    Event *e = new Event();
    e->type = EV_OBSERVERS;
    for (JsonObjectConst ob : doc["observers"].as<JsonArrayConst>()) {
      st::Observer o2;
      o2.id = str(ob["id"]);
      o2.name = str(ob["name"]);
      o2.iata = str(ob["iata"]);
      double la = num(ob["lat"]), lo = num(ob["lon"]);
      if (validLL(la, lo)) {
        o2.hasLoc = true;
        o2.lat = la;
        o2.lon = lo;
      }
      o2.last = std::max(parseTime(ob["last_packet_at"]), parseTime(ob["last_seen"]));
      o2.pkh = (int)num(ob["packetsLastHour"], 0);
      e->observers.push_back(o2);
    }
    post(e);
  }
  JsonDocument f;
  nodeFilter(f, "nodes");
  f["hasMore"] = true;
  f["has_more"] = true;  // CoreScope's actual field name
  f["total"] = true;
  int total = 0;
  for (int offset = 0, page = 0; page < 40; page++) {
    if (superseded()) return stoppedForNewSettings(page);
    if (!dirQuiet) setStatus(st::CONN_WAIT, "Loading nodes... " + std::to_string(total));
    JsonDocument doc;
    int code = getJsonRetry(base() + "/api/nodes?limit=" + std::to_string(NODE_PAGE_LINUX) + "&offset=" + std::to_string(offset), doc, &f, 25000);
    // Checked again after the fetch, whatever it returned: a change saved on the settings page between pages
    // reaches wantDataGen only once the screen has applied it, usually during this fetch. Without this the
    // last page finished the list and the live feed went back to the server just left.
    if (superseded()) return stoppedForNewSettings(code == 200 ? page + 1 : page);
    if (code != 200) {
      if (total == 0) {
        dirStatus(st::CONN_ERR, code == webpage::CODE ? std::string(webpage::MESSAGE) : "Node list failed (HTTP " + std::to_string(code) + ")");
        return false;
      }
      break;
    }
    Event *e = new Event();
    e->type = EV_NODES;
    for (JsonObjectConst o : doc["nodes"].as<JsonArrayConst>()) {
      RawNode n = rawNode(o);
      if (!n.key.empty()) e->nodes.push_back(std::move(n));
    }
    int got = (int)e->nodes.size();
    total += got;
    post(e);
    offset += got;
    // A server without "has_more" (NashMesh gives the size of the whole list as "total") was read only as far
    // as its first page until 3.1.40. st::morePages is the panel's rule.
    st::PageSeen seen;
    seen.hasMoreKnown = doc["has_more"].is<bool>() || doc["hasMore"].is<bool>();
    seen.hasMore = (doc["has_more"] | false) || (doc["hasMore"] | false);
    seen.serverTotal = doc["total"].is<int>() ? (doc["total"] | -1) : -1;
    seen.got = got;
    seen.loaded = total;
    seen.pageSize = NODE_PAGE_LINUX;
    bool more = st::morePages(seen);
    // We ask for 500 where the panel asks for 100. A server that says neither "has_more" nor "total" and gives
    // fewer than that per page can't be told from one at its last page, so then read on until a page is empty.
    if (!seen.hasMoreKnown && seen.serverTotal < 0) more = got > 0;
    char ofN[24] = "";
    if (seen.serverTotal > total || (!more && seen.serverTotal == total)) snprintf(ofN, sizeof ofN, " of %d", seen.serverTotal);
    Serial.printf("[nodes] page %d: %d nodes (so far %d%s, more=%d%s)\n", page, got, total, ofN, more,
                  seen.hasMoreKnown ? "" : ", worked out: the server doesn't say");
    if (!more || got == 0) break;
    // A long list on a slow server takes minutes: start the live feed after the first page, as the panel does
    // since 3.1.41. Once it is connected the status says LIVE and the rest of the list loads quietly.
    // One try at connecting during the load (it can take seconds); after that the feed is only read here.
    if (page == 0 && !wsc::started && !superseded()) {  // superseded: not to the old server (a change made on screen)
      startWs();
      wsPump();
    } else if (wsc::open) {
      wsPump();
    }
    if (wsc::open) dirQuiet = true;
    // Answer the settings page between pages, as the panel does (net.cpp): otherwise it waits for the whole
    // list, and a change saved meanwhile (a new server, say) can't stop a list that is no longer wanted.
    web::loop();
  }
  Event *e = new Event();
  e->type = EV_DIR_DONE;
  post(e);
  return true;
}

static void geocode() {
  store::DeviceCfg c = cfgCopy();
  Event *e = new Event();
  e->type = EV_CENTER;
  e->text = c.s.area;
  double a, b;
  char tail;
  if (sscanf(c.s.area.c_str(), "%lf , %lf %c", &a, &b, &tail) == 2 && validLL(a, b)) {
    e->ok = true;
    e->lat = a;
    e->lon = b;
  } else {
    // A bare postcode is ambiguous worldwide: search it as a postcode in the country the time zone
    // suggests first (device/net.cpp's rule).
    std::string q = c.s.area;
    while (!q.empty() && isspace((unsigned char)q.back())) q.pop_back();
    while (!q.empty() && isspace((unsigned char)q.front())) q.erase(0, 1);
    bool digits = !q.empty(), postcodeLike = q.size() >= 3 && q.size() <= 10;
    for (char ch : q) {
      if (!isdigit((unsigned char)ch) && ch != '-' && ch != ' ') digits = false;
      if (!isalnum((unsigned char)ch) && ch != '-' && ch != ' ') postcodeLike = false;
    }
    postcodeLike = postcodeLike && (digits || std::any_of(q.begin(), q.end(), ::isdigit));
    static const char *naZones[] = {"EST5", "CST6", "MST7", "PST8", "AKST9", "HST10", "AST4", "NST3"};
    bool northAmerica = false;
    for (const char *z : naZones) northAmerica |= c.tz.rfind(z, 0) == 0;
    std::vector<std::string> tries;
    const std::string api = "https://nominatim.openstreetmap.org/search?format=json&limit=1";
    if (postcodeLike && northAmerica) tries.push_back(api + "&countrycodes=us,ca&postalcode=" + urlEnc(q));
    tries.push_back(api + "&q=" + urlEnc(q));
    for (auto &url : tries) {
      JsonDocument f, doc;
      f[0]["lat"] = true;
      f[0]["lon"] = true;
      f[0]["display_name"] = true;
      int code = getJson(url, doc, &f, 10000);
      if (code == 200 && doc.size() > 0) {
        double la = num(doc[0]["lat"]), lo = num(doc[0]["lon"]);
        if (validLL(la, lo)) {
          Serial.printf("[area] \"%s\" -> %s (%.4f, %.4f)\n", q.c_str(), str(doc[0]["display_name"]).c_str(), la, lo);
          e->ok = true;
          e->lat = la;
          e->lon = lo;
          break;
        }
      }
    }
  }
  post(e);
}

static void doChannels() {
  JsonDocument f, doc;
  JsonObject o = f["channels"][0].to<JsonObject>();
  for (const char *k : {"hash", "name", "lastMessage", "lastSender", "messageCount", "lastActivity"}) o[k] = true;
  if (getJson(base() + "/api/channels", doc, &f) != 200) return;
  Event *e = new Event();
  e->type = EV_CHANNELS;
  for (JsonObjectConst ch : doc["channels"].as<JsonArrayConst>()) {
    st::ChannelInfo ci;
    ci.hash = str(ch["hash"]);
    ci.name = str(ch["name"]);
    if (ci.hash.empty()) ci.hash = ci.name;
    if (ci.name.empty()) ci.name = ci.hash;
    if (ci.hash.empty()) continue;
    ci.last = str(ch["lastMessage"]).substr(0, 80);
    ci.who = str(ch["lastSender"]).substr(0, 30);
    ci.count = (int)num(ch["messageCount"], 0);
    ci.ts = parseTime(ch["lastActivity"]);
    e->channels.push_back(ci);
  }
  post(e);
}

static void doHistory(const std::string &name, const std::string &hash) {
  JsonDocument f, doc;
  JsonObject o = f["messages"][0].to<JsonObject>();
  for (const char *k : {"sender", "text", "timestamp", "first_seen", "repeats", "observers", "hops", "snr", "packetHash"}) o[k] = true;
  if (getJson(base() + "/api/channels/" + urlEnc(hash.empty() ? name : hash) + "/messages?limit=60", doc, &f) != 200) return;
  Event *e = new Event();
  e->type = EV_HISTORY;
  e->text = name;
  for (JsonObjectConst m : doc["messages"].as<JsonArrayConst>()) {
    st::ChatMsg c;
    c.id = str(m["packetHash"]);
    c.who = str(m["sender"]).substr(0, 30);
    if (c.who.empty()) c.who = "unknown";
    c.text = str(m["text"]).substr(0, 300);
    c.ts = parseTime(m["timestamp"]);
    if (!c.ts) c.ts = parseTime(m["first_seen"]);
    if (c.id.empty()) c.id = std::to_string(c.ts);
    c.rep = (int)num(m["repeats"], 1);
    double h = num(m["hops"]);
    c.hops = std::isnan(h) ? -1 : (int)h;
    double s = num(m["snr"]);
    if (!std::isnan(s)) {
      c.hasSnr = true;
      c.snr = (float)s;
    }
    for (JsonVariantConst ob : m["observers"].as<JsonArrayConst>())
      if (c.obs.size() < 12) c.obs.push_back(str(ob).substr(0, 30));
    e->msgs.push_back(c);
  }
  std::sort(e->msgs.begin(), e->msgs.end(), [](const st::ChatMsg &a, const st::ChatMsg &b) { return a.ts < b.ts; });
  post(e);
}

static std::map<std::string, std::pair<Health, uint32_t>> healthCache;
// Nodes this server said it doesn't know (404): not asked for again until the server changes or an hour has
// passed (the panel's rule since 3.1.41; My Nodes asks for all of them each time the list changes).
static std::map<std::string, uint32_t> healthUnknown;
static void doHealth(const std::vector<std::string> &keys) {
  Event *e = new Event();
  e->type = EV_HEALTH;
  if (healthCache.size() > 40) healthCache.clear();
  JsonDocument f;
  for (const char *k : {"name", "role", "lat", "lon", "last_seen"}) f["node"][k] = true;
  for (const char *k : {"lastHeard", "avgSnr", "packetsToday"}) f["stats"][k] = true;
  f["observers"][0]["id"] = true;
  for (auto &k : keys) {
    auto hit = healthCache.find(k);
    if (hit != healthCache.end() && millis() - hit->second.second < 60000) {
      e->health.push_back(hit->second.first);
      continue;
    }
    JsonDocument doc;
    Health h;
    h.key = k;
    auto unknown = healthUnknown.find(k);
    if (unknown != healthUnknown.end()) {
      if (millis() - unknown->second < 3600000) {
        e->health.push_back(h);
        continue;
      }
      healthUnknown.erase(unknown);
    }
    int code = getJson(base() + "/api/nodes/" + urlEnc(k) + "/health", doc, &f, 10000);
    if (code == 404) {
      if (healthUnknown.size() > 60) healthUnknown.clear();
      healthUnknown[k] = millis();
      Serial.printf("[health] this server doesn't know node %.8s...: not asking again for an hour\n", k.c_str());
    }
    if (code == 200) {
      h.name = str(doc["node"]["name"]);
      h.role = str(doc["node"]["role"]);
      h.last = std::max(parseTime(doc["stats"]["lastHeard"]), parseTime(doc["node"]["last_seen"]));
      double s = num(doc["stats"]["avgSnr"]);
      if (!std::isnan(s)) {
        h.hasSnr = true;
        h.snr = (float)s;
      }
      double t = num(doc["stats"]["packetsToday"]);
      h.today = std::isnan(t) ? -1 : (int)t;
      if (doc["observers"].is<JsonArrayConst>()) h.observers = (int)doc["observers"].size();
      double la = num(doc["node"]["lat"]), lo = num(doc["node"]["lon"]);
      if (validLL(la, lo)) {
        h.hasLoc = true;
        h.lat = la;
        h.lon = lo;
      }
      healthCache[k] = {h, millis()};
    }
    e->health.push_back(h);
    wsPump();
  }
  post(e);
}

static void doSearch(const std::string &q) {
  JsonDocument f, doc;
  nodeFilter(f, "nodes");
  if (getJson(base() + "/api/nodes/search?q=" + urlEnc(q), doc, &f, 8000) != 200) return;
  Event *e = new Event();
  e->type = EV_SEARCH;
  e->text = q;
  for (JsonObjectConst o : doc["nodes"].as<JsonArrayConst>()) {
    RawNode n = rawNode(o);
    if (!n.key.empty()) e->nodes.push_back(n);
  }
  post(e);
}

// ================================================================ the data folder (the panel's SD card)
static std::vector<st::PmTiles *> packs;
static std::atomic<bool> hasMapsOsm{false};
static bool hasTilesDir = false, hasOldCache = false;
static std::atomic<uint32_t> savedTiles{0};

static bool isDir(const std::string &p) {
  struct stat s;
  return stat(p.c_str(), &s) == 0 && S_ISDIR(s.st_mode);
}
static std::vector<std::string> listDir(const std::string &p, bool dirs) {
  std::vector<std::string> out;
  if (DIR *d = opendir(p.c_str())) {
    while (dirent *e = readdir(d)) {
      if (e->d_name[0] == '.') continue;
      if (isDir(p + "/" + e->d_name) == dirs) out.push_back(e->d_name);
    }
    closedir(d);
  }
  std::sort(out.begin(), out.end());
  return out;
}
// The "Map card" line on STATUS: free space, map packs, tile folders. (The folder's path is in the log;
// it's too long for the screen.) Built as a std::string so long pack names can't overrun anything.
static void cardSummary() {
  struct statvfs v;
  double freeGb = statvfs(lx::dataDir().c_str(), &v) == 0 ? (double)v.f_bavail * v.f_frsize / 1e9 : 0;
  char b[96];
  snprintf(b, sizeof b, "%.1f GB free", freeGb);
  std::string s = b;
  for (auto *pm : packs) {
    snprintf(b, sizeof b, " (zoom %d-%d)", pm->minZoom, pm->maxZoom);
    s += "  |  map pack " + pm->name + b;
  }
  if (packs.empty() && !hasMapsOsm && !hasTilesDir) s += "  |  no map packs; maps you look at are kept";
  else if (hasMapsOsm || hasTilesDir)
    s += std::string("  |  map folders: ") + (hasMapsOsm ? "maps/osm" : "") + (hasMapsOsm && hasTilesDir ? ", " : "") + (hasTilesDir ? "tiles" : "");
  if (savedTiles) s += "  |  " + std::to_string((unsigned)savedTiles) + " tiles saved since start";
  if (s.size() > 250) s = s.substr(0, 247) + "...";  // many packs: STATUS has room for one line
  std::lock_guard<std::mutex> g(sdInfoMtx);
  sdInfo = s;
}
static void cardBegin() {
  std::string root = lx::dataDir();
  hasMapsOsm = isDir(root + "/maps/osm");
  hasTilesDir = isDir(root + "/tiles");
  hasOldCache = isDir(root + "/scopething/tiles/osm");
  for (auto &name : listDir(root + "/maps", true)) {
    if (name == "osm") continue;
    std::string path = root + "/maps/" + name + "/" + name + ".pmtiles";
    FILE *f = fopen(path.c_str(), "rb");
    if (!f) continue;
    auto *pm = new st::PmTiles();
    pm->name = name;
    pm->read = [f](uint64_t off, uint32_t len, uint8_t *dst) {
      static std::mutex readMtx;  // the card worker and the downloader can both read a pack
      std::lock_guard<std::mutex> g(readMtx);
      if (off > (uint64_t)std::numeric_limits<off_t>::max() || fseeko(f, (off_t)off, SEEK_SET)) return false;
      return fread(dst, 1, len, f) == len;
    };
    if (pm->open()) {
      packs.push_back(pm);
      Serial.printf("[maps] pack %s: z%d-%d, %llu tiles, %s, %llu MB\n", name.c_str(), pm->minZoom, pm->maxZoom, (unsigned long long)pm->tiles,
                    pm->tileType == 3 ? "JPEG" : "PNG", (unsigned long long)(pm->bytes >> 20));
    } else {
      Serial.printf("[maps] %s: can't use it (%s)\n", path.c_str(), pm->error.c_str());
      fclose(f);
      delete pm;
    }
  }
  cardSummary();
  Serial.printf("[maps] data folder %s; tile folders:%s%s%s\n", root.c_str(), hasMapsOsm ? " maps/osm" : "", hasTilesDir ? " tiles" : "",
                hasOldCache ? " scopething (old cache)" : "");
}
static bool cardRead(const std::string &path, std::vector<uint8_t> &out) {
  FILE *f = fopen(lx::cardPath(path).c_str(), "rb");
  if (!f) return false;
  fseek(f, 0, SEEK_END);
  long n = ftell(f);
  fseek(f, 0, SEEK_SET);
  if (n <= 0 || n > 400000) {
    fclose(f);
    return false;
  }
  out.resize((size_t)n);
  bool ok = fread(out.data(), 1, (size_t)n, f) == (size_t)n;
  fclose(f);
  return ok;
}
static void cardWrite(const std::string &path, const std::vector<uint8_t> &data) {
  if (data.empty()) return;
  std::string full = lx::cardPath(path), tmp = full + ".part";
  lx::makeParents(full);
  FILE *f = fopen(tmp.c_str(), "wb");
  if (!f) return;
  bool ok = fwrite(data.data(), 1, data.size(), f) == data.size();
  ok = fclose(f) == 0 && ok;
  if (ok) rename(tmp.c_str(), full.c_str());
  else unlink(tmp.c_str());
  if (++savedTiles % 25 == 1) cardSummary();
}
bool sdReadTail(const std::string &path, size_t maxBytes, std::string &out) {
  out.clear();
  FILE *f = fopen(lx::cardPath(path).c_str(), "rb");
  if (!f) return false;
  fseek(f, 0, SEEK_END);
  long n = ftell(f), from = n > (long)maxBytes ? n - (long)maxBytes : 0;
  if (n < 0) {  // not a seekable file (a folder with the same name, say)
    fclose(f);
    return false;
  }
  fseek(f, from, SEEK_SET);
  out.resize((size_t)(n - from));
  out.resize(fread(out.data(), 1, out.size(), f));
  fclose(f);
  if (from) {  // start at a whole line
    size_t nl = out.find('\n');
    out.erase(0, nl == std::string::npos ? out.size() : nl + 1);
  }
  return true;
}
std::vector<std::string> sdListFiles(const std::string &dir) { return listDir(lx::cardPath(dir), false); }
static void cardAppend(const std::string &path, const std::string &line) {
  if (line.empty()) return;
  std::string full = lx::cardPath(path);
  lx::makeParents(full);
  if (FILE *f = fopen(full.c_str(), "ab")) {
    fwrite(line.data(), 1, line.size(), f);
    fclose(f);
  }
}
// Delete saved chats (as device/net_card.cpp does, 3.1.30). key "": every file in the folder goes. Otherwise
// each file is rewritten without that chat's lines, through a temporary file, so a crash can't leave half a file.
static void cardClearChats(const std::string &dir, const std::string &key) {
  std::string full = lx::cardPath(dir);
  int files = 0, lines = 0;
  for (auto &name : listDir(full, false)) {
    std::string path = full + "/" + name;
    if (path.size() > 5 && path.compare(path.size() - 5, 5, ".part") == 0) continue;
    if (key.empty()) {
      files += unlink(path.c_str()) == 0 ? 1 : 0;
      continue;
    }
    std::ifstream in(path, std::ios::binary);
    if (!in) continue;
    std::string tmp = path + ".part";
    FILE *out = fopen(tmp.c_str(), "wb");
    if (!out) continue;
    int dropped = 0;
    bool ok = true;
    for (std::string line; std::getline(in, line);) {
      if (line.empty()) continue;
      st::ChatLine l;
      if (st::chatLineDecode(line, l) && st::chatLineIsOf(l, key)) dropped++;
      else ok = fwrite(line.data(), 1, line.size(), out) == line.size() && fputc('\n', out) != EOF && ok;
    }
    ok = fclose(out) == 0 && ok;
    if (dropped && ok && rename(tmp.c_str(), path.c_str()) == 0) {
      files++;
      lines += dropped;
    } else {
      unlink(tmp.c_str());
    }
  }
  if (key.empty()) Serial.printf("[chats] all saved chats deleted (%d files)\n", files);
  else Serial.printf("[chats] one chat's history deleted (%d messages)\n", lines);
}

// ================================================================ tiles (from device/net.cpp)
// Tile picture buffers. The panel keeps up to 2 spares so a day of map use doesn't break PSRAM into small
// pieces; a Linux heap doesn't have that problem, so a buffer handed back is simply freed.
uint16_t *tilePixTake() { return (uint16_t *)malloc(256 * 256 * 2); }
void tilePixGive(uint16_t *pix, bool) { free(pix); }
void tilePixDropSpares() {}

static uint16_t *decodeTile(const std::vector<uint8_t> &data, bool invert) {
  std::vector<uint8_t> rgb(st::TILE_WORK_BYTES);  // the decoder inflates the PNG rows into it first: more than the picture
  if (data.empty() || !st::decodeTileRGB(data.data(), data.size(), rgb.data())) return nullptr;
  if (invert && st::tileBrightness(rgb.data()) < 100) invert = false;  // drawn dark already (a CARTO-dark pack, say)
  uint16_t *pix = tilePixTake();  // main.cpp hands it back with tilePixGive
  if (!pix) return nullptr;
  for (int i = 0; i < 256 * 256; i++) {
    int R = rgb[i * 3], G = rgb[i * 3 + 1], B = rgb[i * 3 + 2];
    if (invert) {
      int mx = std::max(R, std::max(G, B)), mn = std::min(R, std::min(G, B));
      int d = 255 - mx - mn;
      R = std::min(255, ((R + d) * 150 >> 8) + 4);
      G = std::min(255, ((G + d) * 155 >> 8) + 6);
      B = std::min(255, ((B + d) * 170 >> 8) + 10);
    }
    pix[i] = (uint16_t)(((R >> 3) << 11) | ((G >> 2) << 5) | (B >> 3));
  }
  return pix;
}
static std::string tilePath(const std::string &style, int z, int x, int y) {
  char b[96];
  snprintf(b, sizeof b, "/scopething/tiles/%s/%d/%d/%d.png", style.c_str(), z, x, y);
  return b;
}
static bool sdTile(int z, int x, int y, std::vector<uint8_t> &out, const char *&from) {
  for (auto *pm : packs)
    if (pm->get(z, (uint32_t)x, (uint32_t)y, out)) return (from = "pack", true);
  char p[64];
  if (hasMapsOsm) {
    snprintf(p, sizeof p, "/maps/osm/%d/%d/%d.png", z, x, y);
    if (cardRead(p, out)) return (from = "maps/osm", true);
  }
  if (hasTilesDir) {
    snprintf(p, sizeof p, "/tiles/%d/%d/%d.jpg", z, x, y);
    if (cardRead(p, out)) return (from = "tiles", true);
    snprintf(p, sizeof p, "/tiles/%d/%d/%d.png", z, x, y);
    if (cardRead(p, out)) return (from = "tiles", true);
  }
  if (hasOldCache && cardRead(tilePath("osm", z, x, y), out)) return (from = "old cache", true);
  return false;
}
// Does this map style come from CARTO when a key is set? The night map always, the day map if asked for.
static bool cartoStyle(const std::string &style) { return style == "dark" || (style == "light" && cartoDay); }
static const char *cartoDir(const std::string &style) { return style == "dark" ? "carto" : "cartolight"; }
static const char *const FROM_CARTO = "disk (CARTO)";
// A tile from the data folder for this request (the panel's rules, core/tilemem.h): with a CARTO key, CARTO's
// own tile if it was saved earlier; otherwise the folder's other maps, which the map then shows as a stand-in
// and asks CARTO's tile for later ("upgrade"). An upgrade takes CARTO's own tile only. invert: a normal light
// map that must be darkened for night.
static bool cardTile(const Req &r, std::vector<uint8_t> &png, const char *&from, bool &invert) {
  st::TileAsk ask = {cartoStyle(r.style), hasCarto.load(), r.upgrade};
  if (st::tileWantsCarto(ask) && cardRead(tilePath(cartoDir(r.style), r.z, r.x, r.y), png)) {
    from = FROM_CARTO;
    invert = false;
    return true;
  }
  png.clear();
  if (!st::tileCardOthers(ask)) return false;
  invert = r.style == "dark";
  return sdTile(r.z, r.x, r.y, png, from);
}
static void finishTile(const Req &r, std::vector<uint8_t> &png, bool fromSd, const char *from, bool invert, bool carto,
                       bool standIn = false) {
  Event *e = new Event();
  e->type = EV_TILE;
  e->standIn = standIn;
  e->upgrade = r.upgrade;
  e->z = r.z;
  e->x = r.x;
  e->y = r.y;
  e->gen = r.gen;
  e->style = r.style;
  e->pix = decodeTile(png, invert);
  e->ok = e->pix != nullptr;
  static std::atomic<int> logged{0};
  if (logged++ < 20) Serial.printf("[tile] %s %d/%d/%d from %s: %u bytes, decode %s\n", r.style.c_str(), r.z, r.x, r.y, from, (unsigned)png.size(), e->ok ? "ok" : "FAILED");
  bool keep = e->ok && !fromSd;
  post(e);  // on screen first; saving can wait a moment
  if (keep) {
    if (carto) cardWrite(tilePath(cartoDir(r.style), r.z, r.x, r.y), png);
    else {
      char p[64];
      snprintf(p, sizeof p, "/maps/osm/%d/%d/%d.png", r.z, r.x, r.y);
      cardWrite(p, png);
      hasMapsOsm = true;
    }
  }
}

static std::atomic<bool> online{false};

// The downloader: tiles the data folder didn't have. One connection, kept alive (OSM's tile policy).
static void tileThread() {
  CURL *c = curl_easy_init();
  for (;;) {
    Req *r;
    if (!dlQ.waitPop(r, 1000)) continue;
    if (r->gen != tileGen) {  // the view moved on
      delete r;
      continue;
    }
    // CARTO or not is decided from the same flags as the card worker and the map (main.cpp sets them at once);
    // only the key's text comes from the settings, which the network thread takes in a moment later. Until it
    // has, the tile isn't downloaded from the wrong map: it is missed for now and asked for again.
    store::DeviceCfg cf = cfgCopy();
    bool wantCarto = cartoStyle(r->style) && hasCarto;
    bool carto = wantCarto && !cf.cartoKey.empty();
    std::vector<uint8_t> png;
    const char *from = wantCarto && !carto ? "nowhere (CARTO key not read yet)" : online ? "net" : "nowhere (offline)";
    if (online && wantCarto == carto) {
      char b[220];
      if (carto)
        snprintf(b, sizeof b, "https://basemaps.cartocdn.com/rastertiles/%s/%d/%d/%d.png?key=%s", r->style == "dark" ? "dark_all" : "light_all",
                 r->z, r->x, r->y, cf.cartoKey.c_str());
      else snprintf(b, sizeof b, "https://tile.openstreetmap.org/%d/%d/%d.png", r->z, r->x, r->y);
      std::string body;
      if (httpGet(c, b, body, 10000) == 200)  // the same handle every time, so the connection is reused
        png.assign(body.begin(), body.end());
    }
    // CARTO's tile for a square that shows a stand-in couldn't be had: say nothing. The map keeps the stand-in
    // and asks again later.
    if (r->gen != tileGen) {  // the view or the map changed while this downloaded
      delete r;
      continue;
    }
    st::TileAsk ask = {cartoStyle(r->style), wantCarto, r->upgrade};
    if (png.empty() && !st::tileReportMiss(ask)) {
      Serial.printf("[tile] %s %d/%d/%d: CARTO's tile not fetched this time (%s); the map keeps its stand-in\n", r->style.c_str(), r->z,
                    r->x, r->y, from);
      delete r;
      continue;
    }
    finishTile(*r, png, false, from, r->style == "dark" && !carto, carto);
    delete r;
  }
}

// ---- the log file (3.1.49). The panel keeps it on its SD card; here it is in the data folder, logs/, in the
// same two files of up to lim::LOG_FILE_MAX each, written by the card worker only, as on the panel. What goes in
// is what the panel's log tee (src/device/logfile.cpp) collects: everything printed, with its time.
static std::string logPath(bool previous) {
  return lx::dataDir() + (previous ? "/logs/meshtop-log-previous.txt" : "/logs/meshtop-log.txt");
}
// "The card": the data folder, when MESHtop can write to it.
bool sdReady() { return access(lx::dataDir().c_str(), W_OK) == 0; }
static long logSize = -1;  // of the file being written; -1: not looked at yet
static void logFlush() {
  const char *d = nullptr;
  size_t n = 0, lost = 0;
  bool some = logfile::take(d, n, lost);
  struct statvfs v;
  uint64_t freeBytes = statvfs(lx::dataDir().c_str(), &v) == 0 ? (uint64_t)v.f_bavail * v.f_frsize : 0;  // 0: don't know
  if (some && sdReady() && !(freeBytes && freeBytes < lim::LOG_MIN_FREE)) {
    std::string cur = logPath(false);
    if (logSize < 0) {
      mkdir((lx::dataDir() + "/logs").c_str(), 0700);  // it names your area, Wi-Fi network and addresses
      struct stat s;
      logSize = stat(cur.c_str(), &s) == 0 ? (long)s.st_size : 0;
    }
    if ((size_t)logSize + n > lim::LOG_FILE_MAX) {  // this file is full: it becomes "the one before", and a new one starts
      rename(cur.c_str(), logPath(true).c_str());
      logSize = 0;
    }
    if (FILE *f = fopen(cur.c_str(), "a")) {
      size_t w = n ? fwrite(d, 1, n, f) : 0;
      if (lost) {
        int k = fprintf(f, "%s(%u bytes of the log were not kept here: writing it fell behind)\n", n && d[n - 1] != '\n' ? "\n" : "",
                        (unsigned)lost);
        if (k > 0) w += (size_t)k;
      }
      fclose(f);
      logSize += (long)w;
    }
  }
  logfile::flushed();
}
// For the settings page's download (web.cpp)
void *logOpen(bool previous, size_t &size) {
  size = 0;
  if (!sdReady()) return nullptr;
  FILE *f = fopen(logPath(previous).c_str(), "rb");
  if (!f) return nullptr;
  struct stat s;
  size = fstat(fileno(f), &s) == 0 ? (size_t)s.st_size : 0;
  return f;
}
size_t logRead(void *h, uint8_t *dst, size_t max) { return h ? fread(dst, 1, max, (FILE *)h) : 0; }
void logClose(void *h) {
  if (h) fclose((FILE *)h);
}

// The card worker: tiles from the data folder, the saved chats, and the log file.
static void cardThread() {
  for (;;) {
    Req *r;
    // Wakes once a second with nothing to do, to write the log when it is time (3.1.49)
    if (!sdQ.waitPop(r, 1000)) {
      if (logfile::due(millis())) logFlush();
      continue;
    }
    if (logfile::due(millis())) logFlush();
    if (r->type == RQ_APPEND) {
      cardAppend(r->a, r->b);
      delete r;
      continue;
    }
    if (r->type == RQ_CHAT_CLEAR) {
      cardClearChats(r->a, r->b);
      delete r;
      continue;
    }
    if (r->type == RQ_READ) {
      Event *e = new Event();
      e->type = EV_FILE;
      e->text = r->a;
      e->ok = sdReadTail(r->a, 120000, e->blob);
      post(e);
      delete r;
      continue;
    }
    if (r->gen != tileGen) {
      delete r;
      continue;
    }
    std::vector<uint8_t> png;
    const char *from = "disk";
    bool invert = false;
    if (cardTile(*r, png, from, invert)) {
      st::TileAsk ask = {cartoStyle(r->style), hasCarto.load(), r->upgrade};
      finishTile(*r, png, true, from, invert, false, st::tileStandIn(ask, from == FROM_CARTO));
      delete r;
    } else {
      r->sdTried = true;
      request(r);  // -> the downloader
    }
  }
}

// ================================================================ the network thread
// One loop, every 5-20 ms:
//   every 5 s     look up this computer's address (are we online?)
//   always        answer UI requests, serve the settings page
//   once online   wait for a believable clock, find the map centre (the "area" setting), load the
//                 observer and node lists (again every hour), then keep the live feed running
// Settings changes arrive as RQ_CONFIG; a new server or data-source choice reloads everything.
static void netThread() {
  bool needCenter = true, needDir = true;
  uint32_t lastDir = 0, dirRetryAt = 0, lastAddr = 0;
  int dirFails = 0;
  for (;;) {
    if (millis() - lastAddr > 5000 || !lastAddr) {
      lastAddr = millis();
      bool was = online;
      online = lookupAddress();
      if (online && !was) {
        Serial.printf("[net] online: %s\n", netInfo().c_str());
        web::begin();
        if (!wsc::started) setStatus(st::CONN_WAIT, "Network up, checking the clock...");
      } else if (!online && was) {
        setStatus(st::CONN_ERR, "Network lost, waiting for it to come back...");
      }
    }
    // requests from the UI
    Req *r;
    while (rqQ.pop(r)) {
      if (r->type == RQ_WIFI_SCAN || r->type == RQ_WIFI_CONNECT) {
        Event *e = new Event();
        e->type = EV_WIFI_STATUS;
        e->text = "Wi-Fi is set up in the operating system on this computer.";
        post(e);
        delete r;
        continue;
      }
      if (r->type == RQ_CONFIG) {
        store::DeviceCfg old = cfgCopy();
        bool serverChanged = r->cfg.s.server != old.s.server || r->cfg.s.demo != old.s.demo || r->cfg.s.useCoreScope != old.s.useCoreScope;
        bool areaChanged = r->cfg.s.area != old.s.area || r->cfg.s.radiusMi != old.s.radiusMi;  // as net.cpp
        // New data settings: the UI has dropped whatever was on its way under the old ones (3.1.50), which can
        // be the end of a list that finished loading just before; so a list already loaded is loaded again,
        // as net.cpp does after a new area.
        bool genChanged = r->dataGen != activeGen.load();
        {
          std::lock_guard<std::mutex> g(cfgMtx);
          cfg = r->cfg;
        }
        activeGen = r->dataGen;
        cartoKeySet(!r->cfg.cartoKey.empty(), r->cfg.cartoDay);
        if (areaChanged) needCenter = true;
        if (genChanged && lastDir && !needDir) {
          needDir = true;
          dirFails = 0;
          dirRetryAt = millis();
        }
        if (serverChanged) {
          needDir = true;
          dirFails = 0;
          dirRetryAt = millis();  // not 0: after 24.8 days of uptime "now - 0" counts as the past no longer
          wsDisconnect();
          healthCache.clear();  // answers and "don't know" belong to the old server
          healthUnknown.clear();
        }
        delete r;
        continue;
      }
      store::DeviceCfg cf = cfgCopy();
      if (!online || cf.s.demo || coreScopeOff()) {  // the rest all go to CoreScope
        delete r;
        continue;
      }
      if (r->type == RQ_CHANNELS) doChannels();
      else if (r->type == RQ_HISTORY) doHistory(r->a, r->b);
      else if (r->type == RQ_HEALTH) doHealth(r->keys);
      else if (r->type == RQ_SEARCH) doSearch(r->a);
      delete r;
    }
    if (online) web::loop();
    if (!online) {
      delay(200);
      continue;
    }
    if (!clockOk && time(nullptr) > 1700000000) {
      clockOk = true;
      Event *e = new Event();
      e->type = EV_TIME;
      post(e);
    }
    {  // The UI said the settings changed, and the change itself never arrived (a full queue): don't wait for ever
      static uint32_t waitingSince = 0;
      if (!superseded()) waitingSince = 0;
      else if (!waitingSince) waitingSince = millis() | 1;
      else if (millis() - waitingSince > 15000 && rqQ.size() == 0) {
        Serial.println("[net] a settings change did not arrive here: carrying on with the settings before");
        activeGen = wantedGen.load();
        waitingSince = 0;
      }
    }
    if (needCenter) {
      needCenter = false;
      geocode();
    }
    store::DeviceCfg cf = cfgCopy();
    if (cf.s.demo) {
      if (wsc::started) wsDisconnect();
      setStatus(st::CONN_DEMO, "Demo mode (no network data)");
    } else if (coreScopeOff()) {
      if (wsc::started) wsDisconnect();
      setStatus(st::CONN_LIVE, "Radio only: CoreScope is off");
    } else if (clockOk) {
      // The node directory: loaded at start, then refreshed hourly. Failures back off rather than ask a
      // struggling server again at once (each try is several requests, and the live feed waits
      // meanwhile): 30 s, 1, 2, 4, then every 5 min for the first load; 5, 10, 20, then every 30 min
      // for a refresh, which keeps the old list. With the feed up a refresh leaves the status alone.
      uint32_t now = millis();
      bool due = !superseded() && (needDir || (lastDir && now - lastDir > MESHTOP_DIR_REFRESH_MS));
      if (due && (int32_t)(now - dirRetryAt) >= 0) {
        dirQuiet = !needDir && wsc::open;
        dirStopped = false;
        bool ok = loadDirectory();
        dirQuiet = false;
        if ((!ok && dirStopped) || (ok && superseded())) {  // stopped for (or finished under replaced) settings: load
                                                            // again under the new ones, with no wait and no failure counted
          needDir = true;
          dirRetryAt = millis();
          continue;  // take the new settings first: the feed below would otherwise reconnect to the old server
        } else if (ok) {
          needDir = false;
          dirFails = 0;
          lastDir = millis();
          dirRetryAt = lastDir;  // else it stays at its last failure, and 24.8 days on the refresh check reads negative
          if (!wsc::started) startWs();
          else if (!wsc::open) setStatus(st::CONN_WAIT, "Connecting to live feed...");  // not "Loading nodes..."
        } else {
          int n = std::min(dirFails++, 4);
          uint32_t wait = needDir ? std::min<uint32_t>(30000u << n, 300000u) : std::min<uint32_t>(300000u << n, 1800000u);
          dirRetryAt = millis() + wait;
          Serial.printf("[corescope] node list: try again in %u s\n", (unsigned)(wait / 1000));
        }
        if (wsc::open) setStatus(st::CONN_LIVE, "Live from " + serverShort());  // the feed is what the status reports
      }
      wsPump();
    }
    delay(wsc::open ? 5 : 20);
  }
}

// Called once from main.cpp's setup(): read the data folder, then start the three worker threads.
void start(const store::DeviceCfg &c) {
  {
    std::lock_guard<std::mutex> g(cfgMtx);
    cfg = c;
  }
  cartoKeySet(!c.cartoKey.empty(), c.cartoDay);
  curl_global_init(CURL_GLOBAL_DEFAULT);
  srand((unsigned)time(nullptr) ^ (unsigned)getpid());  // for WebSocket keys/masks only (not secrets)
  cardBegin();
  logfile::cardThere(sdReady());  // no data folder to write to: no log file, and what was kept since start is dropped
  std::thread(cardThread).detach();
  std::thread(tileThread).detach();
  std::thread(netThread).detach();
}

void resetWifi() {}  // the operating system owns Wi-Fi
void wifiForgetKept() {}  // the P4 panels' own copy of the Wi-Fi password (4.0.1): the operating system keeps Wi-Fi here

}  // namespace net
