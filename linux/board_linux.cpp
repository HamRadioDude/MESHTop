// MESHtop on Linux: the screen, touch, brightness and beeper (replaces device/board.cpp).
//
// MESHtop's screens are laid out for a size chosen when it is built: 800x480, or another with
// "make SIZE=1600x960" (see README.md). LVGL keeps drawing a picture of that size, and the GPU scales it
// to fill whatever display is attached, keeping its shape (thin bars where the shapes differ). Touches are
// mapped back through the same scaling. SDL2 picks the way to the screen: KMS/DRM on a Pi with no desktop, or
// a window under Wayland / X (and WSLg while developing).
//
// Environment:
//   MESHTOP_WINDOW=1        a window instead of full screen (default when a desktop is running)
//   MESHTOP_ROTATE=0|90|180|270   turn the picture (a portrait-mounted screen)
//   MESHTOP_BACKLIGHT=/sys/class/backlight/<name>   which backlight to drive (found by itself)
#include "device/board.h"

#include <SDL2/SDL.h>
#include <dirent.h>
#include <lvgl.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include <Arduino.h>

#include "device/limits.h"
#include "paths.h"
#include "ui/ui_int.h"

namespace board {

static constexpr int W = ui::SCR_W, H = ui::SCR_H;  // the picture: what the screens are laid out for

// The sizes "make SIZE=" may choose. The layouts grow from 800x480 and can't shrink. And the map holds
// lim::TILE_SLOTS tiles of 256x256: if one view needs more, tiles that are showing are dropped to make room and
// asked for again for ever, and the map keeps holes.
static constexpr int tilesAcross(int px) { return (px + 255) / 256 + 1; }  // the most that px pixels can touch
static_assert(W >= 800 && H >= 480, "SIZE is too small: MESHtop's screens need at least 800x480");
static_assert(tilesAcross(W) * tilesAcross(ui::MAIN_H) <= (int)lim::TILE_SLOTS,
              "SIZE is too big: the map could need more tiles than it can hold. The largest is 1792x1116; a bigger window scales the picture up");

static SDL_Window *win = nullptr;
static SDL_Renderer *ren = nullptr;
static SDL_Texture *tex = nullptr;
static uint16_t fb[W * H];  // what LVGL drew, RGB565
static bool fbDirty = true;
static int rotate = 0;       // degrees
static SDL_Rect dst;         // where the picture lands on the screen (before rotation)
static int outW = 0, outH = 0;
static uint8_t softDim = 255;  // brightness for screens with no backlight control (HDMI)
static std::string blPath;
static int blMax = 0;
static bool penDown = false;
static int penX = 0, penY = 0;
static SDL_FingerID finger = -1;
static bool tapPending = false;  // a press that started and ended between two LVGL reads (see readTouch)

// No screen means nothing useful can run: main.cpp would carry on and build the UI with no display.
// So say why and leave; under systemd the service is started again 2 s later (the screen may simply
// still belong to another program). SDL_Quit hands the console back first.
[[noreturn]] static void noScreen(const char *what) {
  Serial.printf("[board] %s: %s. Can't show anything, quitting.\n", what, SDL_GetError());
  SDL_Quit();
  std::_Exit(1);
}

// ---- placement: the largest picture that fits the screen whole, centred. Runs at start and whenever
// the window changes size, so a desktop window can be resized freely.
static void layout() {
  int prevW = outW, prevH = outH;
  SDL_Rect prevDst = dst;
  SDL_GetRendererOutputSize(ren, &outW, &outH);
  bool sideways = rotate == 90 || rotate == 270;
  int pw = sideways ? H : W, ph = sideways ? W : H;  // the picture's size on the screen, unscaled
  double s = std::min((double)outW / pw, (double)outH / ph);
  int dw = (int)std::lround(pw * s), dh = (int)std::lround(ph * s);
  // SDL rotates about the destination rectangle's centre, so give it the unrotated size
  int rw = sideways ? dh : dw, rh = sideways ? dw : dh;
  dst = {(outW - rw) / 2, (outH - rh) / 2, rw, rh};
  // whole-number scales stay crisp; others are smoothed
  bool whole = std::fabs(s - std::round(s)) < 0.001;
  SDL_SetTextureScaleMode(tex, whole ? SDL_ScaleModeNearest : SDL_ScaleModeLinear);
  fbDirty = true;
  bool changed = outW != prevW || outH != prevH || dst.x != prevDst.x || dst.y != prevDst.y || dst.w != prevDst.w || dst.h != prevDst.h;
  if (changed)  // (layout also runs on every "exposed" event; only log real changes)
    Serial.printf("[board] screen %dx%d, picture %dx%d (x%.2f%s), rotation %d\n", outW, outH, dw, dh, s, whole ? "" : ", smoothed", rotate);
}

// ---- a point on the screen (renderer pixels) -> a point in the picture
static bool toPicture(double sx, double sy, int &x, int &y) {
  double cx = dst.x + dst.w / 2.0, cy = dst.y + dst.h / 2.0;
  double dx = sx - cx, dy = sy - cy;
  // undo the rotation (SDL turns clockwise)
  double a = -rotate * M_PI / 180.0, ux = dx * std::cos(a) - dy * std::sin(a), uy = dx * std::sin(a) + dy * std::cos(a);
  double px = (ux + dst.w / 2.0) * W / dst.w, py = (uy + dst.h / 2.0) * H / dst.h;
  if (px < 0 || py < 0 || px >= W || py >= H) return false;
  x = (int)px;
  y = (int)py;
  return true;
}
// window coordinates (mouse) -> renderer pixels (they differ on high-DPI desktops)
static void windowToOutput(double wx, double wy, double &ox, double &oy) {
  int ww, wh;
  SDL_GetWindowSize(win, &ww, &wh);
  ox = ww ? wx * outW / ww : wx;
  oy = wh ? wy * outH / wh : wy;
}

void screenshotCheck();
static void present() {
  SDL_UpdateTexture(tex, nullptr, fb, W * 2);
  SDL_SetTextureColorMod(tex, softDim, softDim, softDim);
  SDL_SetRenderDrawColor(ren, 0, 0, 0, 255);
  SDL_RenderClear(ren);
  SDL_RenderCopyEx(ren, tex, nullptr, &dst, rotate, nullptr, SDL_FLIP_NONE);
  SDL_RenderPresent(ren);
  fbDirty = false;
}

static void flush(lv_display_t *d, const lv_area_t *a, uint8_t *px) {
  int w = a->x2 - a->x1 + 1;
  const uint16_t *src = (const uint16_t *)px;
  for (int y = a->y1; y <= a->y2; y++, src += w) memcpy(&fb[y * W + a->x1], src, (size_t)w * 2);
  fbDirty = true;
  if (lv_display_flush_is_last(d)) present();
  lv_display_flush_ready(d);
}

// LVGL asks for the touch state once per pass. A very quick tap can go down AND up between two of
// those reads; tapPending makes sure LVGL still sees it pressed once (then released on the next read).
static void readTouch(lv_indev_t *, lv_indev_data_t *data) {
  data->point.x = penX;
  data->point.y = penY;
  data->state = penDown || tapPending ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
  tapPending = false;
}

static uint32_t tick() { return millis(); }

// ---- backlight: the first /sys/class/backlight device we can write, if any
static void findBacklight() {
  const char *env = getenv("MESHTOP_BACKLIGHT");
  std::vector<std::string> cands;
  if (env && *env) cands.push_back(env);
  if (DIR *d = opendir("/sys/class/backlight")) {
    while (dirent *e = readdir(d))
      if (e->d_name[0] != '.') cands.push_back(std::string("/sys/class/backlight/") + e->d_name);
    closedir(d);
  }
  for (auto &c : cands) {
    FILE *m = fopen((c + "/max_brightness").c_str(), "r");
    if (!m) continue;
    int mx = 0;
    if (fscanf(m, "%d", &mx) != 1) mx = 0;
    fclose(m);
    FILE *w = fopen((c + "/brightness").c_str(), "w");
    if (!w || mx <= 0) {
      if (w) fclose(w);
      continue;
    }
    fclose(w);
    blPath = c + "/brightness";
    blMax = mx;
    Serial.printf("[board] backlight %s (max %d)\n", c.c_str(), mx);
    return;
  }
  Serial.println("[board] no backlight control found: dimming the picture instead");
}

bool begin() {
  const char *r = getenv("MESHTOP_ROTATE");
  rotate = r ? ((atoi(r) % 360 + 360) % 360) / 90 * 90 : 0;
  bool desktop = getenv("WAYLAND_DISPLAY") || getenv("DISPLAY");
  const char *wenv = getenv("MESHTOP_WINDOW");
  bool windowed = wenv ? atoi(wenv) != 0 : desktop;

  // By default SDL turns each touch into a mouse click too (and the reverse); we handle both kinds
  // ourselves, so switch that off or every tap would arrive twice.
  SDL_SetHint(SDL_HINT_TOUCH_MOUSE_EVENTS, "0");
  SDL_SetHint(SDL_HINT_MOUSE_TOUCH_EVENTS, "0");
  // Under X, SDL normally asks the desktop to stop compositing while we run; we're an ordinary
  // window there, so leave the desktop alone.
  SDL_SetHint(SDL_HINT_VIDEO_X11_NET_WM_BYPASS_COMPOSITOR, "0");
  if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS) != 0) noScreen("SDL");
  Serial.printf("[board] SDL video driver: %s\n", SDL_GetCurrentVideoDriver());
  bool sideways = rotate == 90 || rotate == 270;
  Uint32 flags = SDL_WINDOW_ALLOW_HIGHDPI | (windowed ? SDL_WINDOW_RESIZABLE : SDL_WINDOW_FULLSCREEN_DESKTOP);
  int ww = sideways ? H : W, wh = sideways ? W : H;
  if (const char *sz = getenv("MESHTOP_SIZE")) sscanf(sz, "%dx%d", &ww, &wh);
  win = SDL_CreateWindow("MESHtop", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, ww, wh, flags);
  if (!win) noScreen("window");
  ren = SDL_CreateRenderer(win, -1, SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC);
  if (!ren) ren = SDL_CreateRenderer(win, -1, SDL_RENDERER_SOFTWARE);
  if (!ren) noScreen("renderer");
  SDL_RendererInfo info;
  if (SDL_GetRendererInfo(ren, &info) == 0) Serial.printf("[board] renderer: %s\n", info.name);
  tex = SDL_CreateTexture(ren, SDL_PIXELFORMAT_RGB565, SDL_TEXTUREACCESS_STREAMING, W, H);
  if (!tex) noScreen("texture");
  if (!windowed) SDL_ShowCursor(SDL_DISABLE);
  layout();
  findBacklight();

  lv_init();
  lv_tick_set_cb(tick);
  static constexpr int LINES = 120;  // a quarter of an 800x480 screen per strip
  static uint16_t buf1[W * LINES], buf2[W * LINES];
  lv_display_t *d = lv_display_create(W, H);
  lv_display_set_color_format(d, LV_COLOR_FORMAT_RGB565);
  lv_display_set_flush_cb(d, flush);
  lv_display_set_buffers(d, buf1, buf2, sizeof buf1, LV_DISPLAY_RENDER_MODE_PARTIAL);
  lv_indev_t *in = lv_indev_create();
  lv_indev_set_type(in, LV_INDEV_TYPE_POINTER);
  lv_indev_set_read_cb(in, readTouch);
  return true;
}

