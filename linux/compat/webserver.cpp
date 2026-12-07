// MESHtop on Linux: the settings page's small HTTP server (see WebServer.h).
// It serves the same page the panel does, on every network this computer is on: the settings have no
// password (only the saved Messages need the PIN shown on screen). Fine on a home network, but worth
// knowing on a laptop that joins public Wi-Fi.
#include "WebServer.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <cerrno>

#include "../paths.h"

static std::string urlDecode(const std::string &s) {
  std::string o;
  for (size_t i = 0; i < s.size(); i++) {
    if (s[i] == '+') o += ' ';
    else if (s[i] == '%' && i + 2 < s.size() && isxdigit((unsigned char)s[i + 1]) && isxdigit((unsigned char)s[i + 2])) {
      o += (char)strtol(s.substr(i + 1, 2).c_str(), nullptr, 16);
      i += 2;
    } else o += s[i];
  }
  return o;
}
static void parseForm(const std::string &q, std::map<std::string, std::string> &out) {
  size_t a = 0;
  while (a <= q.size()) {
    size_t amp = q.find('&', a);
    if (amp == std::string::npos) amp = q.size();
    std::string pair = q.substr(a, amp - a);
    if (!pair.empty()) {
      size_t eq = pair.find('=');
      out[urlDecode(pair.substr(0, eq))] = eq == std::string::npos ? "" : urlDecode(pair.substr(eq + 1));
    }
    a = amp + 1;
  }
}

void WebServer::begin() {
  begun_ = true;
  listenNow(false);
}

