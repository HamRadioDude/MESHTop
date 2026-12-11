// The node list as kept on the memory card (3.1.51), so the map isn't empty after a restart while CoreScope's
// list is downloaded again (a few minutes on a big server). One text file: a first line that says which
// server, area and radius the list was fetched for (a list for other settings is not used), then one node
// per line, its fields separated by tabs:
//   key <tab> name <tab> role <tab> lat <tab> lon <tab> last heard (ms)      lat and lon are empty without a position
// Only what CoreScope's own list gave is in it: nothing a radio connected to the panel heard.
// Portable, and tested on a computer (sim/nodetest).
#pragma once
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

namespace st {

inline std::string nodeFileHead(const std::string &server, const std::string &area, int radiusMi) {
  std::string h = "MESHtop nodes 1\t" + server + "\t" + area + "\t" + std::to_string(radiusMi);
  for (auto &c : h)
    if (c == '\n' || c == '\r') c = ' ';
  return h;
}

// One node as a line (with its newline). N: anything with key, name, role, hasLoc, lat, lon, last.
template <class N>
std::string nodeFileLine(const N &n) {
  std::string name = n.name;
  for (auto &c : name)
    if ((unsigned char)c < ' ') c = ' ';  // a tab or a new line in a name would break the line apart
  char pos[48] = "\t";
  if (n.hasLoc) snprintf(pos, sizeof pos, "%.6f\t%.6f", n.lat, n.lon);
  char last[24];
  snprintf(last, sizeof last, "\t%lld\n", (long long)n.last);
  return n.key + "\t" + name + "\t" + n.role + "\t" + pos + last;
}

// A line (ended by '\0', without its newline; it is changed) into a node. false: not a node's line.
template <class N>
bool nodeFileParse(char *line, N &n) {
  char *f[6];
  int k = 0;
  f[k++] = line;
  for (char *p = line; *p && k < 6; p++)
    if (*p == '\t') {
      *p = 0;
      f[k++] = p + 1;
    }
  if (k != 6 || !*f[0]) return false;
  n.key = f[0];
  n.name = f[1];
  n.role = f[2];
  n.hasLoc = *f[3] && *f[4];
  n.lat = n.hasLoc ? strtod(f[3], nullptr) : 0;
  n.lon = n.hasLoc ? strtod(f[4], nullptr) : 0;
  n.last = strtoll(f[5], nullptr, 10);
  return true;
}

}  // namespace st
