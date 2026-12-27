// A reply that is a web page instead of data (issue #33). Most often a bot check (Anubis and the like) in front
// of a CoreScope server, which wants a browser to run its script before it lets anyone through.
//
// This is checked BEFORE the reply is read as JSON: MESHtop reads its big replies through a filter (only the
// fields it uses), and a filtered read of an HTML page reports success with nothing in it, so a check made only
// after a failed read never ran (found by iTracMan). JSON never starts with '<', so this can't misfire on data.
// Used by the panel (device/net.cpp) and the Linux build (linux/net_linux.cpp).
#pragma once

#include <cstddef>

namespace webpage {

constexpr int CODE = -40;  // getJson()'s result for such a reply. Not tried again: it answers the same every time.

constexpr const char *MESSAGE =
    "The server sent a web page, not data: it may be asking for a browser check (bot protection). Ask its owners to let /api through.";

inline bool looksLike(const char *b, size_t n) {
  size_t i = 0;
  if (n >= 3 && (unsigned char)b[0] == 0xEF && (unsigned char)b[1] == 0xBB && (unsigned char)b[2] == 0xBF) i = 3;  // UTF-8 BOM
  for (size_t k = 0; i < n && k < 64 && (b[i] == ' ' || b[i] == '\t' || b[i] == '\r' || b[i] == '\n'); i++, k++) {
  }
  return i < n && b[i] == '<';
}

}  // namespace webpage
