// Every memory and timing limit the panel works within, in one place, with why each has its value.
// The panel: ESP32-S3, 8 MB PSRAM, ~37 KB internal RAM free with the radio connected (normal, not a leak).
// The chat limits are in core/model.h (CHAT_PER_CHANNEL, CHAT_TOTAL, CHAT_OBSERVERS): the simulator tests them.
// The screen library's internal-RAM fallback limit is in device/lv_mem_psram.c (LV_INTERNAL_FALLBACK_MAX, 1 KB).
#pragma once
#include <cstddef>
#include <cstdint>

namespace lim {

// ---- PSRAM
// Map tiles held in memory: 128 KB each. 16 is about 1.5 screens.
#if defined(MESHTOP_W) && MESHTOP_W > 800
constexpr size_t TILE_SLOTS = 40;  // 1024 x 600 shows up to 5 x 4 tiles, and the P4 panels have 32 MB of PSRAM
#else
constexpr size_t TILE_SLOTS = 16;
#endif
// When PSRAM free drops under this, the tile cache lets its least-used tiles go...
constexpr size_t TILE_TRIM_BELOW = 800 * 1024;  // only tiles the map isn't showing: see trimTiles() in main.cpp
// ...but always keeps this many (a screenful).
constexpr size_t TILE_TRIM_KEEP = 10;
// Under this the panel is in trouble (3.1.24 crashed when opening a long chat with 160 KB free): the tile
// cache drops to TILE_PRESSURE_KEEP and spare tile buffers are freed. Checked once a second.
constexpr size_t TILE_PRESSURE_BELOW = 400 * 1024;  // the same as TILE_MIN_PSRAM: no new tile arrives to undo it
constexpr size_t TILE_PRESSURE_KEEP = 4;
// Tiles wait (asked again in a minute) when PSRAM free is under this. A day of running normally sits at
// 550-700 KB (640 KB in 3.1.14 was too high: maps stopped loading). Since 3.1.18 decoding needs no new memory.
constexpr size_t TILE_MIN_PSRAM = 400 * 1024;
// Free PSRAM to leave untouched when reading the end of a log file from the card for the web page.
constexpr size_t READ_TAIL_SPARE = 300 * 1024;
// Nodes asked of CoreScope per page: ~100 KB of JSON. After a day PSRAM has no 256 KB pieces left.
constexpr int NODE_PAGE = 100;

// ---- internal RAM (Wi-Fi, Bluetooth, TLS, the display driver)
// Tile downloads wait when internal free is under this. A secure connection keeps its buffers in PSRAM, so it
// needs far less (50 KB in 3.1.12-3.1.15 was above the ~37 KB normal, so no tile downloaded).
constexpr size_t TILE_MIN_INTERNAL = 20000;
// If tile downloads have waited for internal RAM this long, the idle CoreScope connection is closed to free it.
constexpr uint32_t TILE_WAIT_RESCUE_MS = 3 * 60 * 1000;

// ---- distances and times
// Nodes kept from CoreScope: your radius plus this, so repeaters just outside still get names on paths.
constexpr double KEEP_MARGIN_MI = 25;
// With the radio ready but CoreScope not live for this long, the map shows what the radio hears instead.
constexpr uint32_t FALLBACK_AFTER_MS = 2 * 60 * 1000;

}  // namespace lim
