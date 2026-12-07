// boardName() on Linux (board_name.cpp): the name it makes of a device tree model, from files made here.
// Run by "make -C linux board-test"; exits 1 if any check fails.
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <string>

#include "app/board_name.h"

namespace lx {
std::string deviceTreeModel(const char *path);  // board_name.cpp
}

static int failed = 0;

// Control characters as \0, \n, ...: printf("%s") would stop at a NUL left in the name and hide it.
static std::string shown(const std::string &s) {
  std::string o;
  for (unsigned char c : s) {
    if (c >= ' ' && c != 0x7f) o += (char)c;
    else {
      char b[8];
      snprintf(b, sizeof b, c ? "\\x%02x" : "\\0", c);
      o += b;
    }
  }
  return o;
}

static void check(const char *what, const std::string *content, const std::string &want) {
  char path[] = "/tmp/meshtop-board-XXXXXX";
  int fd = mkstemp(path);
  if (fd < 0) {
    perror("mkstemp");
    exit(2);
  }
  bool wrote = content && write(fd, content->data(), content->size()) == (ssize_t)content->size();
  close(fd);
  if (!content) unlink(path);  // no file at all
  else if (!wrote) {
    perror("write");
    exit(2);
  }
  std::string got = lx::deviceTreeModel(path);
  unlink(path);
  bool ok = got == want;
  if (!ok) failed++;
  printf("%s %s: \"%s\"", ok ? "PASS" : "FAIL", what, shown(got).c_str());
  if (!ok) printf(", wanted \"%s\"", shown(want).c_str());
  printf("\n");
}

int main() {
  using std::string;
  const string pi4("Raspberry Pi 4 Model B Rev 1.5\0", 31), pi5("Raspberry Pi 5 Model B Rev 1.0\0\0\0", 33),
      noNul("Raspberry Pi 3 Model B Plus Rev 1.3"), list("first\0second\0", 13), nul("\0", 1), empty, spaced("Board\n\0", 7),
      big(600, 'x');
  check("a Pi 4's, ending in a NUL", &pi4, "Raspberry Pi 4 Model B Rev 1.5");
  check("more than one NUL at the end", &pi5, "Raspberry Pi 5 Model B Rev 1.0");
  check("no NUL", &noNul, noNul);
  check("two strings: the first", &list, "first");
  check("a newline before the NUL", &spaced, "Board");
  check("only a NUL", &nul, "");
  check("an empty file", &empty, "");
  check("no file", nullptr, "");
  check("a long one: cut, not refused", &big, string(256, 'x'));

  // The real thing, as the start-up line and the pages get it: this computer's model, or "Linux" without one
  string own = lx::deviceTreeModel("/proc/device-tree/model");
  string name = boardName();
  bool ok = name == (own.empty() ? "Linux" : own) && boardName() == boardName();  // read once: the same pointer
  if (!ok) failed++;
  printf("%s boardName() on this computer: \"%s\"\n", ok ? "PASS" : "FAIL", shown(name).c_str());

  if (failed) printf("%d failed\n", failed);
  else printf("all passed\n");
  return failed ? 1 : 0;
}
