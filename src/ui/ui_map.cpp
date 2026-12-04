// MAP screen: baked base layer (tiles, radius ring, nodes) on a canvas + animated streak overlay.
#include <chrono>
#ifdef SCOPETHING_DEVICE
#include <esp_timer.h>
#endif
#include <algorithm>
#include <cmath>
#include <ctime>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "ui_int.h"
#include "core/textfix.h"

#if defined(SCOPETHING_DEVICE)
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#define MAP_YIELD() vTaskDelay(1)
#else
#define MAP_YIELD() ((void)0)
#endif

namespace ui {
using namespace st;

static constexpr int TILE = 256;
static constexpr int MAX_ANIMS = 36;
static constexpr int MAX_PULSES = 40;

static lv_obj_t *root, *canvas, *fx;
static lv_obj_t *feedPanel, *tools, *btnPause, *legend, *attrib, *pausedBadge;
static lv_obj_t *card, *cardRole, *cardName, *cardMeta, *btnStar, *btnWatch;
// the live traffic panel folds down to one line (Settings.feedFolded): a pull tab folds it, the line unfolds it
static lv_obj_t *feedTab, *feedLine, *feedLineTag, *feedLineWho, *feedLineAgo;
struct FeedRow {
  lv_obj_t *box, *tag, *ago, *who, *det;
};
static FeedRow frows[5];
// the colours last given to each row (forgotten when the screens are built again: new objects, perhaps a new theme)
static uint32_t tagCol[5], boxCol[5], lineCol = 0;
static bool colSet[5] = {false, false, false, false, false}, lineSet = false;
static lv_obj_t *feedEmpty;

static uint16_t *buf = nullptr;
static int W = SCR_W, H = MAIN_H;
static double vLat = 41.8781, vLon = -87.6298;
static int vZ = 9;
static double cwx = 0, cwy = 0;  // world px of view center
static int dragDx = 0, dragDy = 0;
static bool dragging = false, dragMoved = false;
static lv_point_t dragStart;
static bool baseDirty = true, paused = false, visible = true;
static uint32_t lastBake = 0;
static std::string selKey;

struct Anim {
  std::vector<LatLon> pts;
  uint32_t color;
  uint32_t t0, dur;
  bool mine, pulsed;
  lv_area_t box;
  bool hasBox;
  // what was last drawn, so only what changes is drawn again (3.1.42)
  float lastHead = -1;  // how far along the route the bright head was, in pixels (-1: not drawn yet)
  int lastStep = -1;    // the fading step the faint line was drawn at
  bool glowGone = false;
  bool hasLine = true;  // its faint line is drawn (not always, when the panel can't keep up: see `lean`)
  // where its points are on the screen, worked out once for each view of the map (3.1.45, see ensureScr)
  std::vector<double> mx, my;
  std::vector<lv_point_precise_t> scr;
  std::vector<float> cum;
  uint32_t scrGen = 0;
};
struct Pulse {
  LatLon ll;
  uint32_t color;
  uint32_t t0;
  bool small;
  lv_area_t box;
  bool hasBox;
  double mx = -1, my = -1;
  float sx = 0, sy = 0;
  uint32_t scrGen = 0;
};
static std::vector<Anim> anims;
static std::vector<Pulse> pulses;
static std::vector<PathStop> pinStops;  // a route pinned from MESH (see mapShowPath)
static bool pinStar = false;
static std::string pinTitle;
static lv_obj_t *pinBar, *pinLbl;
static void showPinBar();
static uint32_t fxNow = 0;

struct Hit {
  int idx;
  int16_t x, y;
};
static std::vector<Hit> hits;
static int onMap = 0;

// ---------------------------------------------------------------- projection
static void worldXY(double lat, double lon, int z, double &x, double &y) {
  double s = TILE * std::pow(2.0, z);
  double sl = std::sin(lat * M_PI / 180.0);
  sl = std::fmin(std::fmax(sl, -0.9999), 0.9999);
  x = (lon + 180.0) / 360.0 * s;
  y = (0.5 - std::log((1 + sl) / (1 - sl)) / (4 * M_PI)) * s;
}
static void unproject(double x, double y, int z, double &lat, double &lon) {
  double s = TILE * std::pow(2.0, z);
  lon = x / s * 360.0 - 180.0;
  double n = M_PI - 2 * M_PI * y / s;
  lat = 180.0 / M_PI * std::atan(0.5 * (std::exp(n) - std::exp(-n)));
}
static void updateCenterW() { worldXY(vLat, vLon, vZ, cwx, cwy); }
static inline void toScreen(double lat, double lon, float &sx, float &sy) {
  double x, y;
  worldXY(lat, lon, vZ, x, y);
  sx = (float)(x - cwx + W / 2.0 + dragDx);
  sy = (float)(y - cwy + H / 2.0 + dragDy);
}
static double metersPerPixel(double lat, int z) { return 156543.03392 * std::cos(lat * M_PI / 180) / std::pow(2.0, z); }
static int fitZoom(double lat, int radiusMi) {
  for (int z = 15; z >= 3; z--)
    if (radiusMi * 1609.34 / metersPerPixel(lat, z) <= H / 2.0 - 16) return z;
  return 3;
}

// ---------------------------------------------------------------- raster helpers (direct to the canvas buffer)
static inline uint16_t c565(uint32_t c) {
  return (uint16_t)((((c >> 16) & 0xFF) >> 3) << 11 | (((c >> 8) & 0xFF) >> 2) << 5 | ((c & 0xFF) >> 3));
}
static inline void blend(uint16_t &d, uint16_t s, int a) {  // a 0..256
  if (a >= 256) {
    d = s;
    return;
  }
  int dr = d >> 11, dg = (d >> 5) & 63, db = d & 31;
  int sr = s >> 11, sg = (s >> 5) & 63, sb = s & 31;
  d = (uint16_t)(((dr + (((sr - dr) * a) >> 8)) << 11) | ((dg + (((sg - dg) * a) >> 8)) << 5) | (db + (((sb - db) * a) >> 8)));
}
static inline void px(int x, int y, uint16_t c, int a = 256) {
  if ((unsigned)x < (unsigned)W && (unsigned)y < (unsigned)H) blend(buf[y * W + x], c, a);
}
static void fillCircle(int cx, int cy, float r, uint16_t c) {
  int ri = (int)std::ceil(r) + 1;
  for (int dy = -ri; dy <= ri; dy++)
    for (int dx = -ri; dx <= ri; dx++) {
      float d = std::sqrt((float)(dx * dx + dy * dy));
      if (d <= r - 0.5f) px(cx + dx, cy + dy, c);
      else if (d < r + 0.5f) px(cx + dx, cy + dy, c, (int)((r + 0.5f - d) * 256));
    }
}
static void ring(int cx, int cy, float r, float w, uint16_t c, int alpha = 256) {
  int ri = (int)std::ceil(r + w) + 1;
  for (int dy = -ri; dy <= ri; dy++)
    for (int dx = -ri; dx <= ri; dx++) {
      float d = std::fabs(std::sqrt((float)(dx * dx + dy * dy)) - r);
      if (d < w / 2 + 0.5f) {
        float cov = std::fmin(1.f, w / 2 + 0.5f - d);
        px(cx + dx, cy + dy, c, (int)(cov * alpha));
      }
    }
}
static void diamond(int cx, int cy, int s, uint16_t c) {
  for (int dy = -s; dy <= s; dy++)
    for (int dx = -s; dx <= s; dx++) {
      int d = std::abs(dx) + std::abs(dy);
      if (d < s) px(cx + dx, cy + dy, c);
      else if (d == s) px(cx + dx, cy + dy, c, 110);
    }
}
static void square(int cx, int cy, int h, uint16_t c) {
  for (int dy = -h; dy <= h; dy++)
    for (int dx = -h; dx <= h; dx++) px(cx + dx, cy + dy, c);
}
static void dashedCircle(int cx, int cy, double r, uint16_t c, int alpha) {
  if (r < 4 || r > 4000) return;
  double circ = 2 * M_PI * r;
  int steps = (int)circ;
  for (int i = 0; i < steps; i++) {
    double along = std::fmod((double)i, 10.0);
    if (along >= 4) continue;  // 4 px on, 6 px off
    double a = (double)i / r;
    int x = cx + (int)std::lround(std::cos(a) * r), y = cy + (int)std::lround(std::sin(a) * r);
    px(x, y, c, alpha);
    px(x + 1, y, c, alpha / 2);
    px(x, y + 1, c, alpha / 2);
  }
}

static uint32_t roleColor(Role r) { return rcol(r); }

// ---------------------------------------------------------------- bake
static void bakeNow();
static uint32_t bakeMaxMs = 0;  // longest redraw since it was last reported (the [mem] log line)
static void bake() {
  uint32_t t0 = lv_tick_get();
  bakeNow();
  uint32_t ms = lv_tick_elaps(t0);
  if (ms > bakeMaxMs) bakeMaxMs = ms;
}
static void bakeNow() {
  baseDirty = false;
  lastBake = lv_tick_get();
  const uint16_t bg = c565(C_BG);
  updateCenterW();

  // Which tiles land where. Nothing is drawn yet.
  struct TileDraw {
    const uint16_t *tp;
    int ox, oy;
    int sh = 0, sx = 0, sy = 0;  // stretched: a lower-zoom tile enlarged 2^sh times, from (sx, sy) in it
  };
  std::vector<TileDraw> draws;
  // day mode always uses the normal (light) street map; at night the user's choice
  std::string style = M->cfg.mapStyle == "none" ? "none" : (dayMode() ? "light" : M->cfg.mapStyle);
  if (style != "none") {
    int n = 1 << vZ;
    int tx0 = (int)std::floor((cwx - W / 2.0) / TILE), tx1 = (int)std::floor((cwx + W / 2.0) / TILE);
    int ty0 = (int)std::floor((cwy - H / 2.0) / TILE), ty1 = (int)std::floor((cwy + H / 2.0) / TILE);
    // centre tiles first so they are requested first
    std::vector<std::pair<int, int>> need;
    for (int ty = ty0; ty <= ty1; ty++)
      for (int tx = tx0; tx <= tx1; tx++) need.push_back({tx, ty});
    double ccx = cwx / TILE, ccy = cwy / TILE;
    std::sort(need.begin(), need.end(), [&](auto &a, auto &b) {
      double da = std::hypot(a.first + .5 - ccx, a.second + .5 - ccy), db = std::hypot(b.first + .5 - ccx, b.second + .5 - ccy);
      return da < db;
    });
    for (auto &t : need) {
      int tx = t.first, ty = t.second;
      if (ty < 0 || ty >= n) continue;
      int wx = ((tx % n) + n) % n;
      const uint16_t *tp = P->tile(vZ, wx, ty, style);
      int ox = (int)std::lround(tx * (double)TILE - cwx + W / 2.0), oy = (int)std::lround(ty * (double)TILE - cwy + H / 2.0);
      if (tp) {
        draws.push_back({tp, ox, oy});
        continue;
      }
      // Not here (yet): enlarge the nearest lower-zoom tile we have, up to 5 levels down. When this one
      // can't be had (offline, or past a map pack's top zoom), ask for the next level down.
      bool missing = P->tileFailed(vZ, wx, ty, style);
      for (int d = 1; d <= 5 && vZ - d >= 0; d++) {
        int px = wx >> d, py = ty >> d;
        const uint16_t *pp = P->tilePeek(vZ - d, px, py, style);
        if (!pp && missing) pp = P->tile(vZ - d, px, py, style);
        if (pp) {
          int part = TILE >> d;
          draws.push_back({pp, ox, oy, d, (wx - (px << d)) * part, (ty - (py << d)) * part});
          break;
        }
        if (missing && !P->tileFailed(vZ - d, px, py, style)) break;  // asked for it: wait before going lower
      }
    }
  }
  const bool drewTile = !draws.empty();
  const bool knockBack = style == "light" && T.dark;  // light tiles are bright: knock them back so streaks pop
  const uint16_t gc = c565(T.grid), dk = c565(C_BG);
  int gox = (int)std::fmod(-cwx + W / 2.0, 40.0), goy = (int)std::fmod(-cwy + H / 2.0, 40.0);
  if (gox < 0) gox += 40;
  if (goy < 0) goy += 40;

  // Build the base map in bands of rows with a short pause between them. Rewriting the whole 768 KB
  // canvas in one burst used more PSRAM bandwidth than the RGB panel could spare, so the picture
  // jumped every time the map was opened.
  static constexpr int BAND = 32;
  for (int y0 = 0; y0 < H; y0 += BAND) {
    int y1 = std::min(H, y0 + BAND);
    for (int i = y0 * W, e = y1 * W; i < e; i++) buf[i] = bg;
    for (auto &d : draws) {
      int x0 = std::max(0, d.ox), x1 = std::min(W, d.ox + TILE);
      if (x1 <= x0) continue;
      int ya = std::max(y0, d.oy), yb = std::min(y1, d.oy + TILE);
      if (!d.sh) {
        for (int y = ya; y < yb; y++) std::memcpy(&buf[y * W + x0], &d.tp[(y - d.oy) * TILE + (x0 - d.ox)], (x1 - x0) * 2);
        continue;
      }
      for (int y = ya; y < yb; y++) {
        const uint16_t *src = &d.tp[(d.sy + ((y - d.oy) >> d.sh)) * TILE + d.sx];
        uint16_t *dst = &buf[y * W];
        for (int x = x0; x < x1; x++) dst[x] = src[(x - d.ox) >> d.sh];
      }
    }
    if (!drewTile) {
      for (int x = gox; x < W; x += 40)
        for (int y = y0; y < y1; y++) buf[y * W + x] = gc;
      for (int y = goy; y < H; y += 40)
        if (y >= y0 && y < y1)
          for (int x = 0; x < W; x++) buf[y * W + x] = gc;
    }
    if (knockBack)
      for (int i = y0 * W, e = y1 * W; i < e; i++) blend(buf[i], dk, 90);
    MAP_YIELD();  // let the panel's DMA catch up
  }

  // watch radius (area mode only)
  if (M->repeaterKey.empty()) {
    float cx, cy;
    int sdx = dragDx, sdy = dragDy;
    dragDx = dragDy = 0;
    toScreen(M->center.lat, M->center.lon, cx, cy);
    dragDx = sdx;
    dragDy = sdy;
    double r = M->cfg.radiusMi * 1609.34 / metersPerPixel(M->center.lat, vZ);
    dashedCircle((int)cx, (int)cy, r, c565(C_ACC), T.dark ? 110 : 170);
  }

  // nodes: companions, then repeaters, then mine / watched on top
  hits.clear();
  onMap = 0;
  struct Lbl {
    int idx, x, y;
    bool hi;
  };
  std::vector<Lbl> labels;
  int saveDx = dragDx, saveDy = dragDy;
  dragDx = dragDy = 0;
  for (int pass = 0; pass < 3; pass++) {
    for (size_t i = 0; i < M->nodes.size(); i++) {
      const Node &nd = M->nodes[i];
      if (!nd.hasLoc) continue;
      bool mine = M->isMine(nd.key), watched = !M->repeaterKey.empty() && nd.key == M->repeaterKey;
      bool rpt = nd.role == ROLE_REPEATER;
      int layer = (mine || watched) ? 2 : rpt ? 1 : 0;
      if (layer != pass) continue;
      float sx, sy;
      toScreen(nd.lat, nd.lon, sx, sy);
      if (sx < -20 || sx > W + 20 || sy < -20 || sy > H + 20) continue;
      int x = (int)std::lround(sx), y = (int)std::lround(sy);
      uint16_t col = c565(roleColor(nd.role));
      if (rpt) diamond(x, y, watched ? 6 : 5, col);
      else if (nd.role == ROLE_ROOM) square(x, y, 3, col);
      else fillCircle(x, y, 3.2f, col);
      if (mine || watched) ring(x, y, 8, 2, c565(T.ring));
      hits.push_back({(int)i, (int16_t)x, (int16_t)y});
      onMap++;
      if ((mine || watched || (rpt && vZ >= 11)) && labels.size() < 80) labels.push_back({(int)i, x, y, mine || watched});
    }
  }
  dragDx = saveDx;
  dragDy = saveDy;

  if (!labels.empty()) {
    lv_layer_t layer;
    lv_canvas_init_layer(canvas, &layer);
    for (auto &L : labels) {
      const Node &nd = M->nodes[L.idx];
      lv_point_t sz;
      std::string shown = st::displayName(nd.name.c_str(), nd.key.c_str());
      lv_text_get_size(&sz, shown.c_str(), &font12, 0, 0, 400, LV_TEXT_FLAG_NONE);
      lv_area_t a = {L.x + 9, L.y - 8, L.x + 9 + sz.x + 7, L.y + 7};
      lv_draw_rect_dsc_t rd;
      lv_draw_rect_dsc_init(&rd);
      rd.bg_color = lv_color_hex(C_BG);
      rd.bg_opa = 190;
      rd.radius = 3;
      lv_draw_rect(&layer, &rd, &a);
      lv_draw_label_dsc_t ld;
      lv_draw_label_dsc_init(&ld);
      ld.font = &font12;
      ld.color = lv_color_hex(L.hi ? T.labelHi : T.labelFg);
      ld.text = shown.c_str();
      ld.text_local = 1;  // the layer draws later: let LVGL keep its own copy
      lv_area_t ta = {a.x1 + 4, a.y1 + 1, a.x2, a.y2};
      lv_draw_label(&layer, &ld, &ta);
    }
    lv_canvas_finish_layer(canvas, &layer);
  }
  lv_obj_set_pos(canvas, 0, 0);
  dragDx = dragDy = 0;
  lv_obj_invalidate(canvas);
  lv_obj_invalidate(fx);
}

// ---------------------------------------------------------------- streaks
static void pointAt(const std::vector<lv_point_precise_t> &p, const std::vector<float> &cum, float d, float &x, float &y) {
  for (size_t i = 1; i < p.size(); i++)
    if (cum[i] >= d) {
      float seg = cum[i] - cum[i - 1];
      float f = seg > 0 ? (d - cum[i - 1]) / seg : 0;
      x = p[i - 1].x + (p[i].x - p[i - 1].x) * f;
      y = p[i - 1].y + (p[i].y - p[i - 1].y) * f;
      return;
    }
  x = p.back().x;
  y = p.back().y;
}
// LVGL 9.1's software line renderer divides by zero on (near) zero-length lines: skip those
// The software renderer works through the whole box around a slanted line, row by row, so a long slanted line
// costs its box's area, not its length: a 400-pixel diagonal is 80,000 pixels of work for 400 pixels of line.
// Drawn as short pieces end to end, the boxes shrink to a narrow band along the line. On a busy mesh (NashMesh,
// 3.1.41: about 30 routes on the map at once) one redraw of the map took a second; this is where it went.
static constexpr float SEG_PIECE = 24;
// simulator benchmark: the work a frame asks of the renderer (lines handed over, and the pixels in their boxes),
// and a switch back to how 3.1.41 drew, to compare
static long benchLines = 0, benchPixels = 0, benchDirty = 0;
static bool benchOldWay = false;
static uint32_t pfLines = 0;  // lines handed to the renderer, for the [draw] log line
// Is any of the line from a to b (w wide) inside what is being drawn right now? Asking the library to draw a
// line that isn't costs time too, and most pieces of most routes aren't.
static bool inClip(lv_layer_t *layer, lv_point_precise_t a, lv_point_precise_t b, int w) {
  const lv_area_t &c = layer->_clip_area;
  return std::fmax(a.x, b.x) + w >= c.x1 && std::fmin(a.x, b.x) - w <= c.x2 && std::fmax(a.y, b.y) + w >= c.y1 &&
         std::fmin(a.y, b.y) - w <= c.y2;
}
static void lineOut(lv_layer_t *layer, lv_draw_line_dsc_t &d) {
#ifndef SCOPETHING_DEVICE
  const lv_area_t &c = layer->_clip_area;
  float x0 = std::fmax(std::fmin(d.p1.x, d.p2.x) - d.width, (float)c.x1), x1 = std::fmin(std::fmax(d.p1.x, d.p2.x) + d.width, (float)c.x2);
  float y0 = std::fmax(std::fmin(d.p1.y, d.p2.y) - d.width, (float)c.y1), y1 = std::fmin(std::fmax(d.p1.y, d.p2.y) + d.width, (float)c.y2);
  benchLines++;
  if (x1 >= x0 && y1 >= y0) benchPixels += (long)((x1 - x0 + 1) * (y1 - y0 + 1));
#endif
  pfLines++;
  lv_draw_line(layer, &d);
}
static void seg(lv_layer_t *layer, lv_draw_line_dsc_t &d, lv_point_precise_t a, lv_point_precise_t b) {
  float dx = b.x - a.x, dy = b.y - a.y;
  if (std::fabs(dx) < 1.0f && std::fabs(dy) < 1.0f) return;
  if (benchOldWay) {
    d.p1 = a;
    d.p2 = b;
    lineOut(layer, d);
    return;
  }
  if (!inClip(layer, a, b, d.width)) return;
  float len = std::hypot(dx, dy);
  // level and upright lines are already cheap (their box is the line), and so are short ones
  if (len <= SEG_PIECE * 1.5f || std::fabs(dx) < 2.0f || std::fabs(dy) < 2.0f) {
    d.p1 = a;
    d.p2 = b;
    lineOut(layer, d);
    return;
  }
  int n = (int)std::ceil(len / SEG_PIECE);
  int rs = d.round_start, re = d.round_end;
  lv_point_precise_t p = a;
  for (int i = 1; i <= n; i++) {
    // joints on whole pixels: the renderer rounds the ends anyway, and this way two pieces meet exactly
    lv_point_precise_t q = i == n ? b : lv_point_precise_t{std::round(a.x + dx * i / n), std::round(a.y + dy * i / n)};
    d.round_start = i == 1 ? rs : 0;  // inner joints flat: round ends would overlap and show as dots on a see-through line
    d.round_end = i == n ? re : 0;
    d.p1 = p;
    d.p2 = q;
    if ((std::fabs(p.x - q.x) >= 1.0f || std::fabs(p.y - q.y) >= 1.0f) && inClip(layer, p, q, d.width)) lineOut(layer, d);
    p = q;
  }
  d.round_start = rs;
  d.round_end = re;
}
// Where a point of a route is on the screen. The panel's processor does single-precision sums in hardware and
// everything in double precision in software, and turning a latitude into a place on the map takes a power, a
// sine and a logarithm in double precision. That was done for every point of every route for every strip of
// every frame: the log of 3.1.44 shows the routes still taking a third of the panel's time with the lines
// themselves already cheap. So: each point's place on the world map is worked out once, when the route is
// made, and its place on the screen once for each view of the map (viewGen changes when the map is moved,
// zoomed or dragged).
static uint32_t viewGen = 1;
static void viewCheck(const lv_area_t &co) {
  static double kx = 0, ky = 0;
  static int kz = -1, kdx = 0, kdy = 0, kox = 0, koy = 0;
  if (kx == cwx && ky == cwy && kz == vZ && kdx == dragDx && kdy == dragDy && kox == co.x1 && koy == co.y1) return;
  kx = cwx, ky = cwy, kz = vZ, kdx = dragDx, kdy = dragDy, kox = co.x1, koy = co.y1;
  viewGen++;
}
static inline void placeOnScreen(double mx, double my, const lv_area_t &co, float &sx, float &sy) {
  double s = std::ldexp((double)TILE, vZ);
  sx = (float)(mx * s - cwx + W / 2.0 + dragDx) + co.x1;
  sy = (float)(my * s - cwy + H / 2.0 + dragDy) + co.y1;
}
static void ensureScr(Anim &a, const lv_area_t &co) {
  if (a.mx.size() != a.pts.size()) {
    a.mx.resize(a.pts.size());
    a.my.resize(a.pts.size());
    for (size_t i = 0; i < a.pts.size(); i++) {
      worldXY(a.pts[i].lat, a.pts[i].lon, 0, a.mx[i], a.my[i]);
      a.mx[i] /= TILE;
      a.my[i] /= TILE;
    }
    a.scrGen = 0;
  }
  if (a.scrGen == viewGen) return;
  a.scrGen = viewGen;
  a.scr.resize(a.pts.size());
  a.cum.assign(1, 0.f);
  for (size_t i = 0; i < a.pts.size(); i++) {
    float x, y;
    placeOnScreen(a.mx[i], a.my[i], co, x, y);
    a.scr[i] = {x, y};
  }
  for (size_t k = 1; k < a.scr.size(); k++) a.cum.push_back(a.cum[k - 1] + std::hypot(a.scr[k].x - a.scr[k - 1].x, a.scr[k].y - a.scr[k - 1].y));
}
static void ensureScr(Pulse &p, const lv_area_t &co) {
  if (p.mx < 0) {
    worldXY(p.ll.lat, p.ll.lon, 0, p.mx, p.my);
    p.mx /= TILE;
    p.my /= TILE;
    p.scrGen = 0;
  }
  if (p.scrGen == viewGen) return;
  p.scrGen = viewGen;
  placeOnScreen(p.mx, p.my, co, p.sx, p.sy);
}
// Routes are not drawn under the traffic panel (3.1.45). The panel lets hardly anything through, but every
// route that passed under it made the panel be drawn again, text and all: 2 to 2.5 seconds of every 30.
static lv_area_t noDraw;
static bool noDrawOn = false, fastOk = false;
static inline bool hiddenUnderPanel(int x, int y) { return noDrawOn && x >= noDraw.x1 && x <= noDraw.x2 && y >= noDraw.y1 && y <= noDraw.y2; }

// The panel's log (3.1.43, NashMesh) put a number on the library's line drawing: about 0.6 ms for every line
// handed over, however short, and 6,000 to 15,000 of them every half minute: a third of the panel's time went
// into the routes, at four to six frames a second. Setting a line up costs the library more than drawing it.
// So the routes are drawn here, straight into the strip of the picture that is being made: walk along the line
// and blend the few pixels across it. Everything under the routes (the map) is already in the strip by now,
// and what lies over them (the traffic panel, the buttons) is drawn after, so the order stays right.
// Lines get square ends instead of round ones; at these widths that can't be seen, and the head has its dot.
static bool fastLine(lv_layer_t *layer, float x0, float y0, float x1, float y1, float width, uint32_t color, int opa) {
  lv_draw_buf_t *db = layer->draw_buf;
  if (benchOldWay || !db || !db->data || layer->color_format != LV_COLOR_FORMAT_RGB565) return false;
  const lv_area_t &ba = layer->buf_area, &ca = layer->_clip_area;
  int cx1 = std::max(ba.x1, ca.x1), cy1 = std::max(ba.y1, ca.y1), cx2 = std::min(ba.x2, ca.x2), cy2 = std::min(ba.y2, ca.y2);
  if (cx2 < cx1 || cy2 < cy1) return true;
  if (cx2 - ba.x1 >= (int)db->header.w || cy2 - ba.y1 >= (int)db->header.h) return false;  // not the buffer we think it is
  float dx = x1 - x0, dy = y1 - y0;
  if (std::fabs(dx) < 0.5f && std::fabs(dy) < 0.5f) return true;
  const float hw = width * 0.5f;
  const uint32_t fr = (color >> 19) & 31, fg = (color >> 10) & 63, fb = (color >> 3) & 31;
  const uint32_t stride = db->header.stride;
  uint8_t *base = db->data;
  auto blend = [&](int x, int y, float cov) {
    uint32_t a = (uint32_t)(opa * (cov >= 1 ? 1.f : cov));
    if (a < 4 || hiddenUnderPanel(x, y)) return;
    uint16_t *px = (uint16_t *)(base + (size_t)(y - ba.y1) * stride) + (x - ba.x1);
    uint32_t bg = *px, br = bg >> 11, bgn = (bg >> 5) & 63, bb = bg & 31;
    br += ((int32_t)(fr - br) * (int32_t)a) / 256;
    bgn += ((int32_t)(fg - bgn) * (int32_t)a) / 256;
    bb += ((int32_t)(fb - bb) * (int32_t)a) / 256;
    *px = (uint16_t)((br << 11) | (bgn << 5) | bb);
  };
  pfLines++;
  fastOk = true;
  if (std::fabs(dx) >= std::fabs(dy)) {  // flatter than steep: go along x, a few pixels up and down at each step
    if (dx < 0) {
      std::swap(x0, x1);
      std::swap(y0, y1);
      dx = -dx;
      dy = -dy;
    }
    float m = dy / dx, cs = 1.f / std::sqrt(1 + m * m), reach = hw / cs + 1;
    float xa = std::fmax(x0, (float)cx1), xb = std::fmin(x1, (float)cx2);
    if (std::fabs(m) > 1e-4f) {  // only the stretch of it that passes through this strip
      float u = x0 + (cy1 - reach - y0) / m, v = x0 + (cy2 + reach - y0) / m;
      xa = std::fmax(xa, std::fmin(u, v));
      xb = std::fmin(xb, std::fmax(u, v));
    } else if (y0 < cy1 - reach || y0 > cy2 + reach) {
      return true;
    }
    for (int x = (int)std::ceil(xa); x <= (int)std::floor(xb); x++) {
      float yc = y0 + m * (x - x0);
      int ya = std::max((int)std::floor(yc - reach), cy1), yb = std::min((int)std::ceil(yc + reach), cy2);
      for (int y = ya; y <= yb; y++) {
        float cov = hw + 0.5f - std::fabs(y - yc) * cs;
        if (cov > 0) blend(x, y, cov);
      }
    }
  } else {  // steeper: go along y
    if (dy < 0) {
      std::swap(x0, x1);
      std::swap(y0, y1);
      dx = -dx;
      dy = -dy;
    }
    float m = dx / dy, cs = 1.f / std::sqrt(1 + m * m), reach = hw / cs + 1;
    float ya = std::fmax(y0, (float)cy1), yb = std::fmin(y1, (float)cy2);
    if (std::fabs(m) > 1e-4f) {
      float u = y0 + (cx1 - reach - x0) / m, v = y0 + (cx2 + reach - x0) / m;
      ya = std::fmax(ya, std::fmin(u, v));
      yb = std::fmin(yb, std::fmax(u, v));
    } else if (x0 < cx1 - reach || x0 > cx2 + reach) {
      return true;
    }
    for (int y = (int)std::ceil(ya); y <= (int)std::floor(yb); y++) {
      float xc = x0 + m * (y - y0);
      int xa = std::max((int)std::floor(xc - reach), cx1), xb = std::min((int)std::ceil(xc + reach), cx2);
      for (int x = xa; x <= xb; x++) {
        float cov = hw + 0.5f - std::fabs(x - xc) * cs;
        if (cov > 0) blend(x, y, cov);
      }
    }
  }
  return true;
}
// A filled dot (ringW <= 0) or a ring ringW wide with radius r, the same quick way. The library's circles and
// arcs are worked out with masks over their whole box, like its lines.
static bool fastDisc(lv_layer_t *layer, float cx, float cy, float r, float ringW, uint32_t color, int opa) {
  lv_draw_buf_t *db = layer->draw_buf;
  if (benchOldWay || !db || !db->data || layer->color_format != LV_COLOR_FORMAT_RGB565) return false;
  const lv_area_t &ba = layer->buf_area, &ca = layer->_clip_area;
  int cx1 = std::max(ba.x1, ca.x1), cy1 = std::max(ba.y1, ca.y1), cx2 = std::min(ba.x2, ca.x2), cy2 = std::min(ba.y2, ca.y2);
  if (cx2 < cx1 || cy2 < cy1) return true;
  if (cx2 - ba.x1 >= (int)db->header.w || cy2 - ba.y1 >= (int)db->header.h) return false;
  float ext = r + (ringW > 0 ? ringW * 0.5f : 0) + 1;
  int x0 = std::max((int)std::floor(cx - ext), cx1), x1 = std::min((int)std::ceil(cx + ext), cx2);
  int y0 = std::max((int)std::floor(cy - ext), cy1), y1 = std::min((int)std::ceil(cy + ext), cy2);
  const uint32_t fr = (color >> 19) & 31, fg = (color >> 10) & 63, fb = (color >> 3) & 31;
  for (int y = y0; y <= y1; y++) {
    uint16_t *row = (uint16_t *)(db->data + (size_t)(y - ba.y1) * db->header.stride);
    for (int x = x0; x <= x1; x++) {
      float d = std::hypot(x - cx, y - cy);
      float cov = ringW > 0 ? ringW * 0.5f + 0.5f - std::fabs(d - r) : r + 0.5f - d;
      if (cov <= 0 || hiddenUnderPanel(x, y)) continue;
      uint32_t a = (uint32_t)(opa * (cov >= 1 ? 1.f : cov));
      if (a < 4) continue;
      uint32_t bg = row[x - ba.x1], br = bg >> 11, bgn = (bg >> 5) & 63, bb = bg & 31;
      br += ((int32_t)(fr - br) * (int32_t)a) / 256;
      bgn += ((int32_t)(fg - bgn) * (int32_t)a) / 256;
      bb += ((int32_t)(fb - bb) * (int32_t)a) / 256;
      row[x - ba.x1] = (uint16_t)((br << 11) | (bgn << 5) | bb);
    }
  }
  return true;
}
static void strokeRange(lv_layer_t *layer, const std::vector<lv_point_precise_t> &p, const std::vector<float> &cum, float a,
                        float b, uint32_t color, int width, lv_opa_t opa) {
  if (b <= a || opa < 4) return;
  {  // the quick way; if this isn't the kind of picture it knows, the library draws the line as before
    float x, y;
    pointAt(p, cum, a, x, y);
    lv_point_precise_t prev = {x, y};
    bool ok = true;
    auto piece = [&](lv_point_precise_t q) {
      if (ok && inClip(layer, prev, q, width + 2)) ok = fastLine(layer, prev.x, prev.y, q.x, q.y, (float)width, color, opa);
      prev = q;
    };
    for (size_t i = 1; i < p.size() && ok; i++)
      if (cum[i] > a && cum[i] < b) piece(p[i]);
    pointAt(p, cum, b, x, y);
    if (ok) piece({x, y});
    if (ok) return;
  }
  lv_draw_line_dsc_t d;
  lv_draw_line_dsc_init(&d);
  d.color = lv_color_hex(color);
  d.width = width;
  d.opa = opa;
  d.round_start = 1;
  d.round_end = 1;
  float x, y;
  pointAt(p, cum, a, x, y);
  lv_point_precise_t prev = {x, y};
  for (size_t i = 1; i < p.size(); i++) {
    if (cum[i] > a && cum[i] < b) {
      seg(layer, d, prev, p[i]);
      prev = p[i];
    }
  }
  pointAt(p, cum, b, x, y);
  seg(layer, d, prev, {x, y});
}

static void screenPts(const std::vector<LatLon> &ll, int ox, int oy, std::vector<lv_point_precise_t> &out, std::vector<float> &cum) {
  out.clear();
  cum.clear();
  cum.push_back(0);
  for (auto &l : ll) {
    float x, y;
    toScreen(l.lat, l.lon, x, y);
    out.push_back({x + ox, y + oy});
  }
  for (size_t k = 1; k < out.size(); k++)
    cum.push_back(cum[k - 1] + std::hypot(out[k].x - out[k - 1].x, out[k].y - out[k - 1].y));
}

// the pinned route: a thick line (or a star from the first stop), a ringed dot and a name tag per stop
static void drawPin(lv_layer_t *layer, const lv_area_t &co) {
  std::vector<lv_point_precise_t> at;
  std::vector<const PathStop *> known;
  for (auto &st : pinStops)
    if (st.hasLoc) {
      float x, y;
      toScreen(st.lat, st.lon, x, y);
      at.push_back({x + co.x1, y + co.y1});
      known.push_back(&st);
    }
  if (known.empty()) return;
  static constexpr uint32_t PIN = 0xFFB547;
  lv_draw_line_dsc_t d;
  lv_draw_line_dsc_init(&d);
  d.color = lv_color_hex(PIN);
  d.width = 4;
  d.opa = 235;
  d.round_start = 1;
  d.round_end = 1;
  for (size_t i = 1; i < at.size(); i++) seg(layer, d, pinStar ? at[0] : at[i - 1], at[i]);
  for (size_t i = 0; i < at.size(); i++) {
    bool end = known[i] == &pinStops.front() || (!pinStar && known[i] == &pinStops.back());  // sender / you
    lv_draw_rect_dsc_t rd;
    lv_draw_rect_dsc_init(&rd);
    rd.bg_color = lv_color_hex(end ? C_ACC : PIN);
    rd.bg_opa = LV_OPA_COVER;
    rd.radius = LV_RADIUS_CIRCLE;
    rd.border_width = 2;
    rd.border_color = T.dark ? lv_color_hex(0x0A0E13) : lv_color_white();
    int r = end ? 7 : 6;
    lv_area_t ar = {(int32_t)at[i].x - r, (int32_t)at[i].y - r, (int32_t)at[i].x + r, (int32_t)at[i].y + r};
    lv_draw_rect(layer, &rd, &ar);
    const char *txt = known[i]->label.c_str();
    if (!*txt) continue;
    lv_point_t sz;
    lv_text_get_size(&sz, txt, &font12, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
    lv_area_t ta = {(int32_t)at[i].x + 10, (int32_t)at[i].y - 8, (int32_t)at[i].x + 10 + sz.x + 8, (int32_t)at[i].y + 8};
    lv_draw_rect_dsc_t bd;
    lv_draw_rect_dsc_init(&bd);
    bd.bg_color = lv_color_hex(C_BG);
    bd.bg_opa = 215;
    bd.radius = 4;
    lv_draw_rect(layer, &bd, &ta);
    lv_draw_label_dsc_t ld;
    lv_draw_label_dsc_init(&ld);
    ld.font = &font12;
    ld.color = lv_color_hex(C_TEXT);
    ld.text = txt;
    lv_area_t la = {ta.x1 + 4, ta.y1 + 1, ta.x2, ta.y2};
    lv_draw_label(layer, &ld, &la);
  }
}

// ---------------------------------------------------------------- where the drawing time goes (3.1.43)
// 3.1.42 drew the routes with a fifth of the work and the panel was no faster: the time is somewhere else.
// So measure it on the panel: the time between "begin drawing" and "done drawing" of the three things on the
// map (the map picture, the routes, the traffic panel), added up and handed to the [draw] log line.
#ifdef SCOPETHING_DEVICE
static inline uint32_t usNow() { return (uint32_t)esp_timer_get_time(); }
#else
static inline uint32_t usNow() {
  return (uint32_t)std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
#endif
enum { PF_MAP, PF_ROUTES, PF_PANEL, PF_COUNT };
static uint32_t pfUs[PF_COUNT], pfCalls[PF_COUNT], pfT0[PF_COUNT], pfFrames, pfDirtyPx, pfLeanFrames;
static int pfRoutesMax;
// "Done drawing" can come without a "begin": when only a small piece of a thing is drawn again and something
// inside it covers that piece, the library starts with the inner thing and only tells the outer one "done".
// In 3.1.46, once the traffic panel was drawn in small pieces, that made its time come out as 20 seconds of
// every 30: each stray "done" was counted from a "begin" long before.
static bool pfOpen[3];
static void pfBegin(lv_event_t *e) {
  int k = (int)(intptr_t)lv_event_get_user_data(e);
  pfT0[k] = usNow();
  pfOpen[k] = true;
}
static void pfEnd(lv_event_t *e) {
  int k = (int)(intptr_t)lv_event_get_user_data(e);
  if (!pfOpen[k]) return;
  pfOpen[k] = false;
  pfUs[k] += usNow() - pfT0[k];
  pfCalls[k]++;
}
static void pfWatch(lv_obj_t *o, int k) {
  lv_obj_add_event_cb(o, pfBegin, LV_EVENT_DRAW_MAIN_BEGIN, (void *)(intptr_t)k);
  lv_obj_add_event_cb(o, pfEnd, LV_EVENT_DRAW_POST_END, (void *)(intptr_t)k);
}
void mapPerfTake(MapPerf &o) {
  o.mapMs = pfUs[PF_MAP] / 1000;
  o.routesMs = pfUs[PF_ROUTES] / 1000;
  o.panelMs = pfUs[PF_PANEL] / 1000;
  o.mapDraws = pfCalls[PF_MAP];
  o.routeDraws = pfCalls[PF_ROUTES];
  o.panelDraws = pfCalls[PF_PANEL];
  o.lines = pfLines;
  o.frames = pfFrames;
  o.leanFrames = pfLeanFrames;
  o.routesMax = pfRoutesMax;
  o.dirtyKpx = pfDirtyPx / 1000;
  memset(pfUs, 0, sizeof pfUs);
  memset(pfCalls, 0, sizeof pfCalls);
  pfLines = pfFrames = pfDirtyPx = pfLeanFrames = 0;
  pfRoutesMax = 0;
}

// A route on the map: a faint line from its start to a bright head that travels along it (with a short glow
// behind), then the line fades out. Until 3.1.41 the whole box around every route was drawn again 30 times a
// second, although while the head travels only the piece around it changes, and the fade is far too slow to
// need 30 steps a second. On a busy mesh (about 30 routes at once) that was the whole map, every frame.
// Now: while travelling, only the stretch the head and its glow moved over; the fade in FADE_STEPS steps, the
// whole line drawn again only when the step changes. The line's see-through value comes from the step, so a
// piece that is drawn again because another route crosses it comes out exactly as it was.
// When frames still come slowly (a very busy mesh), draw less: only the newest LEAN_LINES routes keep their
// faint line and the wide glow behind each head is left out; heads and their bright tails still show every
// packet. Measured on the panel itself (the time between two frames), so it only happens where it is needed.
// It ends when the map has been quiet enough for a while that it makes no difference.
static constexpr int LEAN_LINES = 10;
static bool lean = false;
static constexpr int FADE_STEPS = 8;
static constexpr float GLOW_LEN = 70;
static int fadeStep(const Anim &a, uint32_t now, float *progOut = nullptr) {
  float prog = (float)(now - a.t0) / a.dur;
  if (progOut) *progOut = prog;
  float fade = prog <= 1 ? 1 : 1 - (prog - 1) * a.dur / 1600.f;
  return fade <= 0 ? 0 : (int)std::ceil(fade * FADE_STEPS);
}
static float headAt(float prog, float L) {
  // ease in and out (smoothstep): the packet gathers speed, then settles into where it was heard,
  // instead of moving at one mechanical speed. Costs nothing to draw.
  float lin = std::fmin(1.f, std::fmax(0.f, prog));
  return lin * lin * (3 - 2 * lin) * L;
}

static void fxDraw(lv_event_t *e) {
  lv_layer_t *layer = lv_event_get_layer(e);
  lv_area_t co;
  lv_obj_get_coords(fx, &co);
  viewCheck(co);
  if (!pinStops.empty()) drawPin(layer, co);
  for (auto &a : anims) {
    ensureScr(a, co);
    const auto &pts = a.scr;
    const auto &cum = a.cum;
    if (pts.empty()) continue;
    float L = cum.back();
    float prog;
    int step = fadeStep(a, fxNow, &prog);
    if (step <= 0) continue;
    float fade = (float)step / FADE_STEPS;
    if (benchOldWay) fade = prog <= 1 ? 1 : std::fmax(0.01f, 1 - (prog - 1) * a.dur / 1600.f);
    float head = headAt(prog, L);
    if (a.hasLine || benchOldWay) strokeRange(layer, pts, cum, 0, head, a.color, a.mine ? 3 : 2, (lv_opa_t)((T.dark ? 0.30f : 0.50f) * fade * 255));
    if (prog <= 1.15f) {
      float tail = std::fmax(0.f, head - GLOW_LEN);
      if (!lean) strokeRange(layer, pts, cum, tail, head, a.color, 9, T.dark ? 56 : 80);
      strokeRange(layer, pts, cum, tail, head, a.color, 3, 255);
      float hx, hy;
      pointAt(pts, cum, head, hx, hy);
      if (!fastDisc(layer, hx, hy, 3, 0, T.dark ? 0xFFFFFF : 0x10161D, 242)) {
        lv_draw_rect_dsc_t rd;
        lv_draw_rect_dsc_init(&rd);
        rd.bg_color = T.dark ? lv_color_white() : lv_color_hex(0x10161D);
        rd.bg_opa = 242;
        rd.radius = LV_RADIUS_CIRCLE;
        lv_area_t ar = {(int32_t)hx - 3, (int32_t)hy - 3, (int32_t)hx + 3, (int32_t)hy + 3};
        lv_draw_rect(layer, &rd, &ar);
      }
    }
  }
  for (auto &p : pulses) {
    float age = (float)(fxNow - p.t0) / (p.small ? 700 : 1100);
    if (age >= 1 || age < 0) continue;
    ensureScr(p, co);
    float radius = (p.small ? 4 : 5) + age * (p.small ? 10 : 20);
    int opa = (int)((1 - age) * 0.9f * 255);
    if (fastDisc(layer, p.sx, p.sy, radius - 1, 2, p.color, opa)) continue;
    lv_draw_arc_dsc_t ad;
    lv_draw_arc_dsc_init(&ad);
    ad.color = lv_color_hex(p.color);
    ad.width = 2;
    ad.opa = (lv_opa_t)opa;
    ad.start_angle = 0;
    ad.end_angle = 360;
    ad.center = {(int32_t)p.sx, (int32_t)p.sy};
    ad.radius = (uint16_t)radius;
    lv_draw_arc(layer, &ad);
  }
}

static bool boxOf(const std::vector<LatLon> &ll, int pad, lv_area_t &out) {
  lv_area_t co;
  lv_obj_get_coords(fx, &co);
  float x0 = 1e9, y0 = 1e9, x1 = -1e9, y1 = -1e9;
  for (auto &l : ll) {
    float x, y;
    toScreen(l.lat, l.lon, x, y);
    x0 = std::fmin(x0, x);
    y0 = std::fmin(y0, y);
    x1 = std::fmax(x1, x);
    y1 = std::fmax(y1, y);
  }
  out = {(int32_t)x0 - pad + co.x1, (int32_t)y0 - pad + co.y1, (int32_t)x1 + pad + co.x1, (int32_t)y1 + pad + co.y1};
  out.x1 = std::max(out.x1, co.x1);
  out.y1 = std::max(out.y1, co.y1);
  out.x2 = std::min(out.x2, co.x2);
  out.y2 = std::min(out.y2, co.y2);
  return out.x2 >= out.x1 && out.y2 >= out.y1;
}

static uint32_t fxSkew = 0;  // simulator benchmark: runs the animation clock ahead
// What a frame has to draw again, as a few boxes. Every box handed to the graphics library is drawn on its own
// (and each time every route is looked at), and it only keeps 32 of them before it gives up and draws the
// whole screen. So boxes that touch or lie close are joined, and at most DIRTY_MAX are left.
static constexpr int DIRTY_MAX = 6;
static std::vector<lv_area_t> dirty;
static long areaOf(const lv_area_t &r) { return (long)(r.x2 - r.x1 + 1) * (r.y2 - r.y1 + 1); }
static lv_area_t joined(const lv_area_t &a, const lv_area_t &b) {
  return {std::min(a.x1, b.x1), std::min(a.y1, b.y1), std::max(a.x2, b.x2), std::max(a.y2, b.y2)};
}
static void dirtyAdd(const lv_area_t &r) {
  for (auto &d : dirty) {
    lv_area_t u = joined(d, r);
    if (areaOf(u) <= areaOf(d) + areaOf(r) + 1500) {  // they overlap or nearly touch: one box costs no more than two
      d = u;
      return;
    }
  }
  dirty.push_back(r);
  while ((int)dirty.size() > DIRTY_MAX) {  // too many: join the two that waste the least
    size_t bi = 0, bj = 1;
    long best = -1;
    for (size_t x = 0; x < dirty.size(); x++)
      for (size_t y = x + 1; y < dirty.size(); y++) {
        long waste = areaOf(joined(dirty[x], dirty[y])) - areaOf(dirty[x]) - areaOf(dirty[y]);
        if (best < 0 || waste < best) best = waste, bi = x, bj = y;
      }
    dirty[bi] = joined(dirty[bi], dirty[bj]);
    dirty.erase(dirty.begin() + bj);
  }
}
static void fxTimer(lv_timer_t *) {
  if (!visible) return;
  fxNow = lv_tick_get() + fxSkew;
  static uint32_t lastFrame = 0, quietSince = 0;
  static int slowFrames = 0;
  uint32_t gap = lastFrame ? fxNow - lastFrame : 0;
  lastFrame = fxNow;
  if (anims.empty() && pulses.empty()) {
    slowFrames = 0;
    return;
  }
  // this timer is due every 33 ms; when drawing can't keep up, the gaps grow
  slowFrames = gap > 160 && gap < 5000 ? slowFrames + 1 : 0;
  bool was = lean;
  if (!lean && slowFrames >= 4) {
    lean = true;
    quietSince = 0;
  } else if (lean) {
    if ((int)anims.size() > LEAN_LINES) quietSince = 0;
    else if (!quietSince) quietSince = fxNow ? fxNow : 1;
    else if (fxNow - quietSince > 8000) lean = false;
  }
  if (lean != was) lv_obj_invalidate(fx);  // glows go or come back everywhere
  dirty.clear();
  lv_area_t co;
  lv_obj_get_coords(fx, &co);
  viewCheck(co);
  // routes stay out from under the traffic panel, but only once the quick drawing is known to work here
  {
    bool on = fastOk && feedPanel && !lv_obj_has_flag(feedPanel, LV_OBJ_FLAG_HIDDEN);
    lv_area_t box = noDraw;
    if (on) lv_obj_get_coords(feedPanel, &box);
    bool changed = on != noDrawOn || (on && (box.x1 != noDraw.x1 || box.y1 != noDraw.y1 || box.x2 != noDraw.x2 || box.y2 != noDraw.y2));
    noDrawOn = on;
    noDraw = box;
    if (changed) lv_obj_invalidate(fx);  // the panel was folded, unfolded or moved: routes there show or go
  }
  static const std::vector<lv_point_precise_t> noPts;
  static const std::vector<float> noCum;
  const std::vector<lv_point_precise_t> *ptsP = &noPts;
  const std::vector<float> *cumP = &noCum;
  // the box around a set of screen points, kept inside the map
  auto boxAround = [&](const std::vector<lv_point_precise_t> &q, int pad, lv_area_t &out) {
    float x0 = 1e9, y0 = 1e9, x1 = -1e9, y1 = -1e9;
    for (auto &v : q) {
      x0 = std::fmin(x0, v.x);
      y0 = std::fmin(y0, v.y);
      x1 = std::fmax(x1, v.x);
      y1 = std::fmax(y1, v.y);
    }
    out = {std::max((int32_t)x0 - pad, co.x1), std::max((int32_t)y0 - pad, co.y1), std::min((int32_t)x1 + pad, co.x2), std::min((int32_t)y1 + pad, co.y2)};
    return !q.empty() && out.x2 >= out.x1 && out.y2 >= out.y1;
  };
  // the box around the route between two distances along it, with room for the glow and the head's dot
  auto invalidateRange = [&](float d0, float d1) {
    float x, y, x0 = 1e9, y0 = 1e9, x1 = -1e9, y1 = -1e9;
    auto take = [&](float px, float py) {
      x0 = std::fmin(x0, px);
      y0 = std::fmin(y0, py);
      x1 = std::fmax(x1, px);
      y1 = std::fmax(y1, py);
    };
    pointAt(*ptsP, *cumP, d0, x, y);
    take(x, y);
    pointAt(*ptsP, *cumP, d1, x, y);
    take(x, y);
    for (size_t k = 0; k < ptsP->size(); k++)
      if ((*cumP)[k] > d0 && (*cumP)[k] < d1) take((*ptsP)[k].x, (*ptsP)[k].y);
    lv_area_t r = {(int32_t)x0 - 12, (int32_t)y0 - 12, (int32_t)x1 + 12, (int32_t)y1 + 12};
    r.x1 = std::max(r.x1, co.x1);
    r.y1 = std::max(r.y1, co.y1);
    r.x2 = std::min(r.x2, co.x2);
    r.y2 = std::min(r.y2, co.y2);
    if (r.x2 >= r.x1 && r.y2 >= r.y1) dirtyAdd(r);
  };
  for (size_t i = 0; i < anims.size();) {
    Anim &a = anims[i];
    float prog;
    int step = fadeStep(a, fxNow, &prog);
    if (step <= 0) {  // faded out: wipe it off the map
      if (a.hasBox) dirtyAdd(a.box);
      anims.erase(anims.begin() + i);
      continue;
    }
    if (prog >= 1 && !a.pulsed) {
      a.pulsed = true;
      if (pulses.size() < MAX_PULSES) pulses.push_back({a.pts.back(), a.color, fxNow, false, {}, false});
    }
    bool line = !lean || i + LEAN_LINES >= anims.size();
    if (line != a.hasLine) {  // its faint line goes (or comes back): draw its box again
      a.hasLine = line;
      if (a.hasBox) dirtyAdd(a.box);
    }
    if (benchOldWay && a.hasBox) lv_obj_invalidate_area(fx, &a.box);  // 3.1.41: the whole box, every frame
    ensureScr(a, co);
    a.hasBox = boxAround(a.scr, 12, a.box);
    if (benchOldWay) {
      if (a.hasBox) lv_obj_invalidate_area(fx, &a.box);
      i++;
      continue;
    }
    ptsP = &a.scr;
    cumP = &a.cum;
    float L = a.cum.empty() ? 0 : a.cum.back(), head = headAt(prog, L);
    if (prog <= 1.15f) {  // travelling: the head, its glow, and the new piece of line behind it
      float from = a.lastHead < 0 ? 0 : std::fmin(a.lastHead, head);
      invalidateRange(std::fmax(0.f, from - GLOW_LEN - 4), std::fmin(L, std::fmax(a.lastHead, head) + 4));
      a.lastHead = head;
    } else if (!a.glowGone) {  // arrived: take the glow and the head away
      a.glowGone = true;
      invalidateRange(std::fmax(0.f, L - GLOW_LEN - 4), L);
    }
    if (step != a.lastStep) {  // one step fainter: the whole line (the first time: nothing is drawn yet anyway)
      if (a.lastStep >= 0 && a.hasBox) dirtyAdd(a.box);
      a.lastStep = step;
    }
    i++;
  }
  for (size_t i = 0; i < pulses.size();) {
    Pulse &p = pulses[i];
    if (p.hasBox) dirtyAdd(p.box);
    float age = (float)(fxNow - p.t0) / (p.small ? 700 : 1100);
    if (age >= 1) {
      pulses.erase(pulses.begin() + i);
      continue;
    }
    ensureScr(p, co);
    p.hasBox = boxAround({{p.sx, p.sy}}, 30, p.box);
    if (p.hasBox) dirtyAdd(p.box);
    i++;
  }
  pfFrames++;
  if (lean) pfLeanFrames++;
  pfRoutesMax = std::max(pfRoutesMax, (int)anims.size());
  auto ask = [&](const lv_area_t &d) {
    if (d.x2 < d.x1 || d.y2 < d.y1) return;
    benchDirty += areaOf(d);
    pfDirtyPx += (uint32_t)areaOf(d);
    lv_obj_invalidate_area(fx, &d);
  };
  for (auto &d : dirty) {
    const lv_area_t &n = noDraw;
    if (!noDrawOn || d.x2 < n.x1 || d.x1 > n.x2 || d.y2 < n.y1 || d.y1 > n.y2) {
      ask(d);
      continue;
    }
    // what is left of the box around the traffic panel: above, below, left and right of it
    ask({d.x1, d.y1, d.x2, std::min(d.y2, n.y1 - 1)});
    ask({d.x1, std::max(d.y1, n.y2 + 1), d.x2, d.y2});
    ask({d.x1, std::max(d.y1, n.y1), std::min(d.x2, n.x1 - 1), std::min(d.y2, n.y2)});
    ask({std::max(d.x1, n.x2 + 1), std::max(d.y1, n.y1), d.x2, std::min(d.y2, n.y2)});
  }
}

// Simulator: n routes of several long slanted hops drawn at once, the way a busy mesh fills the map, and the
// time one redraw of the map takes (the middle of `frames` redraws, in microseconds).
long mapBenchForTest(int n, int frames, bool keep, bool oldWay, long *lines, long *pixels) {
  benchOldWay = oldWay;
  benchLines = benchPixels = benchDirty = 0;
  anims.clear();
  pulses.clear();
  lv_refr_now(nullptr);
  fxSkew = 0;
  uint32_t now = lv_tick_get();
  uint32_t seed = 12345;
  auto rnd = [&](int lo, int hi) {
    seed = seed * 1664525u + 1013904223u;
    return lo + (int)((seed >> 8) % (uint32_t)(hi - lo + 1));
  };
  auto add = [&](uint32_t t0) {
    std::vector<LatLon> pts;
    int hops = rnd(2, 5);
    for (int h = 0; h <= hops; h++) {
      double lat, lon;
      unproject(cwx - W / 2.0 + rnd(20, W - 20), cwy - H / 2.0 + rnd(20, H - 20), vZ, lat, lon);
      pts.push_back({lat, lon});
    }
    Anim a{};
    a.pts = pts;
    a.color = gcol((st::Group)(rnd(0, 4)));
    a.t0 = t0;
    a.dur = (uint32_t)std::min(4200, 650 + hops * 520);
    anims.push_back(a);
  };
  // n routes on the map at all times, as on a busy mesh: when one has faded away another sets off
  for (int i = 0; i < n; i++) add(now - (uint32_t)rnd(0, 3000));
  long total = 0;
  for (int f = 0; f < frames; f++) {
    fxSkew += 33;
    while ((int)anims.size() < n) add(now + fxSkew);
    auto t0 = std::chrono::steady_clock::now();
    fxTimer(nullptr);
    lv_refr_now(nullptr);
    total += (long)std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count();
  }
  if (!keep) {
    anims.clear();
    pulses.clear();
    fxSkew = 0;
  }
  lv_obj_invalidate(fx);
  benchOldWay = false;
  if (lines) *lines = frames > 0 ? benchLines / frames : 0;
  if (pixels) *pixels = frames > 0 ? benchPixels / frames : 0;
  return frames > 0 ? total / frames : 0;
}

void mapRoute(const Route &r) {
  if (paused || r.pts.empty()) return;
  uint32_t now = lv_tick_get();
  uint32_t col = gcol(r.group);
  if (r.pts.size() >= 2) {
    int segs = (int)r.pts.size() - 1;
    anims.push_back({r.pts, col, now, (uint32_t)std::min(4200, 650 + segs * 520), r.mine, false, {}, false});
    if (anims.size() > MAX_ANIMS) {
      if (anims.front().hasBox) lv_obj_invalidate_area(fx, &anims.front().box);
      anims.erase(anims.begin());
    }
  } else {
    pulses.push_back({r.pts[0], col, now, false, {}, false});
  }
  pulses.push_back({r.pts[0], col, now, true, {}, false});
  while (pulses.size() > MAX_PULSES) pulses.erase(pulses.begin());
}

// ---------------------------------------------------------------- node card
static void hideCard() {
  selKey.clear();
  lv_obj_add_flag(card, LV_OBJ_FLAG_HIDDEN);
}
void mapRefreshCard() {
  if (selKey.empty()) return;
  Node *n = M->findKey(selKey);
  if (!n) {
    hideCard();
    return;
  }
  std::string role = roleName(n->role);
  for (auto &c : role) c = (char)toupper(c);
  if (!M->repeaterKey.empty() && n->key == M->repeaterKey) role += "  |  WATCHED REPEATER";
  lv_label_set_text(cardRole, role.c_str());
  lv_label_set_text(cardName, st::displayName(n->name.c_str(), n->key.c_str()).c_str());
  char meta[160];
  snprintf(meta, sizeof meta, "%.12s...   %.4f, %.4f\nHeard %s", n->key.c_str(), n->lat, n->lon,
           n->last ? (ago(n->last) + " ago").c_str() : "-");
  lv_label_set_text(cardMeta, meta);
  bool mine = M->isMine(n->key);
  setBtnText(btnStar, mine ? LV_SYMBOL_OK " In My Nodes" : LV_SYMBOL_PLUS " My Nodes");
  setBtnColors(btnStar, mine ? T.starOnBg : C_BTN, C_STAR);
  const Watch *w = M->watchFor(n->key, n->name);
  setBtnText(btnWatch, w ? (w->src == 0 ? "@ Watching" : (w->src == 2 ? "@ Via My Node" : "@ Via settings")) : "@ Watch");
  setBtnColors(btnWatch, w ? T.atOnBg : C_BTN, C_AT);
}
void mapShowNode(const std::string &key) {
  Node *n = M->findKey(key);
  if (!n) return;
  selKey = key;
  if (n->hasLoc) mapSetView(n->lat, n->lon, std::max(vZ, 12));
  lv_obj_remove_flag(card, LV_OBJ_FLAG_HIDDEN);
  mapRefreshCard();
}
static void onStar(lv_event_t *) {
  Node *n = M->findKey(selKey);
  if (!n) return;
  M->setMyNode(n->key, n->name, !M->isMine(n->key));
  P->requestMyNodes();
  mapRefreshCard();
  mapMarkDirty();
}
static void onWatch(lv_event_t *) {
  Node *n = M->findKey(selKey);
  if (!n) return;
  const Watch *w = M->watchFor(n->key, n->name);
  if (w && w->src != 0) return;  // comes from My Nodes or the settings page
  M->setMention(n->key, n->name, !w);
  mapRefreshCard();
}

// ---------------------------------------------------------------- input
static void tapAt(int x, int y) {
  int best = -1, bd = 22 * 22;
  for (auto &h : hits) {
    int dx = h.x - x, dy = h.y - y, d = dx * dx + dy * dy;
    if (d < bd) {
      bd = d;
      best = h.idx;
    }
  }
  if (best >= 0 && best < (int)M->nodes.size()) {
    selKey = M->nodes[best].key;
    lv_obj_remove_flag(card, LV_OBJ_FLAG_HIDDEN);
    mapRefreshCard();
  } else hideCard();
}
static void fxInput(lv_event_t *e) {
  lv_event_code_t code = lv_event_get_code(e);
  lv_indev_t *in = lv_indev_active();
  if (!in) return;
  lv_point_t p;
  lv_indev_get_point(in, &p);
  lv_area_t co;
  lv_obj_get_coords(fx, &co);
  touched();
  if (code == LV_EVENT_PRESSED) {
    dragging = true;
    dragMoved = false;
    dragStart = p;
  } else if (code == LV_EVENT_PRESSING && dragging) {
    int dx = p.x - dragStart.x, dy = p.y - dragStart.y;
    if (!dragMoved && dx * dx + dy * dy > 100) dragMoved = true;
    if (dragMoved) {
      dragDx = dx;
      dragDy = dy;
      lv_obj_set_pos(canvas, dx, dy);
      lv_obj_invalidate(fx);
    }
  } else if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
    if (!dragging) return;
    dragging = false;
    if (dragMoved) {
      double lat, lon;
      unproject(cwx - dragDx, cwy - dragDy, vZ, lat, lon);
      vLat = lat;
      vLon = lon;
      bake();
    } else if (code == LV_EVENT_RELEASED) {
      tapAt(p.x - co.x1, p.y - co.y1);
    }
  }
}

int mapZoomNow() { return vZ; }
void mapSetView(double lat, double lon, int z) {
  vLat = std::fmax(-84, std::fmin(84, lat));
  vLon = lon;
  vZ = std::max(3, std::min(17, z));
  P->dropTileRequests();
  bake();
}
void mapRecenter() { mapSetView(M->center.lat, M->center.lon, fitZoom(M->center.lat, M->repeaterKey.empty() ? M->cfg.radiusMi : 25)); }

// The live traffic panel: whole, or folded down to one line; neither while a route is pinned (it would
// cover the left of the route).
static void showFeed() {
  if (!feedPanel || !feedLine || !feedTab) return;
  bool pinned = !pinStops.empty(), folded = M->cfg.feedFolded;
  if (pinned || folded) lv_obj_add_flag(feedPanel, LV_OBJ_FLAG_HIDDEN);
  else lv_obj_remove_flag(feedPanel, LV_OBJ_FLAG_HIDDEN);
  if (pinned || folded) lv_obj_add_flag(feedTab, LV_OBJ_FLAG_HIDDEN);
  else lv_obj_remove_flag(feedTab, LV_OBJ_FLAG_HIDDEN);
  if (pinned || !folded) lv_obj_add_flag(feedLine, LV_OBJ_FLAG_HIDDEN);
  else lv_obj_remove_flag(feedLine, LV_OBJ_FLAG_HIDDEN);
}
void toggleTrafficPanel() {
  M->cfg.feedFolded = !M->cfg.feedFolded;
  P->saveSettings();
  showFeed();
}
bool trafficPanelFolded() { return M->cfg.feedFolded; }
void mapSourceChanged() {
  if (!attrib) return;
  if (M->cfg.radioOnly() && !M->cfg.demo) lv_label_set_text(attrib, "Map (c) OpenStreetMap  |  Data: your radio");
  else if (M->radioFallback && !M->cfg.demo)
    lv_label_set_text(attrib, "Map (c) OpenStreetMap  |  Data: your radio (CoreScope unreachable)");
  else lv_label_set_text(attrib, "Map (c) OpenStreetMap  |  Data: CoreScope");
}

static void showPinBar() {
  if (!pinBar) return;
  showFeed();
  if (pinStops.empty()) {
    lv_obj_add_flag(pinBar, LV_OBJ_FLAG_HIDDEN);
    return;
  }
  int known = 0;
  for (auto &st : pinStops) known += st.hasLoc;
  std::string t = pinTitle;
  if (t.size() > 56) {  // one line (cut on a character boundary)
    size_t cut = 54;
    while (cut > 0 && ((unsigned char)t[cut] & 0xC0) == 0x80) cut--;
    t = t.substr(0, cut) + "...";
  }
  if (known < (int)pinStops.size())
    t += "  (" + std::to_string((int)pinStops.size() - known) + " not on map)";
  lv_label_set_text(pinLbl, t.c_str());
  lv_obj_remove_flag(pinBar, LV_OBJ_FLAG_HIDDEN);
  lv_obj_move_foreground(pinBar);
}
void mapShowPath(const std::string &title, const std::vector<PathStop> &stops, bool star) {
  pinStops = stops;
  pinStar = star;
  pinTitle = title;
  // fit the known stops on screen, leaving room for the name tags
  double la0 = 90, la1 = -90, lo0 = 180, lo1 = -180;
  int known = 0;
  for (auto &st : pinStops)
    if (st.hasLoc) {
      la0 = std::fmin(la0, st.lat);
      la1 = std::fmax(la1, st.lat);
      lo0 = std::fmin(lo0, st.lon);
      lo1 = std::fmax(lo1, st.lon);
      known++;
    }
  if (known) {
    int z = 14;
    for (; z > 3; z--) {
      double x0, y0, x1, y1;
      worldXY(la1, lo0, z, x0, y0);
      worldXY(la0, lo1, z, x1, y1);
      if (x1 - x0 <= W - 260 && y1 - y0 <= H - 120) break;
    }
    mapSetView((la0 + la1) / 2, (lo0 + lo1) / 2, z);
  }
  showPinBar();
  if (fx) lv_obj_invalidate(fx);
}
void mapClearPath() {
  pinStops.clear();
  showPinBar();
  if (fx) lv_obj_invalidate(fx);
}
static void onZoomIn(lv_event_t *) { mapSetView(vLat, vLon, vZ + 1); }
static void onZoomOut(lv_event_t *) { mapSetView(vLat, vLon, vZ - 1); }
static void onCenter(lv_event_t *) { mapRecenter(); }
static void onPause(lv_event_t *) {
  paused = !paused;
  setBtnText(btnPause, paused ? LV_SYMBOL_PLAY : LV_SYMBOL_PAUSE);
  if (paused) lv_obj_remove_flag(pausedBadge, LV_OBJ_FLAG_HIDDEN);
  else lv_obj_add_flag(pausedBadge, LV_OBJ_FLAG_HIDDEN);
}
static lv_obj_t *themeBtn;
static void onThemeBtn(lv_event_t *) { toggleTheme(); }
void mapResetObjects() {
  for (bool &b : colSet) b = false;
  lineSet = false;
  anims.clear();
  pulses.clear();
  selKey.clear();
  hits.clear();
  dragging = false;
  dragDx = dragDy = 0;
}

void mapMarkDirty() { baseDirty = true; }
bool mapOnScreen() { return visible; }
uint32_t mapRedrawMaxMs() {
  uint32_t m = bakeMaxMs;
  bakeMaxMs = 0;
  return m;
}
void mapTick() {
  // rebuilding the base map moves ~1.5 MB through PSRAM; at most about once a second so the
  // display's own PSRAM reads keep up while nodes/tiles stream in
  if (baseDirty && visible && !dragging && lv_tick_elaps(lastBake) > 1000) bake();
}
void mapShownChanged(bool v) {
  visible = v;
  if (v) {
    bake();
  } else {
    anims.clear();
    pulses.clear();
  }
}
int mapNodesOnMap() { return onMap; }

// ---------------------------------------------------------------- map feed
// The traffic panel's rows are written again four times a second while traffic flows and once a second
// otherwise (the "3s", "4s" ages). Until 3.1.45 every label, colour and "show this row" was set again each
// time, changed or not, and the graphics library draws a thing again whenever it is set: the whole panel, ten
// strips of it, every second at the least (1.2 to 2.9 seconds of every 30 in the [draw] log lines). Now only
// what is different is set.
static void setIfChanged(lv_obj_t *label, const char *text) {
  if (strcmp(lv_label_get_text(label), text) != 0) lv_label_set_text(label, text);
}
static void showIf(lv_obj_t *o, bool show) {
  bool hidden = lv_obj_has_flag(o, LV_OBJ_FLAG_HIDDEN);
  if (show && hidden) lv_obj_remove_flag(o, LV_OBJ_FLAG_HIDDEN);
  else if (!show && !hidden) lv_obj_add_flag(o, LV_OBJ_FLAG_HIDDEN);
}
void mapRenderFeed() {
  int shown = 0;
  const Route *latest = nullptr;
  for (auto &r : M->feed) {
    if (shown >= 5) break;
    if (!passes(r)) continue;
    if (!latest) latest = &r;
    int k = shown;
    FeedRow &fr = frows[shown++];
    uint32_t c = gcol(r.group), edge = r.mine ? T.ring : c;
    setIfChanged(fr.tag, r.label.c_str());
    setIfChanged(fr.ago, ago(r.ts).c_str());
    setIfChanged(fr.who, st::displayName(r.who).c_str());
    setIfChanged(fr.det, feedDetail(r).c_str());
    if (!colSet[k] || tagCol[k] != c) {
      tagCol[k] = c;
      lv_obj_set_style_text_color(fr.tag, lv_color_hex(c), 0);
    }
    if (!colSet[k] || boxCol[k] != edge) {
      boxCol[k] = edge;
      lv_obj_set_style_border_color(fr.box, lv_color_hex(edge), 0);
    }
    colSet[k] = true;
    showIf(fr.box, true);
  }
  for (int i = shown; i < 5; i++) showIf(frows[i].box, false);
  showIf(feedEmpty, shown == 0);
  // the folded line: the latest packet
  if (feedLineTag) {
    if (latest) {
      uint32_t c = gcol(latest->group);
      setIfChanged(feedLineTag, latest->label.c_str());
      if (!lineSet || lineCol != c) lv_obj_set_style_text_color(feedLineTag, lv_color_hex(c), 0);
      lineCol = c;
      setIfChanged(feedLineWho, latest->who.c_str());
      setIfChanged(feedLineAgo, ago(latest->ts).c_str());
    } else {
      setIfChanged(feedLineTag, "LIVE");
      if (!lineSet || lineCol != C_ACC) lv_obj_set_style_text_color(feedLineTag, lv_color_hex(C_ACC), 0);
      lineCol = C_ACC;
      setIfChanged(feedLineWho, "Waiting for traffic");
      setIfChanged(feedLineAgo, "");
    }
    lineSet = true;
  }
}

// ---------------------------------------------------------------- build
static lv_obj_t *toolBtn(const char *txt, lv_event_cb_t cb) {
  lv_obj_t *b = mkBtn(tools, txt, cb, nullptr, C_PANEL, C_TEXT, &font24);
  lv_obj_set_size(b, 52, 52);
  lv_obj_set_style_bg_opa(b, 235, 0);
  lv_obj_set_style_border_width(b, 1, 0);
  lv_obj_set_style_border_color(b, lv_color_hex(C_LINE), 0);
  lv_obj_set_style_radius(b, 12, 0);
  return b;
}

void mapCreate(lv_obj_t *scr) {
  // LVGL aligns draw buffers to LV_DRAW_BUF_ALIGN (64): hand it an aligned pointer so our direct
  // pixel writes and LVGL's view of the canvas agree.
  if (!buf) {
    uint8_t *raw = (uint8_t *)malloc(SCR_W * SCR_H * 2 + 64);
    buf = (uint16_t *)(((uintptr_t)raw + 63) & ~(uintptr_t)63);
  }
  root = mkBox(scr, C_BG);
  lv_obj_set_pos(root, 0, TOP_H);
  lv_obj_set_size(root, SCR_W, MAIN_H);
  lv_obj_remove_flag(root, LV_OBJ_FLAG_SCROLLABLE);

  canvas = lv_canvas_create(root);
  lv_canvas_set_buffer(canvas, buf, W, H, LV_COLOR_FORMAT_RGB565);
  lv_obj_set_pos(canvas, 0, 0);

  fx = lv_obj_create(root);
  lv_obj_remove_style_all(fx);
  lv_obj_set_pos(fx, 0, 0);
  lv_obj_set_size(fx, W, H);
  lv_obj_add_flag(fx, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_remove_flag(fx, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_add_event_cb(fx, fxDraw, LV_EVENT_DRAW_MAIN, nullptr);
  lv_obj_add_event_cb(fx, fxInput, LV_EVENT_PRESSED, nullptr);
  lv_obj_add_event_cb(fx, fxInput, LV_EVENT_PRESSING, nullptr);
  lv_obj_add_event_cb(fx, fxInput, LV_EVENT_RELEASED, nullptr);
  lv_obj_add_event_cb(fx, fxInput, LV_EVENT_PRESS_LOST, nullptr);

  // live mini feed (top-left)
  feedPanel = mkBox(root, C_BG, 225);
  lv_obj_set_pos(feedPanel, 8, 8);
  lv_obj_set_size(feedPanel, 232, LV_SIZE_CONTENT);
  lv_obj_set_style_radius(feedPanel, 10, 0);
  lv_obj_set_style_border_width(feedPanel, 1, 0);
  lv_obj_set_style_border_color(feedPanel, lv_color_hex(C_LINE), 0);
  lv_obj_set_style_pad_all(feedPanel, 6, 0);
  lv_obj_set_style_pad_row(feedPanel, 5, 0);
  lv_obj_set_flex_flow(feedPanel, LV_FLEX_FLOW_COLUMN);
  lv_obj_remove_flag(feedPanel, LV_OBJ_FLAG_CLICKABLE);
  feedEmpty = mkLabel(feedPanel, &font14, C_DIM, "Waiting for traffic...\nStreaks appear as packets are heard.");
  lv_obj_set_width(feedEmpty, 216);
  lv_label_set_long_mode(feedEmpty, LV_LABEL_LONG_WRAP);
  for (auto &fr : frows) {
    fr.box = mkBox(feedPanel, C_PANEL);
    lv_obj_set_size(fr.box, 218, LV_SIZE_CONTENT);
    lv_obj_set_style_radius(fr.box, 7, 0);
    lv_obj_set_style_pad_hor(fr.box, 8, 0);
    lv_obj_set_style_pad_ver(fr.box, 5, 0);
    lv_obj_set_style_border_side(fr.box, LV_BORDER_SIDE_LEFT, 0);
    lv_obj_set_style_border_width(fr.box, 3, 0);
    lv_obj_remove_flag(fr.box, LV_OBJ_FLAG_CLICKABLE);
    fr.tag = mkLabel(fr.box, &font12, C_ACC);
    lv_obj_set_pos(fr.tag, 0, 0);
    fr.ago = mkLabel(fr.box, &font12, C_DIM2);
    lv_obj_align(fr.ago, LV_ALIGN_TOP_RIGHT, 0, 0);
    fr.who = mkLabel(fr.box, &font16, C_TEXT);
    lv_obj_set_pos(fr.who, 0, 15);
    lv_obj_set_width(fr.who, 200);
    oneLine(fr.who);
    fr.det = mkLabel(fr.box, &font12, C_DIM);
    lv_obj_set_pos(fr.det, 0, 35);
    lv_obj_set_width(fr.det, 200);
    oneLine(fr.det);
    lv_obj_add_flag(fr.box, LV_OBJ_FLAG_HIDDEN);
  }
  // pull tab on the panel's top-right edge: folds it down to one line
  feedTab = mkBox(root, C_BG, 225);
  lv_obj_set_pos(feedTab, 8 + 232 - 1, 16);
  lv_obj_set_size(feedTab, 34, 48);
  lv_obj_set_style_radius(feedTab, 8, 0);
  lv_obj_set_style_border_width(feedTab, 1, 0);
  lv_obj_set_style_border_color(feedTab, lv_color_hex(C_LINE), 0);
  lv_obj_set_style_border_side(feedTab, (lv_border_side_t)(LV_BORDER_SIDE_TOP | LV_BORDER_SIDE_RIGHT | LV_BORDER_SIDE_BOTTOM), 0);
  lv_obj_set_ext_click_area(feedTab, 8);
  lv_obj_add_flag(feedTab, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_set_style_bg_color(feedTab, lv_color_hex(T.listPressed), LV_STATE_PRESSED);
  lv_obj_add_event_cb(feedTab, [](lv_event_t *) { toggleTrafficPanel(); }, LV_EVENT_CLICKED, nullptr);
  lv_obj_t *tabIcon = mkLabel(feedTab, &font16, C_DIM, LV_SYMBOL_LEFT);
  lv_obj_center(tabIcon);
  // folded: one line with the latest packet; tap it to unfold
  feedLine = mkBox(root, C_BG, 225);
  lv_obj_set_pos(feedLine, 8, 8);
  lv_obj_set_size(feedLine, 232, 40);
  lv_obj_set_style_radius(feedLine, 10, 0);
  lv_obj_set_style_border_width(feedLine, 1, 0);
  lv_obj_set_style_border_color(feedLine, lv_color_hex(C_LINE), 0);
  lv_obj_set_style_pad_hor(feedLine, 10, 0);
  lv_obj_set_style_pad_column(feedLine, 8, 0);
  lv_obj_set_flex_flow(feedLine, LV_FLEX_FLOW_ROW);
  lv_obj_set_flex_align(feedLine, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
  lv_obj_add_flag(feedLine, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_set_style_bg_color(feedLine, lv_color_hex(T.listPressed), LV_STATE_PRESSED);
  lv_obj_add_event_cb(feedLine, [](lv_event_t *) { toggleTrafficPanel(); }, LV_EVENT_CLICKED, nullptr);
  feedLineTag = mkLabel(feedLine, &font12, C_ACC, "LIVE");
  feedLineWho = mkLabel(feedLine, &font14, C_TEXT, "");
  lv_obj_set_flex_grow(feedLineWho, 1);
  oneLine(feedLineWho);
  feedLineAgo = mkLabel(feedLine, &font12, C_DIM2, "");
  mkLabel(feedLine, &font14, C_DIM, LV_SYMBOL_RIGHT);
  for (lv_obj_t *o : {feedLineTag, feedLineWho, feedLineAgo}) lv_obj_remove_flag(o, LV_OBJ_FLAG_CLICKABLE);
  showFeed();

  // tools (right edge)
  tools = lv_obj_create(root);
  lv_obj_remove_style_all(tools);
  lv_obj_set_size(tools, 52, LV_SIZE_CONTENT);
  lv_obj_align(tools, LV_ALIGN_TOP_RIGHT, -10, 10);
  lv_obj_set_flex_flow(tools, LV_FLEX_FLOW_COLUMN);
  lv_obj_set_style_pad_row(tools, 6, 0);
  toolBtn(LV_SYMBOL_PLUS, onZoomIn);
  toolBtn(LV_SYMBOL_MINUS, onZoomOut);
  toolBtn(LV_SYMBOL_GPS, onCenter);
  btnPause = toolBtn(paused ? LV_SYMBOL_PLAY : LV_SYMBOL_PAUSE, onPause);
  themeBtn = toolBtn(dayMode() ? "NIGHT" : "DAY", onThemeBtn);
  lv_obj_set_style_text_font(lv_obj_get_child(themeBtn, 0), &font12, 0);

  // legend (bottom-left)
  legend = mkBox(root, C_BG, 225);
  lv_obj_set_size(legend, LV_SIZE_CONTENT, 30);
  lv_obj_align(legend, LV_ALIGN_BOTTOM_LEFT, 8, -8);
  lv_obj_set_style_radius(legend, 8, 0);
  lv_obj_set_style_pad_hor(legend, 10, 0);
  lv_obj_set_style_pad_column(legend, 12, 0);
  lv_obj_set_flex_flow(legend, LV_FLEX_FLOW_ROW);
  lv_obj_set_flex_align(legend, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
  const Group lg[] = {G_CHANNEL, G_ADVERT, G_DM, G_TRACE, G_PATH};
  for (Group g : lg) {
    lv_obj_t *sw = mkBox(legend, gcol(g));
    lv_obj_set_size(sw, 10, 10);
    lv_obj_set_style_radius(sw, 2, 0);
    std::string n = groupName(g);
    for (size_t i = 1; i < n.size(); i++) n[i] = (char)tolower(n[i]);
    if (g == G_DM) n = "DM";
    lv_obj_t *l = mkLabel(legend, &font12, C_DIM, n.c_str());
    lv_obj_set_style_margin_left(l, -6, 0);
  }

  attrib = mkLabel(root, &font12, C_DIM2, "Map (c) OpenStreetMap  |  Data: CoreScope");
  lv_obj_align(attrib, LV_ALIGN_BOTTOM_RIGHT, -10, -10);
  mapSourceChanged();

  pinBar = mkBox(root, C_BG, 235);
  lv_obj_set_size(pinBar, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
  lv_obj_align(pinBar, LV_ALIGN_TOP_MID, 0, 10);
  lv_obj_set_style_radius(pinBar, 10, 0);
  lv_obj_set_style_border_width(pinBar, 1, 0);
  lv_obj_set_style_border_color(pinBar, lv_color_hex(0xFFB547), 0);
  lv_obj_set_style_pad_hor(pinBar, 12, 0);
  lv_obj_set_style_pad_ver(pinBar, 6, 0);
  lv_obj_set_style_pad_column(pinBar, 10, 0);
  lv_obj_set_flex_flow(pinBar, LV_FLEX_FLOW_ROW);
  lv_obj_set_flex_align(pinBar, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
  pinLbl = mkLabel(pinBar, &font14, C_TEXT, "");
  lv_obj_t *pc = mkBtn(pinBar, LV_SYMBOL_CLOSE "  Clear", [](lv_event_t *) { mapClearPath(); }, nullptr, C_BTN, C_TEXT, &font14);
  lv_obj_set_height(pc, 34);
  showPinBar();

  pausedBadge = mkLabel(root, &font16, C_STAR, LV_SYMBOL_PAUSE "  PAUSED");
  lv_obj_align(pausedBadge, LV_ALIGN_TOP_MID, 0, 12);
  if (!paused) lv_obj_add_flag(pausedBadge, LV_OBJ_FLAG_HIDDEN);

  // node card
  card = mkBox(root, C_BG, 240);
  lv_obj_set_size(card, 340, LV_SIZE_CONTENT);
  lv_obj_align(card, LV_ALIGN_BOTTOM_MID, 40, -12);
  lv_obj_set_style_radius(card, 12, 0);
  lv_obj_set_style_border_width(card, 1, 0);
  lv_obj_set_style_border_color(card, lv_color_hex(T.border2), 0);
  lv_obj_set_style_pad_all(card, 12, 0);
  lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
  lv_obj_set_style_pad_row(card, 4, 0);
  cardRole = mkLabel(card, &font12, C_ACC);
  cardName = mkLabel(card, &font24, C_TEXT);
  lv_obj_set_width(cardName, 312);
  oneLine(cardName);
  cardMeta = mkLabel(card, &font12, C_DIM);
  lv_obj_t *row = lv_obj_create(card);
  lv_obj_remove_style_all(row);
  lv_obj_set_size(row, 316, LV_SIZE_CONTENT);
  lv_obj_set_style_margin_top(row, 6, 0);
  lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
  lv_obj_set_style_pad_column(row, 8, 0);
  btnStar = mkBtn(row, LV_SYMBOL_PLUS " My Nodes", onStar, nullptr, C_BTN, C_STAR);
  lv_obj_set_size(btnStar, 140, 44);
  btnWatch = mkBtn(row, "@ Watch", onWatch, nullptr, C_BTN, C_AT);
  lv_obj_set_size(btnWatch, 116, 44);
  lv_obj_t *bx = mkBtn(row, LV_SYMBOL_CLOSE, [](lv_event_t *) { hideCard(); }, nullptr, C_BTN, C_DIM);
  lv_obj_set_size(bx, 44, 44);
  lv_obj_add_flag(card, LV_OBJ_FLAG_HIDDEN);

  pfWatch(canvas, PF_MAP);
  pfWatch(fx, PF_ROUTES);
  pfWatch(feedPanel, PF_PANEL);
  static bool timerUp = false;
  if (!timerUp) {
    timerUp = true;
    lv_timer_create(fxTimer, 33, nullptr);
    mapRecenter();
  } else {
    lv_canvas_set_buffer(canvas, buf, W, H, LV_COLOR_FORMAT_RGB565);
    baseDirty = true;
  }
}

}  // namespace ui