void backlight(int pct) {
  pct = std::max(0, std::min(100, pct));
  if (!blPath.empty()) {
    if (FILE *f = fopen(blPath.c_str(), "w")) {
      fprintf(f, "%d\n", pct == 0 ? 0 : std::max(1, pct * blMax / 100));
      fclose(f);
    }
    return;
  }
  softDim = (uint8_t)(pct * 255 / 100);
  fbDirty = true;
}

// ---- beeper: a short square wave on the default sound output, if there is one
static SDL_AudioDeviceID audio = 0;
static bool audioTried = false;
void beep(int ms) {
  if (!audioTried) {
    audioTried = true;
    if (SDL_InitSubSystem(SDL_INIT_AUDIO) == 0) {
      SDL_AudioSpec want{}, have{};
      want.freq = 22050;
      want.format = AUDIO_S16SYS;
      want.channels = 1;
      want.samples = 512;
      audio = SDL_OpenAudioDevice(nullptr, 0, &want, &have, 0);
      if (audio) SDL_PauseAudioDevice(audio, 0);
    }
    if (!audio) Serial.println("[board] no sound output: beeps are silent");
  }
  if (!audio || ms <= 0) return;
  int n = 22050 * std::min(ms, 2000) / 1000;
  std::vector<int16_t> s((size_t)n);
  for (int i = 0; i < n; i++) s[i] = ((i * 2700 * 2 / 22050) & 1) ? 6000 : -6000;  // ~2.7 kHz, like the panel's buzzer
  SDL_ClearQueuedAudio(audio);
  SDL_QueueAudio(audio, s.data(), (Uint32)(s.size() * 2));
}

