// boardName() on Linux (src/app/board_name.h): the board's own name, as its device tree gives it
// ("Raspberry Pi 4 Model B Rev 1.5"), for the start-up line, the Status page and the settings page.
// A PC or a virtual machine has no device tree: then it is "Linux".
#include "app/board_name.h"

#include <cstdio>
#include <string>

namespace lx {

// The model in a device tree file, or "" without one. The file holds a C string: the NUL that ends it,
// and anything after it, are not part of the name. Any failure to read it is "" too, so the name shown is
// "Linux": nothing is logged, as this is first asked in the middle of the start-up line, and on a PC the
// file is missing anyway.
std::string deviceTreeModel(const char *path) {
  std::string m;
  if (FILE *f = fopen(path, "rb")) {
    char buf[256];  // Pi models are about 30 characters
    m.assign(buf, fread(buf, 1, sizeof buf, f));
    fclose(f);
  }
  if (size_t nul = m.find('\0'); nul != std::string::npos) m.resize(nul);
  while (!m.empty() && (unsigned char)m.back() <= ' ') m.pop_back();
  return m;
}

}  // namespace lx

const char *boardName() {
  // Read once (it can't change while MESHtop runs), and safe to ask from any thread: the start-up line,
  // the UI's Status page and the network thread's settings page all do.
  static const std::string name = [] {
    std::string m = lx::deviceTreeModel("/proc/device-tree/model");
    return m.empty() ? std::string("Linux") : m;
  }();
  return name.c_str();
}
