// MESHtop on Linux: where things live.
// The data folder stands in for the panel's memory card and has the same layout (maps/, tiles/,
// scopething/chats/), so a card from a panel can be used as it is:  MESHTOP_DATA=/media/pi/CARD
// Settings (the panel keeps them in flash, not on the card) go in <data>/nvs/.
#pragma once
#include <string>

namespace lx {
const std::string &dataDir();                       // no trailing slash
inline std::string cardPath(const std::string &p) { return dataDir() + p; }  // p starts with '/'
void makeParents(const std::string &path);          // every folder above a file
int httpPort();                                     // settings page port (MESHTOP_PORT, default 8080)
// Leaving MESHtop, with this exit code, whichever way it goes: the window closed or Ctrl+Q (board_linux.cpp,
// 0) or ESP.restart() (Reset Wi-Fi on the settings page, 3). The radio link is closed first (main_linux.cpp).
[[noreturn]] void quit(int code);
}  // namespace lx
