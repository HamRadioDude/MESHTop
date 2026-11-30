#include "tiles.h"

#include <mutex>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>

#define LODEPNG_NO_COMPILE_CPP  // the C API only (its C++ wrappers clash inside LVGL's extern "C")
#include "lvgl.h"
extern "C" {
#include "src/libs/lodepng/lodepng.h"
#include "src/libs/tjpgd/tjpgd.h"
}
#if defined(ESP_PLATFORM)
#include <miniz.h>  // the ESP32-S3's built-in (ROM) inflate: writes into our buffer, allocates nothing
#endif

namespace st {

// ---------------------------------------------------------------- decoding
// The fallback: LVGL's lodepng, for the rare PNG kinds the fast decoder below leaves out (16-bit, interlaced).
// It needs up to ~800 KB of PSRAM in big pieces per tile, so a busy panel can fail it for lack of memory.
static Decode decodePngLodepng(const uint8_t *data, size_t len, uint8_t *rgb) {
  unsigned char *out = nullptr;
  unsigned w = 0, h = 0;
  Decode res = Decode::Bad;
  // LVGL's lodepng hands back an lv_draw_buf_t. Its header says ARGB8888 with a 1024-byte stride, but
  // decode24 fills it with packed RGB888 rows of 768 bytes: ignore the header and copy it straight.
  unsigned err = lodepng_decode24(&out, &w, &h, data, len);
  if (err == 0 && out && w == 256 && h == 256) {
    lv_draw_buf_t *b = (lv_draw_buf_t *)out;
    if (b->data && b->data_size >= 256 * 256 * 3) {
      memcpy(rgb, b->data, 256 * 256 * 3);
      res = Decode::Ok;
    }
  } else if (err == 83) {
    res = Decode::NoMem;  // lodepng's "memory allocation failed"
  } else if (err == 0) {
    res = Decode::Unsupported;  // a picture, but not 256 x 256
  }
  if (out) lv_draw_buf_destroy((lv_draw_buf_t *)out);
  return res;
}

static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }

// The PNG decoder for map tiles: 256 x 256, 8-bit RGB / RGBA / grey / grey+alpha, or 1..8-bit palette / grey,
// not interlaced (every OSM, CARTO and make-map-pack tile). Its work areas are taken once and kept, so decoding
// a tile needs no new memory: a panel whose PSRAM is broken into small pieces still decodes, and a failure
// really means the file is damaged.
// The caller's buffer (TILE_WORK_BYTES) holds the inflated rows first and the RGB picture after: one
// buffer, not two (v3.1.26: the second one cost 263 KB of PSRAM for good).
static const size_t RAW_MAX = TILE_WORK_BYTES;
#if defined(ESP_PLATFORM)
static tinfl_decompressor *infl = nullptr;
#endif

