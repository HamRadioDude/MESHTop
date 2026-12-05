// Every memory and timing limit the panel works within, in one place, with why each has its value.
// The panel: ESP32-S3, 8 MB PSRAM, ~37 KB internal RAM free with the radio connected (normal, not a leak).
// The chat limits are in core/model.h (CHAT_PER_CHANNEL, CHAT_TOTAL, CHAT_OBSERVERS): the simulator tests them.
// The screen library's internal-RAM fallback limit is in device/lv_mem_psram.c (LV_INTERNAL_FALLBACK_MAX, 1 KB).
#pragma once
#include <cstddef>
#include <cstdint>

#include "core/tilemem.h"

namespace lim {

// ---- PSRAM
// Map tiles held in memory: 128 KB each. 16 is about 1.5 screens.
#if defined(MESHTOP_W) && MESHTOP_W > 800
constexpr size_t TILE_SLOTS = 40;  // 1024 x 600 shows up to 5 x 4 tiles, and the P4 panels have 32 MB of PSRAM
#else
constexpr size_t TILE_SLOTS = 16;
#endif
// The three amounts of free PSRAM that steer the map's tile cache. The logic is in core/tilemem.h.
// Under this, tiles the map isn't showing are let go (and spare tile buffers are freed).
constexpr size_t TILE_TRIM_BELOW = 800 * 1024;
// A new tile is only read and decoded with this much free; otherwise it waits and is asked for again in a
// minute. (640 KB in 3.1.14 was too high: maps stopped loading.) Since 3.1.18 decoding needs no new memory
// beyond the tile itself.
constexpr size_t TILE_MIN_PSRAM = 400 * 1024;
// Under this on two checks a second apart (or under half of it on one), the panel is in trouble (3.1.24
// crashed opening a long chat with 160 KB free): tiles the map is showing are let go too, down to
// TILE_CRITICAL_KEEP, until TILE_MIN_PSRAM is free again. This must stay a tile (128 KB) and its file (up to
// ~60 KB) under TILE_MIN_PSRAM, so that a tile which was let in can never set it off. From 3.1.26 to 3.1.34
// both were 400 KB: a screen of 15 tiles that left 393 KB free was let in, cut to 11 as an emergency and let
// in again, for ever (tiles going black in turn).
constexpr size_t TILE_CRITICAL_BELOW = 200 * 1024;
constexpr size_t TILE_CRITICAL_KEEP = 4;
static_assert(TILE_MIN_PSRAM >= TILE_CRITICAL_BELOW + 128 * 1024 + 64 * 1024, "a tile that is let in must not be able to set off the critical trim");
constexpr st::TileLimits TILE_LIMITS = {TILE_TRIM_BELOW, TILE_MIN_PSRAM, TILE_CRITICAL_BELOW, TILE_CRITICAL_KEEP};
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
// How long one tile download waits for internal RAM to come back before it is put off (3.1.41).
constexpr uint32_t TILE_GATE_WAIT_MS = 2500;

// ---- the log file on the SD card (3.1.49)
// The log is kept in two files, the one being written and the one before it. At about 110 KB an hour on a quiet
// server that is some 9 hours each. A whole file is sent by the settings page in one go, by the network task,
// so it must not be so big that the live feed goes unanswered for long.
constexpr size_t LOG_FILE_MAX = 1024 * 1024;
// With less than this free on the card (when the card says how much), no log is written.
constexpr uint64_t LOG_MIN_FREE = 20ull * 1024 * 1024;

// ---- distances and times
// Nodes kept from CoreScope: your radius plus this, so repeaters just outside still get names on paths.
constexpr double KEEP_MARGIN_MI = 25;
// With the radio ready but CoreScope not live for this long, the map shows what the radio hears instead.
constexpr uint32_t FALLBACK_AFTER_MS = 2 * 60 * 1000;

}  // namespace lim
