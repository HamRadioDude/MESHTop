// MESHtop on Linux: the part of Arduino's WebServer that web.cpp uses, so the settings page builds
// unchanged. A small HTTP/1.0 server polled from the network thread, one request at a time.
// Port: MESHTOP_PORT (default 8080; port 80 needs root or CAP_NET_BIND_SERVICE).
#pragma once
#include <functional>
#include <map>
#include <string>
#include <vector>

#include "Arduino.h"

enum HTTPMethod { HTTP_ANY = 0, HTTP_GET = 1, HTTP_POST = 2 };

class WebServer {
 public:
  using Handler = std::function<void()>;
  explicit WebServer(int /*port: the panel's 80; see MESHTOP_PORT*/) {}
  void on(const char *path, HTTPMethod m, Handler h) { routes_.push_back({path, m, std::move(h)}); }
  void onNotFound(Handler h) { notFound_ = std::move(h); }
  void begin();
  void handleClient();
  bool hasArg(const char *n) const { return args_.count(n) > 0; }
  String arg(const char *n) const {
    auto it = args_.find(n);
    return it == args_.end() ? String() : String(it->second);
  }
  // Request headers: only the ones asked for are kept, as on the panel (web.cpp wants the Messages cookie).
  void collectHeaders(const char *names[], size_t n) { wanted_.assign(names, names + n); }
  String header(const char *name) const;
  void sendHeader(const char *name, const char *value) { extra_ += std::string(name) + ": " + value + "\r\n"; }
  void sendHeader(const char *name, const String &value) { sendHeader(name, value.c_str()); }
  void send(int code, const char *type = "text/plain", const String &body = String());
  void send(int code, const char *type, const char *body) { send(code, type, String(body)); }
  // A reply sent in pieces (web.cpp's log download, 3.1.49): setContentLength(), send() with an empty body for
  // the headers, then sendContent() for each piece while client().connected(). Such a reply may take up to
  // 30 s, as the panel's does; anything else keeps the 3 s limit.
  void setContentLength(size_t n);
  void sendContent(const char *data, size_t n);
  struct Client {
    const WebServer *ws;
    bool connected() const { return ws->clientFd_ >= 0 && !ws->failed_ && !ws->late(); }
  };
  Client client() const { return Client{this}; }

 private:
  struct Route {
    std::string path;
    HTTPMethod method;
    Handler fn;
  };
  std::vector<Route> routes_;
  Handler notFound_;
  int listenFd_ = -1, clientFd_ = -1;
  bool sent_ = false;
  bool failed_ = false;        // writing this reply failed (the browser went away, or too slow)
  long contentLength_ = -1;    // setContentLength(): the length send() announces instead of its body's
  bool begun_ = false;      // begin() was called: keep trying to listen if the port was busy
  uint32_t retryAt_ = 0;    // when to try the port again
  uint32_t deadline_ = 0;   // the current request must be read and answered by this millis()
  std::map<std::string, std::string> args_;
  std::vector<std::string> wanted_;                // collectHeaders()
  std::map<std::string, std::string> headers_;     // this request's, by the name as asked for
  std::string extra_;
  bool listenNow(bool quiet);
  bool late() const { return (int32_t)(millis() - deadline_) > 0; }
  void serve(int fd);
  bool sendAll(const char *p, size_t n);
};
