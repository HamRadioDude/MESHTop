// Host test of the node list file format (src/core/nodefile.h, 3.1.51).
//   g++ -std=c++20 -Isrc sim/nodetest/test_nodefile.cpp -o /tmp/nodetest && /tmp/nodetest
#include "core/nodefile.h"

#include <cstdio>
#include <vector>

struct N {
  std::string key, name, role;
  bool hasLoc = false;
  double lat = 0, lon = 0;
  int64_t last = 0;
};
static int fails = 0;
#define CHECK(c)                                        \
  do {                                                  \
    if (!(c)) {                                         \
      printf("FAIL line %d: %s\n", __LINE__, #c);       \
      fails++;                                          \
    }                                                   \
  } while (0)

static bool roundTrip(const N &a, N &b) {
  std::string l = st::nodeFileLine(a);
  if (l.empty() || l.back() != '\n') return false;
  l.pop_back();
  std::vector<char> buf(l.begin(), l.end());
  buf.push_back(0);
  return st::nodeFileParse(buf.data(), b);
}

int main() {
  N a{"ab12cd", "Hilltop Repeater", "repeater", true, 36.162664, -86.781602, 1765300000123LL}, b;
  CHECK(roundTrip(a, b));
  CHECK(b.key == a.key && b.name == a.name && b.role == a.role && b.hasLoc);
  CHECK(b.lat > 36.16266 && b.lat < 36.16267 && b.lon < -86.7816 && b.lon > -86.78161);
  CHECK(b.last == a.last);

  N c{"ff00", "", "", false, 0, 0, 0}, d;  // no name, no role, no position, never heard
  CHECK(roundTrip(c, d));
  CHECK(d.key == "ff00" && d.name.empty() && d.role.empty() && !d.hasLoc && d.last == 0);

  N e{"aa", "two\twords\nhere", "companion", true, -33.5, 151.25, 5}, f;  // a tab and a new line in a name
  CHECK(roundTrip(e, f));
  CHECK(f.name == "two words here" && f.role == "companion" && f.hasLoc && f.lat == -33.5 && f.lon == 151.25);
  CHECK(st::nodeFileLine(e).find('\n') == st::nodeFileLine(e).size() - 1);  // one line, whatever the name

  N g{"aa", "\xF0\x9F\x93\xA1 Relay \xC3\xA9", "room", true, 0.000001, -0.000001, 9}, h;  // emoji and accents pass through
  CHECK(roundTrip(g, h));
  CHECK(h.name == g.name && h.hasLoc);

  // lines that are not nodes
  char bad1[] = "", bad2[] = "only\ttwo", bad3[] = "\tname\trole\t1\t2\t3", head[] = "MESHtop nodes 1\thttps://x\t37201\t60";
  N z;
  CHECK(!st::nodeFileParse(bad1, z) && !st::nodeFileParse(bad2, z) && !st::nodeFileParse(bad3, z) && !st::nodeFileParse(head, z));

  // the first line: other settings give another line, and it is always one line
  CHECK(st::nodeFileHead("https://a", "37201", 60) == "MESHtop nodes 1\thttps://a\t37201\t60");
  CHECK(st::nodeFileHead("https://a", "37201", 60) != st::nodeFileHead("https://a", "37201", 200));
  CHECK(st::nodeFileHead("https://a", "37201", 60) != st::nodeFileHead("https://b", "37201", 60));
  CHECK(st::nodeFileHead("https://a", "Nash\nville", 60).find('\n') == std::string::npos);

  printf(fails ? "node file tests: %d FAILED\n" : "node file tests: ok\n", fails);
  return fails ? 1 : 0;
}
