// Rules for talking to a CoreScope server that can be tested off the panel:
// how a typed server address is cleaned, and when the node list has more pages.
#pragma once
#include <string>

namespace st {

// What people paste into "Server address" is often the page in their browser
// ("https://analyzer.example.org/live#/live"), and MESHtop adds its own paths to whatever is saved. Keep the
// server and drop the page: the part after '#' or '?', trailing slashes, and a last path part that is one of
// the web app's own pages. A server that really lives under a path ("https://example.org/corescope") is kept.
inline std::string cleanServer(std::string s) {
  auto trim = [](std::string &t) {
    while (!t.empty() && (unsigned char)t.back() <= ' ') t.pop_back();
    size_t i = 0;
    while (i < t.size() && (unsigned char)t[i] <= ' ') i++;
    t.erase(0, i);
  };
  trim(s);
  if (s.empty()) return s;
  size_t cut = s.find_first_of("#?");
  if (cut != std::string::npos) s.erase(cut);
  trim(s);
  size_t scheme = s.find("://");
  size_t hostAt = scheme == std::string::npos ? 0 : scheme + 3;
  auto lower = [](std::string t) {
    for (char &c : t) c = (char)tolower((unsigned char)c);
    return t;
  };
  if (scheme != std::string::npos) s = lower(s.substr(0, hostAt)) + s.substr(hostAt);
  static const char *const PAGES[] = {"live", "map", "nodes", "packets", "channels", "observers", "analytics", "home",
                                      "traces", "perf", "audio-lab", "index.html", "api", "ws"};
  for (int round = 0; round < 4; round++) {
    while (s.size() > hostAt && s.back() == '/') s.pop_back();
    size_t slash = s.rfind('/');
    if (slash == std::string::npos || slash < hostAt) break;
    std::string last = lower(s.substr(slash + 1));
    bool page = false;
    for (const char *p : PAGES)
      if (last == p) page = true;
    if (!page) break;
    s.erase(slash);
  }
  while (s.size() > hostAt && s.back() == '/') s.pop_back();
  // the host name itself is not case sensitive; a path is
  size_t pathAt = s.find('/', hostAt);
  std::string host = lower(s.substr(hostAt, pathAt == std::string::npos ? std::string::npos : pathAt - hostAt));
  s = s.substr(0, hostAt) + host + (pathAt == std::string::npos ? "" : s.substr(pathAt));
  return s;
}

// After one page of /api/nodes: is there another?
// Newer CoreScope says so itself ("has_more"). Older ones only give the size of the whole list ("total"), and
// some give neither: then a full page means "ask again", and an empty next page ends it.
// Until 3.1.40 a missing "has_more" meant "no": on such a server the panel stopped after the first 100 nodes.
struct PageSeen {
  bool hasMoreKnown = false;  // the answer had a has_more / hasMore field
  bool hasMore = false;
  int serverTotal = -1;  // the answer's "total", -1 when it had none
  int got = 0;           // nodes in this page
  int loaded = 0;        // nodes in all pages so far, this one included
  int pageSize = 100;    // what was asked for
};
inline bool morePages(const PageSeen &p) {
  if (p.got <= 0) return false;
  if (p.hasMoreKnown) return p.hasMore;
  if (p.serverTotal >= 0) return p.loaded < p.serverTotal;
  return p.got >= p.pageSize;
}

}  // namespace st