void loop() {
  SDL_Event e;
  while (SDL_PollEvent(&e)) {
    switch (e.type) {
      case SDL_QUIT:  // the window was closed, or SIGINT/SIGTERM (systemd stopping us)
        Serial.println("[board] window closed");
        lx::quit(0);  // closes the radio link first
      case SDL_WINDOWEVENT:
        if (e.window.event == SDL_WINDOWEVENT_SIZE_CHANGED || e.window.event == SDL_WINDOWEVENT_EXPOSED) layout();
        break;
      case SDL_RENDER_TARGETS_RESET:
      case SDL_RENDER_DEVICE_RESET:
        fbDirty = true;
        break;
      case SDL_KEYDOWN:
        if (e.key.keysym.sym == SDLK_q && (e.key.keysym.mod & KMOD_CTRL)) lx::quit(0);
        if (e.key.keysym.sym == SDLK_F11) {
          bool full = SDL_GetWindowFlags(win) & SDL_WINDOW_FULLSCREEN_DESKTOP;
          SDL_SetWindowFullscreen(win, full ? 0 : SDL_WINDOW_FULLSCREEN_DESKTOP);
        }
        break;
      case SDL_MOUSEBUTTONDOWN:
      case SDL_MOUSEBUTTONUP:
      case SDL_MOUSEMOTION: {
        if (e.type != SDL_MOUSEMOTION && e.button.button != SDL_BUTTON_LEFT) break;
        double ox, oy;
        int mx = e.type == SDL_MOUSEMOTION ? e.motion.x : e.button.x, my = e.type == SDL_MOUSEMOTION ? e.motion.y : e.button.y;
        windowToOutput(mx, my, ox, oy);
        int x, y;
        bool inside = toPicture(ox, oy, x, y);
        if (inside) penX = x, penY = y;
        if (e.type == SDL_MOUSEBUTTONDOWN && inside) penDown = tapPending = true;
        if (e.type == SDL_MOUSEBUTTONUP) penDown = false;
        break;
      }
      case SDL_FINGERDOWN:
      case SDL_FINGERMOTION:
      case SDL_FINGERUP: {
        // Touch positions arrive as 0..1 of the whole screen. Only one finger is followed, like the
        // panel's single-touch controller; a second finger is ignored until the first lifts.
        int x, y;
        bool inside = toPicture(e.tfinger.x * outW, e.tfinger.y * outH, x, y);
        if (e.type == SDL_FINGERDOWN) {
          if (finger != -1) break;  // already following a finger
          if (!inside) break;       // a touch on the black bars is not a tap (it would press at the last spot)
          finger = e.tfinger.fingerId;
          tapPending = true;
        }
        if (e.tfinger.fingerId != finger) break;
        if (inside) penX = x, penY = y;  // a drag that leaves the picture holds its last point
        penDown = e.type != SDL_FINGERUP;
        if (!penDown) finger = -1;
        break;
      }
    }
  }
  if (fbDirty) present();
  screenshotCheck();
}

