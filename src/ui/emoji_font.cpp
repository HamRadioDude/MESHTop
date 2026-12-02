// Colour emoji as an LVGL font. It sits behind each text font as its "fallback", so a label draws an emoji
// wherever its text has one, with no change to the screens themselves. The pictures are in emoji_data.c, made
// by tools/make_emoji.py from Noto Color Emoji (SIL Open Font License 1.1, see licenses/).
//
// A picture is handed to LVGL as a small image: LVGL's "image glyph" path, which is why lv_conf.h has
// LV_USE_IMGFONT on. The few one-ink signs ((c), the heavy tick, spades...) are handed over as ordinary glyph
// masks, so they take the colour of the text around them. LVGL draws one glyph completely before it asks for
// the next and the panel draws from a single thread, so one shared scratch picture is enough. It comes from
// LVGL's heap (the panel's big memory) the first time an emoji is drawn; the pictures themselves stay in flash.
#include "fonts.h"

#include "core/emoji_ranges.h"
#include "emoji_data.h"

namespace {

struct Glyph {
  int w, h, ofsY, colours;
  const uint8_t *palette, *pixels;
};

bool locate(const emoji_set_t *s, uint32_t cp, Glyph &g) {
  int lo = 0, hi = EMOJI_COUNT - 1;
  while (lo <= hi) {
    int mid = (lo + hi) / 2;
    if (cp < emoji_cps[mid]) hi = mid - 1;
    else if (cp > emoji_cps[mid]) lo = mid + 1;
    else {
      const uint8_t *p = s->blob + s->ofs[mid];
      g.w = p[0];
      g.h = p[1];
      g.ofsY = (int8_t)p[2];
      g.colours = p[3];
      g.palette = p + 4;
      g.pixels = p + 4 + 2 * g.colours;
      return g.w > 0 && g.h > 0 && g.w <= EMOJI_MAX_W && g.h <= EMOJI_MAX_H && g.colours <= 16;
    }
  }
  return false;
}

bool glyphDsc(const lv_font_t *font, lv_font_glyph_dsc_t *d, uint32_t letter, uint32_t) {
  d->glyph_index = 0;
  d->entry = nullptr;
  d->is_placeholder = 0;
  d->ofs_x = 0;
  d->ofs_y = 0;
  if (st::isEmojiModifier(letter)) {  // joiners, variation selectors, skin tones: no room, nothing drawn
    d->adv_w = d->box_w = d->box_h = 0;
    d->format = LV_FONT_GLYPH_FORMAT_A8;
    return true;
  }
  Glyph g;
  if (!locate((const emoji_set_t *)font->dsc, letter, g)) return false;
  d->box_w = (uint16_t)g.w;
  d->box_h = (uint16_t)g.h;
  d->adv_w = (uint16_t)(g.w + 2);
  d->ofs_x = 1;
  d->ofs_y = (int16_t)g.ofsY;
  d->format = g.colours ? LV_FONT_GLYPH_FORMAT_IMAGE : LV_FONT_GLYPH_FORMAT_A8;
  return true;
}

uint32_t *scratch = nullptr;  // one picture, ARGB8888, EMOJI_MAX_W x EMOJI_MAX_H
lv_image_dsc_t scratchImage;

const void *glyphBitmap(lv_font_glyph_dsc_t *d, uint32_t letter, lv_draw_buf_t *buf) {
  Glyph g;
  if (!d->resolved_font || !locate((const emoji_set_t *)d->resolved_font->dsc, letter, g)) return nullptr;
  int n = g.w * g.h;
  if (!g.colours) {  // one ink: an 8-bit mask in the buffer LVGL made for this glyph
    if (!buf || !buf->data) return nullptr;
    uint32_t stride = buf->header.stride;
    for (int y = 0; y < g.h; y++)
      for (int x = 0; x < g.w; x++) buf->data[y * stride + x] = (uint8_t)((g.pixels[y * g.w + x] >> 4) * 17);
    return buf;
  }
  if (!scratch) scratch = (uint32_t *)lv_malloc(EMOJI_MAX_W * EMOJI_MAX_H * sizeof(uint32_t));
  if (!scratch) return nullptr;  // no memory: LVGL draws its empty box instead
  uint32_t pal[16] = {0};
  for (int i = 0; i < g.colours; i++) {
    uint32_t c = g.palette[2 * i] | ((uint32_t)g.palette[2 * i + 1] << 8);  // RGB565
    uint32_t r = (c >> 11) & 31, gr = (c >> 5) & 63, b = c & 31;
    pal[i] = (((r << 3) | (r >> 2)) << 16) | (((gr << 2) | (gr >> 4)) << 8) | ((b << 3) | (b >> 2));
  }
  for (int i = 0; i < n; i++) {
    uint8_t v = g.pixels[i];
    scratch[i] = ((uint32_t)((v >> 4) * 17) << 24) | pal[v & 15];
  }
  scratchImage.header.magic = LV_IMAGE_HEADER_MAGIC;
  scratchImage.header.cf = LV_COLOR_FORMAT_ARGB8888;
  scratchImage.header.flags = 0;
  scratchImage.header.w = (uint32_t)g.w;
  scratchImage.header.h = (uint32_t)g.h;
  scratchImage.header.stride = (uint32_t)g.w * 4;
  scratchImage.data = (const uint8_t *)scratch;
  scratchImage.data_size = (uint32_t)n * 4;
  return &scratchImage;
}

lv_font_t emojiFont(const emoji_set_t *s) {
  lv_font_t f = {};
  f.get_glyph_dsc = glyphDsc;
  f.get_glyph_bitmap = glyphBitmap;
  f.line_height = s->px;
  f.base_line = s->drop;
  f.subpx = LV_FONT_SUBPX_NONE;
  f.kerning = LV_FONT_KERNING_NONE;
  f.dsc = s;
  return f;
}

lv_font_t withEmoji(const lv_font_t &text, const lv_font_t *emoji) {
  lv_font_t f = text;
  f.fallback = emoji;
  return f;
}

// 15-pixel pictures fit the lines of 12 and 14 pixel text; 18-pixel pictures fit 16 pixel text exactly and
// sit at about capital-letter height in the larger sizes.
const lv_font_t emojiSmall = emojiFont(&emoji_sets[0]);
const lv_font_t emojiLarge = emojiFont(&emoji_sets[1]);

}  // namespace

namespace ui {

const lv_font_t font12 = withEmoji(lv_font_montserrat_12, &emojiSmall);
const lv_font_t font14 = withEmoji(lv_font_montserrat_14, &emojiSmall);
const lv_font_t font16 = withEmoji(lv_font_montserrat_16, &emojiLarge);
const lv_font_t font18 = withEmoji(lv_font_montserrat_18, &emojiLarge);
const lv_font_t font20 = withEmoji(lv_font_montserrat_20, &emojiLarge);
const lv_font_t font24 = withEmoji(lv_font_montserrat_24, &emojiLarge);
const lv_font_t font28 = withEmoji(lv_font_montserrat_28, &emojiLarge);

bool emojiInfo(uint32_t cp, int textPx, int *w, int *h, bool *colour) {
  Glyph g;
  if (!locate(&emoji_sets[textPx <= 14 ? 0 : 1], cp, g)) return false;
  if (w) *w = g.w;
  if (h) *h = g.h;
  if (colour) *colour = g.colours > 0;
  return true;
}

}  // namespace ui