// Open the listening socket. If the port is taken (another copy still shutting down, say), this is
// tried again every 10 s from handleClient(), quietly, so the page comes back without a restart.
bool WebServer::listenNow(bool quiet) {
  int port = lx::httpPort();
  retryAt_ = millis() + 10000;
  listenFd_ = socket(AF_INET6, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
  bool v6 = listenFd_ >= 0;
  if (!v6) listenFd_ = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
  if (listenFd_ < 0) return false;
  int one = 1, zero = 0;
  setsockopt(listenFd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
  int rc;
  if (v6) {
    setsockopt(listenFd_, IPPROTO_IPV6, IPV6_V6ONLY, &zero, sizeof zero);  // IPv4 too
    sockaddr_in6 a{};
    a.sin6_family = AF_INET6;
    a.sin6_addr = in6addr_any;
    a.sin6_port = htons((uint16_t)port);
    rc = bind(listenFd_, (sockaddr *)&a, sizeof a);
  } else {
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = INADDR_ANY;
    a.sin_port = htons((uint16_t)port);
    rc = bind(listenFd_, (sockaddr *)&a, sizeof a);
  }
  if (rc != 0 || listen(listenFd_, 8) != 0) {
    if (!quiet) Serial.printf("[web] can't listen on port %d: %s (trying again every 10 s)\n", port, strerror(errno));
    close(listenFd_);
    listenFd_ = -1;
    return false;
  }
  Serial.printf("[web] settings page on port %d\n", port);
  return true;
}

// Called on every pass of the network thread. One request per pass at most, so the live feed gets a
// turn between them even when several browsers are waiting.
void WebServer::handleClient() {
  if (listenFd_ < 0) {
    if (begun_ && (int32_t)(millis() - retryAt_) >= 0) listenNow(true);
    if (listenFd_ < 0) return;
  }
  int fd = accept4(listenFd_, nullptr, nullptr, SOCK_CLOEXEC);
  if (fd < 0) return;
  timeval tv{1, 0};  // each read/write waits at most 1 s; the whole request also has a deadline
  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
  setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
  serve(fd);
  close(fd);
}

// One request, start to finish. This runs on the network thread, which also keeps the live feed
// going, so a request gets 3 seconds in all, reading AND answering: a client that sends or reads a
// byte at a time can't stall the feed for longer than that.
void WebServer::serve(int fd) {
  std::string req;
  char buf[4096];
  size_t headEnd = std::string::npos;
  deadline_ = millis() + 3000;
  while (headEnd == std::string::npos && req.size() < 16384) {
    if (late()) return;
    ssize_t r = recv(fd, buf, sizeof buf, 0);
    if (r <= 0) return;
    req.append(buf, (size_t)r);
    headEnd = req.find("\r\n\r\n");
  }
  if (headEnd == std::string::npos) return;
  std::string head = req.substr(0, headEnd), body = req.substr(headEnd + 4);
  size_t sp1 = head.find(' '), sp2 = head.find(' ', sp1 + 1);
  if (sp1 == std::string::npos || sp2 == std::string::npos) return;
  std::string method = head.substr(0, sp1), target = head.substr(sp1 + 1, sp2 - sp1 - 1);
  size_t contentLength = 0;
  headers_.clear();
  for (size_t at = head.find("\r\n"); at != std::string::npos; at = head.find("\r\n", at + 2)) {
    std::string line = head.substr(at + 2, head.find("\r\n", at + 2) - at - 2);
    if (strncasecmp(line.c_str(), "Content-Length:", 15) == 0) contentLength = strtoul(line.c_str() + 15, nullptr, 10);
    size_t colon = line.find(':');
    if (colon == std::string::npos) continue;
    std::string name = line.substr(0, colon);
    for (auto &w : wanted_)
      if (strcasecmp(w.c_str(), name.c_str()) == 0) {
        size_t v = line.find_first_not_of(" \t", colon + 1);
        headers_[w] = v == std::string::npos ? "" : line.substr(v);
      }
  }
  if (contentLength > 65536) return;
  while (body.size() < contentLength) {
    if (late()) return;
    ssize_t r = recv(fd, buf, sizeof buf, 0);
    if (r <= 0) return;
    body.append(buf, (size_t)r);
  }
  args_.clear();
  extra_.clear();
  sent_ = false;
  failed_ = false;
  contentLength_ = -1;
  std::string path = target;
  size_t q = target.find('?');
  if (q != std::string::npos) {
    path = target.substr(0, q);
    parseForm(target.substr(q + 1), args_);
  }
  if (method == "POST") parseForm(body.substr(0, contentLength), args_);
  HTTPMethod m = method == "GET" ? HTTP_GET : method == "POST" ? HTTP_POST : HTTP_ANY;
  clientFd_ = fd;
  bool handled = false;
  for (auto &rt : routes_)
    if (rt.path == path && (rt.method == HTTP_ANY || rt.method == m)) {
      rt.fn();
      handled = true;
      break;
    }
  if (!handled && notFound_) notFound_();
  if (!sent_) send(500, "text/plain", "No reply");
  clientFd_ = -1;
}

String WebServer::header(const char *name) const {
  for (auto &h : headers_)
    if (strcasecmp(h.first.c_str(), name) == 0) return String(h.second);
  return String();
}

void WebServer::send(int code, const char *type, const String &body) {
  if (clientFd_ < 0 || sent_) return;
  sent_ = true;
  const char *reason = code == 200 ? "OK" : code == 303 ? "See Other" : code == 404 ? "Not Found" : "Error";
  size_t length = contentLength_ >= 0 ? (size_t)contentLength_ : body.length();
  std::string out = "HTTP/1.0 " + std::to_string(code) + " " + reason + "\r\nContent-Type: " + type +
                    "\r\nContent-Length: " + std::to_string(length) + "\r\nConnection: close\r\n" + extra_ + "\r\n" + body.str();
  sendAll(out.data(), out.size());
}

void WebServer::setContentLength(size_t n) {
  contentLength_ = (long)n;
  deadline_ = millis() + 30000;  // a file sent in pieces: the panel allows it 30 s (web.cpp, handleLog)
  timeval tv{5, 0};              // and a Wi-Fi hiccup of a second or two doesn't end the download
  if (clientFd_ >= 0) setsockopt(clientFd_, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
}

void WebServer::sendContent(const char *data, size_t n) {
  if (clientFd_ < 0 || !sent_) return;
  sendAll(data, n);
}

bool WebServer::sendAll(const char *p, size_t n) {
  size_t at = 0;
  while (at < n && !failed_) {
    if (late()) failed_ = true;  // a client reading very slowly: give up rather than hold up the live feed
    ssize_t w = failed_ ? -1 : ::send(clientFd_, p + at, n - at, MSG_NOSIGNAL);
    if (w <= 0) failed_ = true;
    else at += (size_t)w;
  }
  return !failed_;
}