// Testing aids (not needed in normal use):
//   MESHTOP_SIZE=1920x1200             the window's size, to try a big panel's scaling on a desktop
//   MESHTOP_SCREENSHOT=<s>:<file.bmp>  after s seconds, save the whole screen as shown (scaled, with bars)
//   MESHTOP_TAP=<s>:<x>,<y>            after s seconds, click at screen pixel x,y (checks touch mapping)
void screenshotCheck() {
  static const char *tap = getenv("MESHTOP_TAP");
  static int tapStage = 0;
  if (tap && tapStage < 2 && millis() >= (uint32_t)atoi(tap) * 1000 + tapStage * 100) {
    int x = 0, y = 0;
    if (const char *c = strchr(tap, ':')) sscanf(c + 1, "%d,%d", &x, &y);
    SDL_Event ev{};
    ev.type = tapStage == 0 ? SDL_MOUSEBUTTONDOWN : SDL_MOUSEBUTTONUP;
    ev.button.button = SDL_BUTTON_LEFT;
    ev.button.x = x;
    ev.button.y = y;
    SDL_PushEvent(&ev);
    if (tapStage == 0) Serial.printf("[board] test tap at screen %d,%d\n", x, y);
    tapStage++;
  }
  static const char *spec = getenv("MESHTOP_SCREENSHOT");
  static bool done = false;
  if (!spec || done) return;
  const char *colon = strchr(spec, ':');
  if (!colon || millis() < (uint32_t)atoi(spec) * 1000) return;
  done = true;
  std::vector<uint8_t> px((size_t)outW * outH * 3);
  SDL_SetRenderDrawColor(ren, 0, 0, 0, 255);
  SDL_RenderClear(ren);
  SDL_RenderCopyEx(ren, tex, nullptr, &dst, rotate, nullptr, SDL_FLIP_NONE);
  if (SDL_RenderReadPixels(ren, nullptr, SDL_PIXELFORMAT_BGR24, px.data(), outW * 3) != 0) {
    Serial.printf("[board] screenshot: %s\n", SDL_GetError());
    return;
  }
  SDL_RenderPresent(ren);
  FILE *f = fopen(colon + 1, "wb");
  if (!f) return;
  const int row = (outW * 3 + 3) & ~3;
  uint8_t h[54] = {'B', 'M'};
  auto le32 = [&](int at, uint32_t v) { for (int i = 0; i < 4; i++) h[at + i] = (uint8_t)(v >> (8 * i)); };
  le32(2, 54 + row * outH), le32(10, 54), le32(14, 40), le32(18, outW), le32(22, outH), le32(34, row * outH);
  h[26] = 1, h[28] = 24;
  fwrite(h, 1, 54, f);
  std::vector<uint8_t> line(row, 0);
  for (int y = outH - 1; y >= 0; y--) {
    memcpy(line.data(), &px[(size_t)y * outW * 3], (size_t)outW * 3);
    fwrite(line.data(), 1, row, f);
  }
  fclose(f);
  Serial.printf("[board] screenshot %dx%d saved: %s\n", outW, outH, colon + 1);
}

bool touchHeld() { return false; }  // the panel's "hold at power-up to forget Wi-Fi": Wi-Fi is the OS's job here

}  // namespace board
