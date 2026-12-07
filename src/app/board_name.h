// The board MESHtop runs on, by name: the start-up line and the Status page's Version line say
// "MESHtop v... for <boardName()>", and the settings page's header starts with it.
#pragma once

#ifdef MESHTOP_LINUX
const char *boardName();  // linux/board_name.cpp: the computer's own name for its board, else "Linux"
#else
inline const char *boardName() {
  // MESHTOP_W, as the Status page chose before: only the ESP32-P4 builds set the bigger screen
  // (platformio.ini), and a build flag is seen by every file without an include, the desktop simulator's
  // 1024 x 600 build too, which has no sdkconfig.h for CONFIG_IDF_TARGET_ESP32P4.
#if defined(MESHTOP_W) && MESHTOP_W > 800
  return "CrowPanel Advanced ESP32-P4";
#else
  return "CrowPanel 7\"";
#endif
}
#endif
