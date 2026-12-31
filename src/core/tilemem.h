// How the map's tile cache gives memory back, as plain logic so the tests can play it through
// (sim/test_model.cpp does, for every amount of free memory).
//
// Three amounts of free PSRAM decide everything (the values are in device/limits.h):
//   trimBelow      under this, tiles the map is NOT showing are let go
//   admitAt        a new tile is only read and decoded with at least this much free
//   criticalBelow  under this on two checks in a row (or under half of it on one), tiles the map IS
//                  showing are let go as well, until admitAt is free again
//
// The rule that keeps the map from fighting itself: admitAt is at least criticalBelow plus one tile plus
// the tile's file. A tile that was let in can then never push memory under criticalBelow by itself, so
// loading the tiles of the screen cannot make the cache throw them out again. Twice this went wrong, and
// both times tiles went black in turn and came back, for ever:
//   3.1.26        the trim took the least-used tile whatever it was, also one on the screen
//   3.1.27-34     admitAt and criticalBelow were the same 400 KB: a screen of 15 tiles that left 393 KB
//                 free was let in, then counted as an emergency, cut to 11 and let in again
//
//   3.1.35        a map that had not been redrawn for a minute counted as hidden. A map that is showing
//                 but has had no reason to redraw then lost a tile whenever under trimBelow was free, and
//                 that tile was black at the next redraw until it had been loaded again
//
// "Showing" means: used by the map's latest redraw, however long ago that was, unless the map itself has
// been off the screen (another tab is up) for a minute: tileOnScreen() below. main.cpp also sends a
// redraw's requests for new tiles only after it has let go of the tiles that redraw no longer used, so that
// moving the map with memory tight makes room first and asks second (asked the other way round, the new
// tiles were refused and then waited a minute to be asked for again).
#pragma once
#include <cstddef>
#include <cstdint>

namespace st {

struct TileLimits {
  size_t trimBelow, admitAt, criticalBelow, criticalKeep;
};

// Is a tile on the screen? usedInPass / latestPass: the redraw that last used the tile, and the map's latest
// redraw. mapHiddenForMs: how long the map has been off the screen, 0 while it is showing.
constexpr uint32_t TILE_HIDDEN_GRACE_MS = 60000;  // a quick look at another tab costs no tiles
inline bool tileOnScreen(uint32_t usedInPass, uint32_t latestPass, uint32_t mapHiddenForMs) {
  return usedInPass == latestPass && mapHiddenForMs <= TILE_HIDDEN_GRACE_MS;
}

// May a new tile be read and decoded with this much PSRAM free?
inline bool tileAdmit(size_t freeBytes, const TileLimits &L) { return freeBytes >= L.admitAt; }

// Fed the free PSRAM once a second: true while it has been under criticalBelow twice in a row. One low
// reading can be a download being parsed or a tile being decoded, which is over in a moment. Under half of
// criticalBelow there is no waiting for a second reading.
struct TileCritical {
  int low = 0;
  bool check(size_t freeBytes, const TileLimits &L) {
    low = freeBytes < L.criticalBelow ? (low < 1000 ? low + 1 : low) : 0;
    return low >= 2 || freeBytes < L.criticalBelow / 2;
  }
};

// The next tile to let go, or -1 for none. `onScreen(i)` and `used(i)` (a millisecond clock) describe tile i.
//  - tiles off the screen go while less than trimBelow is free, the one used longest ago first
//  - in the critical state, tiles on the screen go too (after the others), while less than admitAt is free
//    and more than criticalKeep are held
template <class OnScreen, class Used>
int tileToDrop(size_t count, size_t freeBytes, bool critical, const TileLimits &L, OnScreen onScreen, Used used) {
  if (freeBytes >= L.trimBelow) return -1;
  bool takeShown = critical && freeBytes < L.admitAt && count > L.criticalKeep;
  int pick = -1;
  bool pickShown = false;
  for (size_t i = 0; i < count; i++) {
    bool shown = onScreen(i);
    if (shown && !takeShown) continue;
    bool better = pick < 0 || (pickShown && !shown) || (pickShown == shown && (int32_t)(used(i) - used((size_t)pick)) < 0);
    if (better) {
      pick = (int)i;
      pickShown = shown;
    }
  }
  return pick;
}

// ---- Where a map tile comes from --------------------------------------------------------------------------
// With a CARTO key, the night map should be CARTO's everywhere, and no square should be left empty while
// CARTO's tile is on its way.
//   up to 3.1.37  any tile on the memory card won over CARTO: a CARTO map had patches of the panel's own
//                 darkened OpenStreetMap tiles wherever the card had one (the panel saves every tile it
//                 downloads, so that was wherever the map had been looked at before the key)
//   3.1.38        CARTO first, the card's other maps only if CARTO failed: right in the end, but at start-up
//                 squares stayed empty for two minutes (tile downloads came after the whole node list), and a
//                 square filled from the card while Wi-Fi was still connecting stayed that way
// Now: CARTO's tile from the card if the panel saved it earlier. Otherwise the card's other maps fill the
// square at once, as a stand-in, and the map asks for CARTO's own tile ("upgrade") until it has it: the tile
// is downloaded, saved on the card and swapped in. If the card has nothing at all, CARTO's tile is downloaded
// the ordinary way.
//
// The card worker looks first, then the network task (device/net_card.cpp); main.cpp keeps the stand-ins.
struct TileAsk {
  bool night;     // the dark map style
  bool cartoKey;  // a CARTO key is set
  bool upgrade;   // the map shows a stand-in for this tile and asks for the wanted one
  // Map source "online first": every tile from the card is a stand-in, until the download has worked. Before,
  // it stayed on the screen: after a power cut the router has Wi-Fi up well before the internet is back.
  bool onlineFirst = false;
};
inline bool tileWantsCarto(const TileAsk &a) { return a.night && a.cartoKey; }
// Card worker: may it answer from the card's other maps (map packs, saved OpenStreetMap tiles)?
// Yes, except when the map asks for CARTO's own tile to replace just such a stand-in.
inline bool tileCardOthers(const TileAsk &a) { return !((a.onlineFirst || tileWantsCarto(a)) && a.upgrade); }
// Is a tile from the card a stand-in (another map's tile where CARTO's is wanted)?
inline bool tileStandIn(const TileAsk &a, bool isCartoCopy) { return a.onlineFirst || (tileWantsCarto(a) && !isCartoCopy); }
// Network task, nothing could be downloaded: tell the map the tile is missing? Not for an upgrade: the map
// keeps its stand-in and asks again later.
inline bool tileReportMiss(const TileAsk &a) { return !((a.onlineFirst || tileWantsCarto(a)) && a.upgrade); }
// How long the map waits before it asks for an upgrade, by how often it has asked already: soon at first,
// then less and less often (a wrong key or a CARTO outage must not mean a request per tile every few seconds).
inline uint32_t tileUpgradeWaitMs(int asked) {
  static const uint32_t wait[] = {2000, 30000, 60000, 120000, 240000, 480000};
  return asked < 6 ? wait[asked < 0 ? 0 : asked] : 600000;
}
// Online first: ask at least once a minute, so the map is current soon after the internet is back. While it is
// down the network task's own pause (net_card.cpp) keeps this cheap.
inline uint32_t tileRefreshWaitMs(int asked, bool onlineFirst) {
  uint32_t w = tileUpgradeWaitMs(asked);
  return onlineFirst && w > 60000 ? 60000 : w;
}

}  // namespace st
