// Elecrow CrowPanel Advanced 7" / 9" / 10.1" (ESP32-P4 + ESP32-C6, 1024x600 MIPI-DSI, hardware V1.1 / V1.2)
// Display, touch and backlight. Pins and panel timings are from Elecrow's own lessons (V1.2 Arduino code,
// lesson 7): EK79007 panel on 2 DSI lanes, GT911 touch on I2C, backlight PWM on GPIO 31.
// UNTESTED ON HARDWARE as first written (4.0.0-alpha1): every step logs what it did so a serial log shows
// where it stops.
#include <sdkconfig.h>
#if CONFIG_IDF_TARGET_ESP32P4
#include "board.h"

#include <Arduino.h>
#include <Wire.h>
#include <esp_cache.h>
#include <esp_heap_caps.h>
#include <esp_lcd_mipi_dsi.h>
#include <esp_lcd_panel_io.h>
#include <esp_lcd_panel_ops.h>
#include <esp_ldo_regulator.h>
#include <lvgl.h>
#include "device/serial_log.h"  // last: Serial is the tee that also keeps the log for the SD card

namespace board {

static constexpr int W = 1024, H = 600;
static constexpr int PIN_LCD_RST = 41, PIN_BL_PWM = 31, PIN_BL_POWER = 29;
static constexpr int PIN_TP_RST = 40, PIN_TP_INT = 42, PIN_SDA = 45, PIN_SCL = 46;

static esp_lcd_panel_handle_t panel = nullptr;
static uint16_t *fb = nullptr;  // the panel's own frame buffer (PSRAM), RGB565
static uint8_t tpAddr = 0;      // GT911: 0x5D or 0x14, 0 = not found
static bool tpDown = false;
static int tpX = 0, tpY = 0;

// LVGL draws a strip, this copies it into the frame buffer the panel scans out.
static void flush(lv_display_t *disp, const lv_area_t *a, uint8_t *px) {
  if (fb) {
    const int w = a->x2 - a->x1 + 1;
    const uint16_t *src = (const uint16_t *)px;
    for (int y = a->y1; y <= a->y2; y++, src += w) memcpy(fb + (size_t)y * W + a->x1, src, (size_t)w * 2);
    // The frame buffer is in PSRAM and the screen hardware reads it straight from memory, past the CPU's cache.
    // Without pushing the cache out, part of what was just drawn stays in the cache and the screen shows stale
    // strips ("lines across the screen", 4.0.0-alpha1).
    esp_cache_msync(fb + (size_t)a->y1 * W, (size_t)(a->y2 - a->y1 + 1) * W * 2, ESP_CACHE_MSYNC_FLAG_DIR_C2M | ESP_CACHE_MSYNC_FLAG_UNALIGNED);
  }
  lv_display_flush_ready(disp);
}

// ---- GT911 touch
static bool tpRead(uint16_t reg, uint8_t *out, size_t n) {
  Wire.beginTransmission(tpAddr);
  Wire.write((uint8_t)(reg >> 8));
  Wire.write((uint8_t)reg);
  if (Wire.endTransmission(false) != 0) return false;
  if (Wire.requestFrom((int)tpAddr, (int)n) != (int)n) return false;
  for (size_t i = 0; i < n; i++) out[i] = Wire.read();
  return true;
}
static void tpWrite(uint16_t reg, uint8_t v) {
  Wire.beginTransmission(tpAddr);
  Wire.write((uint8_t)(reg >> 8));
  Wire.write((uint8_t)reg);
  Wire.write(v);
  Wire.endTransmission();
}
static bool probe(uint8_t addr) {
  Wire.beginTransmission(addr);
  return Wire.endTransmission() == 0;
}
// The GT911 only has a new reading when bit 7 of its status is set; between readings the last state stands.
static void tpPoll() {
  if (!tpAddr) return;
  uint8_t st = 0;
  if (!tpRead(0x814E, &st, 1) || !(st & 0x80)) return;
  int n = st & 0x0F;
  if (n >= 1 && n <= 5) {
    uint8_t p[4];
    if (tpRead(0x8150, p, 4)) {
      tpX = p[0] | (p[1] << 8);
      tpY = p[2] | (p[3] << 8);
      tpDown = true;
    }
  } else {
    tpDown = false;
  }
  tpWrite(0x814E, 0);
}
static void readTouch(lv_indev_t *, lv_indev_data_t *data) {
  tpPoll();
  data->state = tpDown ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
  data->point.x = std::min(std::max(tpX, 0), W - 1);
  data->point.y = std::min(std::max(tpY, 0), H - 1);
}
static void touchBegin() {
  // Holding INT low while the chip comes out of reset selects address 0x5D (Elecrow's wiki).
  pinMode(PIN_TP_RST, OUTPUT);
  pinMode(PIN_TP_INT, OUTPUT);
  digitalWrite(PIN_TP_INT, LOW);
  digitalWrite(PIN_TP_RST, LOW);
  delay(12);
  digitalWrite(PIN_TP_RST, HIGH);
  delay(12);
  pinMode(PIN_TP_INT, INPUT);
  delay(60);
  Wire.begin(PIN_SDA, PIN_SCL, 400000);
  for (int tries = 0; tries < 5 && !tpAddr; tries++) {
    if (probe(0x5D)) tpAddr = 0x5D;
    else if (probe(0x14)) tpAddr = 0x14;
    else delay(40);
  }
  if (!tpAddr) {
    Serial.println("[board] touch: no GT911 answered on I2C (SDA 45, SCL 46) at 0x5D or 0x14");
    return;
  }
  uint8_t id[4] = {0}, res[4] = {0};
  tpRead(0x8140, id, 4);
  tpRead(0x8048, res, 4);
  Serial.printf("[board] touch: GT%c%c%c%c at 0x%02X, set up for %u x %u\n", id[0] ? id[0] : '?', id[1] ? id[1] : '?', id[2] ? id[2] : '?',
                id[3] ? id[3] : ' ', tpAddr, (unsigned)(res[0] | (res[1] << 8)), (unsigned)(res[2] | (res[3] << 8)));
}

static uint32_t tick() { return millis(); }

static bool ldo(int chan, int mv) {
  esp_ldo_channel_handle_t h = nullptr;
  esp_ldo_channel_config_t cfg = {};
  cfg.chan_id = chan;
  cfg.voltage_mv = mv;
  esp_err_t e = esp_ldo_acquire_channel(&cfg, &h);
  Serial.printf("[board] LDO%d at %d mV: %s\n", chan, mv, e == ESP_OK ? "on" : esp_err_to_name(e));
  return e == ESP_OK;
}

static bool cmd(esp_lcd_panel_io_handle_t io, uint8_t c, std::initializer_list<uint8_t> data, int waitMs = 0) {
  esp_err_t e = esp_lcd_panel_io_tx_param(io, c, data.size() ? data.begin() : nullptr, data.size());
  if (e != ESP_OK) Serial.printf("[board] screen command 0x%02X failed: %s\n", c, esp_err_to_name(e));
  if (waitMs) delay(waitMs);
  return e == ESP_OK;
}

// Power, touch and the screen itself. False if the screen didn't come up (the log says which step).
static bool screenBegin() {
  // backlight off until there is a picture
  pinMode(PIN_BL_POWER, OUTPUT);
  digitalWrite(PIN_BL_POWER, HIGH);
  ledcAttach(PIN_BL_PWM, 30000, 10);
  ledcWrite(PIN_BL_PWM, 0);

  ldo(3, 2500);  // the MIPI D-PHY
  ldo(4, 3300);  // the IO bank of GPIO 39-48: touch, card, screen reset (the core may have it on already)

  touchBegin();

  // screen reset
  pinMode(PIN_LCD_RST, OUTPUT);
  digitalWrite(PIN_LCD_RST, LOW);
  delay(20);
  digitalWrite(PIN_LCD_RST, HIGH);
  delay(120);

  esp_lcd_dsi_bus_handle_t bus = nullptr;
  esp_lcd_dsi_bus_config_t bc = {};
  bc.bus_id = 0;
  bc.num_data_lanes = 2;
  bc.phy_clk_src = MIPI_DSI_PHY_CLK_SRC_DEFAULT;
  bc.lane_bit_rate_mbps = 1000;
  esp_err_t e = esp_lcd_new_dsi_bus(&bc, &bus);
  Serial.printf("[board] DSI bus (2 lanes, 1000 Mbps): %s\n", esp_err_to_name(e));
  if (e != ESP_OK) return false;

  esp_lcd_panel_io_handle_t io = nullptr;
  esp_lcd_dbi_io_config_t ic = {};
  ic.virtual_channel = 0;
  ic.lcd_cmd_bits = 8;
  ic.lcd_param_bits = 8;
  e = esp_lcd_new_panel_io_dbi(bus, &ic, &io);
  Serial.printf("[board] DSI command channel: %s\n", esp_err_to_name(e));
  if (e != ESP_OK) return false;

  // EK79007 set-up, as in Espressif's esp_lcd_ek79007 driver (2-lane mode, then its default values, sleep out)
  cmd(io, 0xB2, {0x10});
  cmd(io, 0x80, {0x8B});
  cmd(io, 0x81, {0x78});
  cmd(io, 0x82, {0x84});
  cmd(io, 0x83, {0x88});
  cmd(io, 0x84, {0xA8});
  cmd(io, 0x85, {0xE3});
  cmd(io, 0x86, {0x88});
  cmd(io, 0x11, {}, 120);

  esp_lcd_dpi_panel_config_t pc = {};
  pc.virtual_channel = 0;
  pc.dpi_clk_src = MIPI_DSI_DPI_CLK_SRC_DEFAULT;
  pc.dpi_clock_freq_mhz = 51;
  pc.in_color_format = LCD_COLOR_FMT_RGB565;
  pc.num_fbs = 1;
  pc.video_timing.h_size = W;
  pc.video_timing.v_size = H;
  pc.video_timing.hsync_pulse_width = 70;
  pc.video_timing.hsync_back_porch = 160;
  pc.video_timing.hsync_front_porch = 160;
  pc.video_timing.vsync_pulse_width = 10;
  pc.video_timing.vsync_back_porch = 23;
  pc.video_timing.vsync_front_porch = 21;
  e = esp_lcd_new_panel_dpi(bus, &pc, &panel);
  Serial.printf("[board] screen (1024 x 600, 51 MHz): %s\n", esp_err_to_name(e));
  if (e != ESP_OK) return false;
  e = esp_lcd_panel_init(panel);
  Serial.printf("[board] screen start: %s\n", esp_err_to_name(e));
  if (e != ESP_OK) return false;

  void *f = nullptr;
  esp_lcd_dpi_panel_get_frame_buffer(panel, 1, &f);
  fb = (uint16_t *)f;
  if (!fb) {
    Serial.println("[board] no frame buffer from the screen driver");
    return false;
  }
  memset(fb, 0, (size_t)W * H * 2);
  esp_cache_msync(fb, (size_t)W * H * 2, ESP_CACHE_MSYNC_FLAG_DIR_C2M | ESP_CACHE_MSYNC_FLAG_UNALIGNED);

  return true;
}

bool begin() {
  bool ok = screenBegin();
  // LVGL is set up even if the screen failed, so the rest of MESHtop (Wi-Fi, the settings page, the log)
  // still runs and the problem can be looked into.
  if (!ok) Serial.println("[board] the screen did not start: carrying on without a picture");
  lv_init();
  lv_tick_set_cb(tick);
  // 40-line strips. The P4 has room, and bigger strips mean fewer passes.
  static constexpr int LINES = 40;
  const size_t bufSize = (size_t)W * LINES * 2;
  // In PSRAM: internal RAM is what the link to the ESP32-C6 needs (it takes 6 KB blocks per packet, and
  // 4.0.0-alpha3 crashed when one couldn't be had). The P4's PSRAM is fast enough for drawing.
  void *b1 = heap_caps_aligned_alloc(64, bufSize, MALLOC_CAP_SPIRAM);
  if (!b1) b1 = heap_caps_aligned_alloc(64, bufSize, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  if (!b1) return false;  // only with no memory at all
  lv_display_t *d = lv_display_create(W, H);
  lv_display_set_color_format(d, LV_COLOR_FORMAT_RGB565);
  lv_display_set_flush_cb(d, flush);
  lv_display_set_buffers(d, b1, nullptr, bufSize, LV_DISPLAY_RENDER_MODE_PARTIAL);
  lv_indev_t *in = lv_indev_create();
  lv_indev_set_type(in, LV_INDEV_TYPE_POINTER);
  lv_indev_set_read_cb(in, readTouch);

  if (ok) backlight(100);
  Serial.printf("[board] ESP32-P4 panel set-up done, internal free %u, psram free %u\n", (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
  return ok;
}

void backlight(int pct) {
  pct = std::min(std::max(pct, 0), 100);
  // 10-bit PWM, on = high. Keep a floor so "dim" never looks like "off".
  uint32_t duty = pct == 0 ? 0 : 40 + (uint32_t)(1023 - 40) * pct / 100;
  ledcWrite(PIN_BL_PWM, duty);
}

void beep(int) {}  // no buzzer on this panel (it has a speaker amplifier, not used yet)
void loop() {}

bool touchHeld() {
  for (int i = 0; i < 3; i++) {
    tpPoll();
    delay(15);
  }
  return tpDown;
}

}  // namespace board
#endif  // CONFIG_IDF_TARGET_ESP32P4
