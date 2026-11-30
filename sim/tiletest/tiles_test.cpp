// Checks src/core/tiles.cpp against fixtures written by the reference PMTiles library
// (tiletest/make_fixtures.py): Hilbert tile ids, directory and leaf walking, tile bytes, gzip,
// PNG/JPEG decoding and dark-pack detection.   make -C sim tiles-test
#include <cstdio>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "core/tiles.h"
#include "lvgl.h"
#define LODEPNG_NO_COMPILE_CPP
extern "C" {
#include "src/libs/lodepng/lodepng.h"
}

static int fails = 0;
static void check(bool ok, const std::string &what) {
  printf("%s %s\n", ok ? "PASS" : "FAIL", what.c_str());
  fails += !ok;
}
static std::vector<uint8_t> slurp(const std::string &p) {
  std::ifstream f(p, std::ios::binary);
  return std::vector<uint8_t>((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}
static bool openPack(st::PmTiles &pm, const std::string &path, FILE *&fp) {
  fp = fopen(path.c_str(), "rb");
  if (!fp) return false;
  pm.read = [fp](uint64_t off, uint32_t len, uint8_t *dst) {
    return fseeko(fp, (off_t)off, SEEK_SET) == 0 && fread(dst, 1, len, fp) == len;
  };
  return pm.open();
}

int main() {
  lv_init();
  const std::string D = "tiletest/out/";
  {  // Hilbert ids match the reference over zooms 0..16
    std::ifstream f(D + "ids.txt");
    int z, n = 0, bad = 0;
    uint32_t x, y;
    unsigned long long id;
    while (f >> z >> x >> y >> id) {
      n++;
      if (st::PmTiles::tileId(z, x, y) != id) bad++;
    }
    check(n > 900 && bad == 0, "tile ids match the PMTiles reference (" + std::to_string(n) + " tiles, " + std::to_string(bad) + " wrong)");
  }
  {  // gzip
    std::vector<uint8_t> gz = slurp(D + "blob.gz"), raw = slurp(D + "blob.raw"), out;
    check(st::gunzip(gz.data(), gz.size(), out) && out == raw, "gzip decompresses");
  }
  {  // a file cut short (half-written by a crash) is "damaged"; nothing else may be called that
    std::vector<uint8_t> in = slurp(D + "pix_rgb.png");
    static uint8_t px[st::TILE_WORK_BYTES];
    int wrong = 0;
    for (size_t cut : {in.size() - 1, in.size() - 12, in.size() / 2, (size_t)40}) {
      st::Decode why = st::Decode::Ok;
      bool ok = st::decodeTileRGB(in.data(), cut, px, &why);
      if (ok || why != st::Decode::Bad) wrong++;
    }
    std::vector<uint8_t> j = slurp(D + "pix_jpg.jpg");
    st::Decode why = st::Decode::Ok;
    if (st::decodeTileRGB(j.data(), j.size() / 2, px, &why) || why != st::Decode::Bad) wrong++;
    check(wrong == 0, "files cut short are reported as damaged (" + std::to_string(wrong) + " wrong)");
    why = st::Decode::Bad;
    check(st::decodeTileRGB(in.data(), in.size(), px, &why) && why == st::Decode::Ok, "an intact file is reported as fine");
  }
  // big / jpg / dark: from the reference library. mappack / mappack-dark: made by tools/mappack
  // (make-map-pack.mjs, light and dark styles), when tools/mappack/test/run-test.sh has been run.
  {  // decoded pixels match PIL's, for every PNG colour type and a JPEG
    static uint8_t px[st::TILE_WORK_BYTES];
    for (const char *k : {"rgb", "pal", "rgba", "gray", "jpg", "pal1", "pal2", "pal4", "gray1", "gray2", "gray4"}) {
      std::string f = D + "pix_" + k + (std::string(k) == "jpg" ? ".jpg" : ".png");
      std::ifstream a(f, std::ios::binary), b(D + "pix_" + k + ".rgb", std::ios::binary);
      std::vector<uint8_t> in((std::istreambuf_iterator<char>(a)), {}), ref((std::istreambuf_iterator<char>(b)), {});
      bool dec = !in.empty() && ref.size() == (size_t)(256 * 256 * 3) && st::decodeTileRGB(in.data(), in.size(), px);
      long diff = 0;
      int worst = 0;
      for (size_t i = 0; dec && i < (size_t)(256 * 256 * 3); i++) {
        int d = abs((int)px[i] - (int)ref[i]);
        diff += d;
        worst = std::max(worst, d);
      }
      double mean = dec ? (double)diff / (size_t)(256 * 256 * 3) : 999;
      bool jpeg = std::string(k) == "jpg";
      check(dec && (jpeg ? mean < 4 : worst == 0), std::string("pixels of a ") + k + " tile match the reference (mean diff " +
                                                       std::to_string(mean).substr(0, 5) + ", worst " + std::to_string(worst) + ")");
    }
  }
  // writer-big: tools/mappack's pack writer at full Chicago size (leaf directories, repeated tiles).
  for (const char *name : {"big", "jpg", "dark", "mappack", "mappack-dark", "writer-big"}) {
    bool made = std::string(name).rfind("mappack", 0) == 0, writer = std::string(name) == "writer-big";
    if ((made || writer) && !std::ifstream(D + name + ".pmtiles")) {
      printf("SKIP %s.pmtiles (run tools/mappack/test/run-test.sh to make it)\n", name);
      continue;
    }
    st::PmTiles pm;
    FILE *fp = nullptr;
    bool opened = openPack(pm, D + name + ".pmtiles", fp);
    check(opened, std::string(name) + ".pmtiles opens (" + (opened ? std::to_string(pm.tiles) + " tiles, z" + std::to_string(pm.minZoom) + "-" + std::to_string(pm.maxZoom) : pm.error) + ")");
    if (!opened) continue;
    std::ifstream ex(D + name + ".expect");
    std::string line;
    int ok = 0, n = 0, missOk = 0, missN = 0;
    while (std::getline(ex, line)) {
      std::istringstream ss(line);
      int z;
      uint32_t x, y;
      unsigned long long id;
      std::string file;
      ss >> z >> x >> y >> id >> file;
      std::vector<uint8_t> got;
      bool found = pm.get(z, x, y, got);
      if (file == "-") {
        missN++;
        missOk += !found;
      } else {
        n++;
        std::vector<uint8_t> want = slurp("tiletest/" + file);
        bool same = found && got == want;
        ok += same;
        if (!same && n - ok <= 3)
          printf("  %s z%d/%u/%u: %s, got %zu bytes, want %zu\n", name, z, x, y, found ? "found" : "not found", got.size(), want.size());
      }
    }
    check(n > 0 && ok == n, std::string(name) + ": tiles read back byte for byte (" + std::to_string(ok) + "/" + std::to_string(n) + ")");
    check(missOk == missN, std::string(name) + ": tiles not in the pack aren't found");
    if (writer) {  // not pictures, just bytes
      fclose(fp);
      continue;
    }
    if (made) {  // every tile decodes, and the panel tells the dark style from the light one
      static uint8_t px[st::TILE_WORK_BYTES];
      std::ifstream ex2(D + name + ".expect");
      int dec = 0, total = 0, darkN = 0, same = 0;
      while (std::getline(ex2, line)) {
        std::istringstream ss(line);
        int z;
        uint32_t x, y;
        unsigned long long id;
        std::string file;
        ss >> z >> x >> y >> id >> file;
        std::vector<uint8_t> got;
        if (file == "-" || !pm.get(z, x, y, got)) continue;
        total++;
        if (st::decodeTileRGB(got.data(), got.size(), px)) {
          dec++;
          darkN += st::tileBrightness(px) < 100;
          // the same pixels as lodepng (the decoder used before 3.1.18)
          unsigned char *o = nullptr;
          unsigned w = 0, h = 0;
          if (lodepng_decode24(&o, &w, &h, got.data(), got.size()) == 0 && o) {
            same += !memcmp(((lv_draw_buf_t *)o)->data, px, (size_t)(256 * 256 * 3));
            lv_draw_buf_destroy((lv_draw_buf_t *)o);
          }
        }
      }
      bool wantDark = std::string(name) == "mappack-dark";
      check(total > 0 && dec == total, std::string(name) + ": every tile decodes (" + std::to_string(dec) + "/" + std::to_string(total) + ")");
      check(same == total, std::string(name) + ": pixels match lodepng exactly (" + std::to_string(same) + "/" + std::to_string(total) + ")");
      check(wantDark ? darkN == total : darkN == 0, std::string(name) + (wantDark ? ": all seen as dark (not darkened again at night)"
                                                                          : ": all seen as light (darkened at night)") +
                                                         " (" + std::to_string(darkN) + " dark of " + std::to_string(total) + ")");
      fclose(fp);
      continue;
    }
    // a real picture from it decodes; brightness tells a dark pack from a light one
    std::vector<uint8_t> t;
    static uint8_t rgb[st::TILE_WORK_BYTES];
    bool dec = pm.get(6, 16, 23, t) && st::decodeTileRGB(t.data(), t.size(), rgb);
    int br = dec ? st::tileBrightness(rgb) : -1;
    bool dark = std::string(name) == "dark";
    check(dec && (dark ? br < 100 : br > 150), std::string(name) + ": a tile decodes (" + (pm.tileType == 3 ? "JPEG" : "PNG") + ", brightness " + std::to_string(br) + ")");
    fclose(fp);
  }
  {  // not PMTiles
    std::string junk = D + "blob.raw";
    st::PmTiles pm;
    FILE *fp = nullptr;
    bool refused = !openPack(pm, junk, fp);
    check(refused && !pm.error.empty(), "a file that isn't PMTiles is refused (" + pm.error + ")");
    if (fp) fclose(fp);
  }
  printf("%s (%d failed)\n", fails ? "TILES TEST FAILED" : "TILES TEST OK", fails);
  return fails ? 1 : 0;
}