static Decode decodePng(const uint8_t *data, size_t len, uint8_t *rgb) {
  static const uint8_t SIG[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
  if (len < 8 + 25 || memcmp(data, SIG, 8)) return Decode::Bad;
  if (be32(data + 8) != 13 || memcmp(data + 12, "IHDR", 4)) return Decode::Bad;
  const uint8_t *ih = data + 16;
  uint32_t w = be32(ih), h = be32(ih + 4);
  int depth = ih[8], type = ih[9], interlace = ih[12];
  int ch = type == 0 ? 1 : type == 2 ? 3 : type == 3 ? 1 : type == 4 ? 2 : type == 6 ? 4 : 0;
  bool fits = ch && w == 256 && h == 256 && interlace == 0 &&
              (depth == 8 || ((type == 0 || type == 3) && (depth == 1 || depth == 2 || depth == 4)));
  if (!fits) return decodePngLodepng(data, len, rgb);

  uint8_t *rawBuf = rgb;
#if defined(ESP_PLATFORM)
  if (!infl) infl = (tinfl_decompressor *)extMalloc(sizeof(tinfl_decompressor));
  if (!infl) return Decode::NoMem;
#endif

  const size_t rowBytes = (256 * ch * depth + 7) / 8, stride = rowBytes + 1, want = stride * 256;
  uint8_t pal[256 * 3] = {0};
  bool done = false, sawEnd = false;
  size_t produced = 0;
#if defined(ESP_PLATFORM)
  tinfl_init(infl);
#else
  std::vector<uint8_t> idat;  // the desktop builds use lodepng's inflate (no ROM there)
#endif
  for (size_t pos = 8; pos + 12 <= len;) {
    uint32_t n = be32(data + pos);
    const uint8_t *type4 = data + pos + 4, *d = data + pos + 8;
    if (n > len || pos + 12 + n > len) return Decode::Bad;  // cut short: a half-written file
    if (!memcmp(type4, "PLTE", 4)) {
      memcpy(pal, d, std::min<size_t>(n, sizeof pal));
    } else if (!memcmp(type4, "IDAT", 4)) {
#if defined(ESP_PLATFORM)
      size_t left = n;
      while (left && !done) {
        size_t inSz = left, outSz = RAW_MAX - produced;
        tinfl_status st = tinfl_decompress(infl, d, &inSz, rawBuf, rawBuf + produced, &outSz,
                                           TINFL_FLAG_PARSE_ZLIB_HEADER | TINFL_FLAG_HAS_MORE_INPUT |
                                               TINFL_FLAG_USING_NON_WRAPPING_OUTPUT_BUF);
        produced += outSz;
        d += inSz;
        left -= inSz;
        if (st == TINFL_STATUS_DONE) done = true;
        else if (st != TINFL_STATUS_NEEDS_MORE_INPUT) return Decode::Bad;  // corrupt, or more than a tile holds
        else if (!inSz && !outSz && left) return Decode::Bad;  // stuck: never spin
      }
#else
      idat.insert(idat.end(), d, d + n);
#endif
    } else if (!memcmp(type4, "IEND", 4)) {
      sawEnd = true;
      break;
    }
    pos += 12 + n;
  }
  if (!sawEnd) return Decode::Bad;  // no end marker: cut short
#if !defined(ESP_PLATFORM)
  if (idat.size() > 2) {
    unsigned char *o = nullptr;
    size_t on = 0;
    unsigned err = lodepng_inflate(&o, &on, idat.data() + 2, idat.size() - 2, &lodepng_default_decompress_settings);
    if (!err && o && on <= RAW_MAX) {
      memcpy(rawBuf, o, on);
      produced = on;
      done = true;
    }
    if (o) lv_free(o);
  }
#endif
  if (!done || produced != want) return Decode::Bad;

  // undo the per-row filters, in place (each row's "above" is the row before, already undone)
  const int bpp = std::max(1, ch * depth / 8);
  for (int y = 0; y < 256; y++) {
    uint8_t *row = rawBuf + y * stride, f = row[0], *r = row + 1;
    const uint8_t *up = y ? rawBuf + (y - 1) * stride + 1 : nullptr;
    switch (f) {
      case 0:
        break;
      case 1:
        for (size_t i = bpp; i < rowBytes; i++) r[i] += r[i - bpp];
        break;
      case 2:
        if (up)
          for (size_t i = 0; i < rowBytes; i++) r[i] += up[i];
        break;
      case 3:
        for (size_t i = 0; i < rowBytes; i++) r[i] += ((i >= (size_t)bpp ? r[i - bpp] : 0) + (up ? up[i] : 0)) >> 1;
        break;
      case 4:
        for (size_t i = 0; i < rowBytes; i++) {
          int a = i >= (size_t)bpp ? r[i - bpp] : 0, b = up ? up[i] : 0, c = (up && i >= (size_t)bpp) ? up[i - bpp] : 0;
          int p = a + b - c, pa = abs(p - a), pb = abs(p - b), pc = abs(p - c);
          r[i] += (pa <= pb && pa <= pc) ? a : pb <= pc ? b : c;
        }
        break;
      default:
        return Decode::Bad;
    }
  }

  // rows -> RGB888, in the same buffer (alpha dropped, the same as the lodepng path).
  // 3 and 4 bytes a pixel shrink: go forwards, the write never catches up with the read.
  // 1 or 2 bytes a pixel (or less) grow: go backwards, the write never reaches what is still to be read.
  if (type == 2 || type == 6) {
    for (int y = 0; y < 256; y++) {
      const uint8_t *r = rawBuf + y * stride + 1;
      uint8_t *o = rgb + y * 256 * 3;
      for (int x = 0; x < 256; x++, o += 3, r += ch) {
        uint8_t c0 = r[0], c1 = r[1], c2 = r[2];
        o[0] = c0, o[1] = c1, o[2] = c2;
      }
    }
  } else {
    for (int y = 255; y >= 0; y--) {
      const uint8_t *r = rawBuf + y * stride + 1;
      for (int x = 255; x >= 0; x--) {
        uint8_t *o = rgb + (y * 256 + x) * 3;
        if (type == 4) {
          uint8_t g = r[x * 2];
          o[0] = o[1] = o[2] = g;
        } else {  // 0 grey or 3 palette, 1..8 bits a pixel
          int v = depth == 8 ? r[x] : (r[x * depth / 8] >> (8 - depth - (x * depth) % 8)) & ((1 << depth) - 1);
          if (type == 3) {
            o[0] = pal[v * 3], o[1] = pal[v * 3 + 1], o[2] = pal[v * 3 + 2];
          } else {
            uint8_t g = depth == 8 ? v : (uint8_t)(v * 255 / ((1 << depth) - 1));
            o[0] = o[1] = o[2] = g;
          }
        }
      }
    }
  }
  return Decode::Ok;
}

struct JpgCtx {
  const uint8_t *src;
  size_t len, pos;
  uint8_t *rgb;
};
static size_t jpgIn(JDEC *jd, uint8_t *buf, size_t n) {
  JpgCtx *c = (JpgCtx *)jd->device;
  n = std::min(n, c->len - c->pos);
  if (buf) memcpy(buf, c->src + c->pos, n);
  c->pos += n;
  return n;
}
// LVGL's copy of TJpgDec hands out blocks in B, G, R order (LVGL's own byte order): swap to R, G, B.
static int jpgOut(JDEC *jd, void *bitmap, JRECT *r) {
  JpgCtx *c = (JpgCtx *)jd->device;
  const uint8_t *s = (const uint8_t *)bitmap;
  int w = r->right - r->left + 1;
  for (int y = r->top; y <= r->bottom && y < 256; y++, s += w * 3) {
    if (r->left >= 256) continue;
    uint8_t *d = c->rgb + (y * 256 + r->left) * 3;
    for (int x = 0, n = std::min(w, 256 - (int)r->left); x < n; x++) {
      d[x * 3] = s[x * 3 + 2];
      d[x * 3 + 1] = s[x * 3 + 1];
      d[x * 3 + 2] = s[x * 3];
    }
  }
  return 1;
}
static Decode decodeJpeg(const uint8_t *data, size_t len, uint8_t *rgb) {
  static void *pool = nullptr;  // TJpgDec's work area, kept for the next tile
  const size_t POOL = 5120;
  if (!pool) pool = extMalloc(POOL);
  if (!pool) return Decode::NoMem;
  JDEC jd;
  JpgCtx c = {data, len, 0, rgb};
  JRESULT r = jd_prepare(&jd, jpgIn, pool, POOL, &c);
  if (r == JDR_OK && (jd.width != 256 || jd.height != 256)) return Decode::Unsupported;
  if (r == JDR_OK) r = jd_decomp(&jd, jpgOut, 0);
  if (r == JDR_OK) return Decode::Ok;
  // ran out of file, or garbled: damaged. Anything else (progressive JPEG, say) is a kind it can't read.
  return r == JDR_INP || r == JDR_FMT1 ? Decode::Bad : Decode::Unsupported;
}

bool decodeTileRGB(const uint8_t *data, size_t len, uint8_t *rgb, Decode *why) {
  Decode d = Decode::Bad;
  if (data && len >= 8 && rgb) {
    static std::mutex mtx;  // the decoders keep shared work areas; the card worker and the network task both decode
    std::lock_guard<std::mutex> g(mtx);
    if (data[0] == 0x89 && data[1] == 'P') d = decodePng(data, len, rgb);
    else if (data[0] == 0xFF && data[1] == 0xD8) d = decodeJpeg(data, len, rgb);  // also JPEGs saved as .png
  }
  if (why) *why = d;
  return d == Decode::Ok;
}

int tileBrightness(const uint8_t *rgb) {
  uint32_t sum = 0, n = 0;
  for (int i = 0; i < 256 * 256; i += 61, n++) sum += (rgb[i * 3] * 3 + rgb[i * 3 + 1] * 6 + rgb[i * 3 + 2]) / 10;
  return n ? (int)(sum / n) : 0;
}

bool gunzip(const uint8_t *in, size_t n, std::vector<uint8_t> &out) {
  if (n < 18 || in[0] != 0x1F || in[1] != 0x8B || in[2] != 8) return false;
  uint8_t fl = in[3];
  size_t i = 10;
  if (fl & 4) {  // FEXTRA
    if (i + 2 > n) return false;
    i += 2 + (in[i] | in[i + 1] << 8);
  }
  if (fl & 8)  // FNAME
    while (i < n && in[i++]) {
    }
  if (fl & 16)  // FCOMMENT
    while (i < n && in[i++]) {
    }
  if (fl & 2) i += 2;  // FHCRC
  if (i + 8 > n) return false;
  unsigned char *o = nullptr;
  size_t on = 0;
  unsigned err = lodepng_inflate(&o, &on, in + i, n - i - 8, &lodepng_default_decompress_settings);
  if (!err && o) out.assign(o, o + on);
  if (o) lv_free(o);
  return !err;
}

// ---------------------------------------------------------------- PMTiles v3
static uint64_t le64(const uint8_t *p) {
  uint64_t v = 0;
  for (int i = 7; i >= 0; i--) v = v << 8 | p[i];
  return v;
}
static int32_t le32s(const uint8_t *p) { return (int32_t)((uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24); }
static bool varint(const uint8_t *&p, const uint8_t *end, uint64_t &v) {
  v = 0;
  for (int shift = 0; p < end && shift < 64; shift += 7) {
    uint8_t b = *p++;
    v |= (uint64_t)(b & 0x7F) << shift;
    if (!(b & 0x80)) return true;
  }
  return false;
}

uint64_t PmTiles::tileId(int z, uint32_t x, uint32_t y) {
  uint64_t acc = (((uint64_t)1 << (2 * z)) - 1) / 3;  // tiles in all lower zooms
  uint64_t d = 0;
  for (uint64_t s = ((uint64_t)1 << z) / 2; s > 0; s /= 2) {
    uint64_t rx = (x & s) ? 1 : 0, ry = (y & s) ? 1 : 0;
    d += s * s * ((3 * rx) ^ ry);
    if (ry == 0) {  // rotate the quadrant
      if (rx == 1) {
        x = (uint32_t)(s - 1 - x);
        y = (uint32_t)(s - 1 - y);
      }
      std::swap(x, y);
    }
  }
  return acc + d;
}

bool PmTiles::readDir(uint64_t off, uint64_t len, Dir &d) {
  if (len == 0 || len > 4 * 1024 * 1024) return false;
  std::vector<uint8_t, ExtAlloc<uint8_t>> raw(len);
  if (!read(off, (uint32_t)len, raw.data())) return false;
  std::vector<uint8_t> plain;
  const uint8_t *p, *end;
  if (internalComp_ == 2) {
    if (!gunzip(raw.data(), raw.size(), plain)) return false;
    p = plain.data();
    end = p + plain.size();
  } else if (internalComp_ == 1 || internalComp_ == 0) {
    p = raw.data();
    end = p + raw.size();
  } else return false;  // brotli / zstd: not on a microcontroller
  uint64_t n, v;
  if (!varint(p, end, n) || n > 2000000) return false;
  d.assign(n, Entry{0, 0, 0, 0});
  uint64_t last = 0;
  for (uint64_t i = 0; i < n; i++) {
    if (!varint(p, end, v)) return false;
    last += v;
    d[i].id = last;
  }
  for (uint64_t i = 0; i < n; i++) {
    if (!varint(p, end, v)) return false;
    d[i].run = (uint32_t)v;
  }
  for (uint64_t i = 0; i < n; i++) {
    if (!varint(p, end, v)) return false;
    d[i].len = (uint32_t)v;
  }
  for (uint64_t i = 0; i < n; i++) {
    if (!varint(p, end, v)) return false;
    d[i].off = (v == 0 && i > 0) ? d[i - 1].off + d[i - 1].len : v - 1;
  }
  return true;
}

const PmTiles::Entry *PmTiles::find(const Dir &d, uint64_t id) {
  // the last entry whose id <= the one we want
  auto it = std::upper_bound(d.begin(), d.end(), id, [](uint64_t v, const Entry &e) { return v < e.id; });
  if (it == d.begin()) return nullptr;
  const Entry &e = *(it - 1);
  if (e.run == 0) return &e;               // a leaf directory covers it
  if (id - e.id < e.run) return &e;        // a run of identical tiles (e.g. open water)
  return nullptr;
}

bool PmTiles::open() {
  uint8_t h[127];
  if (!read || !read(0, sizeof h, h)) {
    error = "can't read the file";
    return false;
  }
  if (memcmp(h, "PMTiles", 7) != 0 || h[7] != 3) {
    error = "not a PMTiles v3 archive";
    return false;
  }
  uint64_t rootOff = le64(h + 8), rootLen = le64(h + 16);
  leafOff_ = le64(h + 40);
  dataOff_ = le64(h + 56);
  bytes = dataOff_ + le64(h + 64);
  tiles = le64(h + 72);
  internalComp_ = h[97];
  tileComp_ = h[98];
  tileType = h[99];
  minZoom = h[100];
  maxZoom = h[101];
  minLon = le32s(h + 102) / 1e7;
  minLat = le32s(h + 106) / 1e7;
  maxLon = le32s(h + 110) / 1e7;
  maxLat = le32s(h + 114) / 1e7;
  if (tileType != 2 && tileType != 3) {
    error = tileType == 1 ? "vector tiles (only PNG or JPEG pictures can be shown)" : "tiles aren't PNG or JPEG";
    return false;
  }
  if (!readDir(rootOff, rootLen, root_)) {
    error = "can't read its directory";
    return false;
  }
  return true;
}

bool PmTiles::covers(int z, uint32_t x, uint32_t y) const {
  if (z < minZoom || z > maxZoom) return false;
  double n = std::pow(2.0, z);
  double lon0 = x / n * 360 - 180, lon1 = (x + 1) / n * 360 - 180;
  double lat0 = std::atan(std::sinh(M_PI * (1 - 2 * (y + 1) / n))) * 180 / M_PI;  // south edge
  double lat1 = std::atan(std::sinh(M_PI * (1 - 2 * y / n))) * 180 / M_PI;        // north edge
  return lon1 >= minLon && lon0 <= maxLon && lat1 >= minLat && lat0 <= maxLat;
}

bool PmTiles::get(int z, uint32_t x, uint32_t y, std::vector<uint8_t> &tile) {
  // only the zoom range: packs often hold tiles reaching past the bounds in their header
  if (z < minZoom || z > maxZoom) return false;
  uint64_t id = tileId(z, x, y);
  const Dir *dir = &root_;
  for (int depth = 0; depth < 4; depth++) {
    const Entry *e = find(*dir, id);
    if (!e) return false;
    if (e->run > 0) {
      if (e->len == 0 || e->len > 1024 * 1024) return false;
      std::vector<uint8_t> raw(e->len);
      if (!read(dataOff_ + e->off, e->len, raw.data())) return false;
      if (tileComp_ == 2) return gunzip(raw.data(), raw.size(), tile);
      tile.swap(raw);
      return true;
    }
    // a leaf directory: reuse it if it was read lately
    uint64_t off = leafOff_ + e->off;
    Leaf *l = nullptr;
    for (auto &c : leaves_)
      if (c.off == off) l = &c;
    if (!l) {
      if (leaves_.size() < 4) leaves_.emplace_back();
      l = &leaves_[0];
      for (auto &c : leaves_)
        if (c.used < l->used) l = &c;  // the least recently used one
      l->off = 0;
      if (!readDir(off, e->len, l->dir)) return false;
      l->off = off;
    }
    l->used = ++useCtr_;
    dir = &l->dir;
  }
  return false;
}

}  // namespace st
