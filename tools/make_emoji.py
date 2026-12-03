#!/usr/bin/env python3
"""Builds the panel's colour emoji tables from Google's Noto Color Emoji font.

    python3 tools/make_emoji.py /path/to/NotoColorEmoji.ttf

The font is at https://github.com/googlefonts/noto-emoji (fonts/NotoColorEmoji.ttf) and is under the
SIL Open Font License 1.1 (see licenses/NotoColorEmoji-OFL.txt). Needs Pillow and fontTools.

Writes
    src/ui/emoji_data.c    the pictures, 18 pixels high, packed
    src/ui/emoji_data.h
    src/core/emoji_ranges.h    which characters have a picture (used when text is prepared for the screen)

One size is stored. For 12 and 14 pixel text the panel scales a picture down to 15 pixels as it draws it
(small_picture() below is that arithmetic, and src/ui/emoji_font.cpp has the same). Why not two sizes, and why
packed: the CrowPanel 7" (ESP32-S3) runs with its program and constant data copied into PSRAM, so every byte of
these tables is PSRAM the map and the chats cannot use. Two unpacked sizes took 832 KB of the panel's 8 MB.

How one emoji is stored (src/ui/emoji_font.cpp reads this):
    byte 0  width in pixels          byte 1  height in pixels
    byte 2  rows from the text baseline up to the picture's bottom edge (signed; negative = hangs below)
    byte 3  number of colours, 1..16; 0 means "one ink": drawn in the colour of the text around it
    then    that many colours, RGB565, low byte first
    then    the pixels, packed. Unpacked they are width x height bytes: transparency (0..15) in the high half,
            colour number in the low half. Packed (pack() below) they are a stream of bits, first bit of a byte
            first: a 1 and 8 bits is one byte as it is; a 0, 6 bits (how far back, less 1) and 3 bits (how
            many, less 2) repeats bytes already written. Nothing is lost.

Options
    --sheet FILE    also save a picture of every emoji at both sizes, to look the result over
"""
import os
import sys
from PIL import Image, ImageDraw, ImageFont
from fontTools.ttLib import TTFont

INK, DROP = 18, 3            # stored: picture height in pixels, and rows below the text baseline. For 16 px text and up
SMALL = 15                   # 12 and 14 px text: the panel scales the stored picture to this height
BACK_BITS, RUN_BITS, RUN_MIN = 6, 3, 2   # the packing: see pack()
COLORS = 16                  # per emoji
PPEM = 109                   # the size of the pictures inside the font: a 136 x 128 cell
CELL_W, CELL_H = 136, 128
SRC, OX, OY = 124.0, 6.0, 2.0   # the square of that cell which is scaled onto the picture height
MARGIN = 24

# Never shown: they join or modify the emoji next to them. The panel's font treats them as zero width.
INVISIBLE = {0x200D, 0xFE0E, 0xFE0F, 0x20E3}


def invisible(cp):
    return cp in INVISIBLE or 0x1F3FB <= cp <= 0x1F3FF or 0xE0000 <= cp <= 0xE007F


# Signs that Noto draws in plain dark grey: (c) (R) TM, the heavy tick, cross, plus, minus and divide, the loops,
# the wavy dash, spades, clubs and the two small black squares. On the night theme they would be hard to see,
# so they are stored as "one ink" and take the colour of the text around them, like a letter.
# (Black objects such as the black heart or the black circle stay as pictures: there the colour is the meaning.)
ONE_INK = {0x00A9, 0x00AE, 0x2122, 0x2714, 0x2716, 0x2795, 0x2796, 0x2797, 0x27B0, 0x27BF, 0x3030,
           0x2660, 0x2663, 0x25AA, 0x25FE}


def private_use(cp):
    """The font also answers to some private-use numbers (old phone-carrier emoji). Nobody sends those."""
    return 0xE000 <= cp <= 0xF8FF or cp >= 0xF0000


class Source:
    def __init__(self, path):
        self.font = ImageFont.truetype(path, PPEM, layout_engine=ImageFont.Layout.BASIC)
        t = TTFont(path, lazy=True)
        if 'CBDT' not in t:
            sys.exit('This needs the bitmap (CBDT) build of Noto Color Emoji: fonts/NotoColorEmoji.ttf')
        self.cmap = t.getBestCmap()
        self.version = next((r.toUnicode() for r in t['name'].names if r.nameID == 5), '?')
        self.copyright = next((r.toUnicode() for r in t['name'].names if r.nameID == 0), 'Copyright Google Inc.')
        self.cache = {}

    def cell(self, cp):
        if cp not in self.cache:
            im = Image.new('RGBA', (CELL_W + 2 * MARGIN, CELL_H + 2 * MARGIN), (0, 0, 0, 0))
            ImageDraw.Draw(im).text((MARGIN, MARGIN), chr(cp), font=self.font, embedded_color=True)
            self.cache[cp] = im
        return self.cache[cp]


def make_glyph(src, cp, ink, drop):
    """Scale one emoji to `ink` pixels high and reduce it to COLORS colours. Returns None if there is nothing to draw."""
    u = SRC / ink     # font pixels per panel pixel
    # two panel pixels of room left and right; top and bottom are cut at the box so nothing leaves the text line
    box = (MARGIN + OX - 2 * u, MARGIN + OY, MARGIN + OX + SRC + 2 * u, MARGIN + OY + SRC)
    W = ink + 4
    small = src.cell(cp).resize((W, ink), Image.LANCZOS, box=box)
    px = list(small.get_flattened_data()) if hasattr(small, 'get_flattened_data') else list(small.getdata())
    a4 = [(p[3] * 15 + 127) // 255 for p in px]
    vis = [i for i, v in enumerate(a4) if v]
    if not vis:
        return None
    xs = [i % W for i in vis]
    ys = [i // W for i in vis]
    x0, x1, y0, y1 = min(xs), max(xs) + 1, min(ys), max(ys) + 1
    one_ink = cp in ONE_INK
    g = dict(cp=cp, w=x1 - x0, h=y1 - y0, ofs_y=-drop + (ink - y1), one_ink=one_ink)
    if one_ink:
        cols = []
        index = lambda c: 0
    else:
        strong = [i for i in vis if a4[i] >= 6] or vis
        pal_src = Image.new('RGB', (len(strong), 1))
        pal_src.putdata([px[i][:3] for i in strong])
        q = pal_src.quantize(colors=COLORS, method=Image.Quantize.MEDIANCUT, kmeans=4, dither=Image.Dither.NONE)
        pal = q.getpalette()
        used = sorted(set(q.get_flattened_data() if hasattr(q, 'get_flattened_data') else q.getdata()))
        cols = []
        for i in used:
            r, gg, b = pal[i * 3:i * 3 + 3]
            c565 = ((r >> 3) << 11) | ((gg >> 2) << 5) | (b >> 3)
            if c565 not in cols:
                cols.append(c565)
        rgb = [(((c >> 11) << 3) | (c >> 13), (((c >> 5) & 63) << 2) | ((c >> 9) & 3), ((c & 31) << 3) | ((c >> 2) & 7)) for c in cols]
        memo = {}

        def index(c):
            if c not in memo:
                memo[c] = min(range(len(rgb)), key=lambda k: (rgb[k][0] - c[0]) ** 2 * 3 + (rgb[k][1] - c[1]) ** 2 * 4 + (rgb[k][2] - c[2]) ** 2 * 2)
            return memo[c]
    body = bytearray()
    for y in range(y0, y1):
        for x in range(x0, x1):
            i = y * W + x
            body.append((a4[i] << 4) | (index(px[i][:3]) if a4[i] else 0))
    g['cols'] = cols
    g['body'] = bytes(body)
    rec = bytearray([g['w'], g['h'], g['ofs_y'] & 0xFF, len(cols)])
    for c in cols:
        rec += bytes([c & 0xFF, c >> 8])
    packed = pack(g['body'])
    if unpack(packed, len(g['body'])) != g['body']:
        sys.exit('U+%X: the packed picture does not unpack to the original' % cp)
    g['rec_head'] = bytes(rec)
    g['rec'] = g['rec_head'] + packed
    return g


def c_array(name, ctype, values, per_line, fmt='%d'):
    out = ['const %s %s[] = {' % (ctype, name)]
    for i in range(0, len(values), per_line):
        out.append(','.join(fmt % v for v in values[i:i + per_line]) + ',')
    out.append('};')
    return '\n'.join(out)


def preview_rgba(g, fg=(230, 237, 243)):
    """The glyph as the panel would draw it, for the contact sheet."""
    cols = [(((c >> 11) << 3) | (c >> 13), (((c >> 5) & 63) << 2) | ((c >> 9) & 3), ((c & 31) << 3) | ((c >> 2) & 7)) for c in g['cols']]
    im = Image.new('RGBA', (g['w'], g['h']))
    im.putdata([((cols[b & 15] if cols else fg) + ((b >> 4) * 17,)) for b in g['body']])
    return im


class Bits:
    def __init__(self):
        self.out, self.acc, self.n = bytearray(), 0, 0

    def put(self, value, bits):
        for i in range(bits - 1, -1, -1):
            self.acc = (self.acc << 1) | ((value >> i) & 1)
            self.n += 1
            if self.n == 8:
                self.out.append(self.acc)
                self.acc = self.n = 0

    def done(self):
        if self.n:
            self.out.append(self.acc << (8 - self.n))
        return bytes(self.out)


def pack(body):
    """Pixels of one picture, packed: the longest repeat of earlier bytes wherever there is one, else the byte."""
    w, i, n = Bits(), 0, len(body)
    far, longest = 1 << BACK_BITS, (1 << RUN_BITS) - 1 + RUN_MIN
    while i < n:
        best = back = 0
        for o in range(1, min(i, far) + 1):
            run = 0
            while i + run < n and run < longest and body[i + run - o] == body[i + run]:
                run += 1
            if run > best:
                best, back = run, o
        if best >= RUN_MIN:
            w.put(0, 1)
            w.put(back - 1, BACK_BITS)
            w.put(best - RUN_MIN, RUN_BITS)
            i += best
        else:
            w.put(1, 1)
            w.put(body[i], 8)
            i += 1
    return w.done()


def unpack(packed, n):
    """What the panel does with pack()'s output (unpack() in src/ui/emoji_font.cpp). None if it is damaged."""
    out, pos, acc, bits = bytearray(), 0, 0, 0

    def take(k):
        nonlocal pos, acc, bits
        while bits < k:
            if pos >= len(packed):
                return None
            acc = (acc << 8) | packed[pos]
            pos += 1
            bits += 8
        bits -= k
        return (acc >> bits) & ((1 << k) - 1)
    while len(out) < n:
        flag = take(1)
        if flag is None:
            return None
        if flag:
            v = take(8)
            if v is None:
                return None
            out.append(v)
        else:
            back, run = take(BACK_BITS), take(RUN_BITS)
            if back is None or run is None:
                return None
            back, run = back + 1, run + RUN_MIN
            if back > len(out) or len(out) + run > n:
                return None
            for _ in range(run):
                out.append(out[-back])
    return bytes(out)


def rgb_of(c565):
    return (((c565 >> 11) << 3) | (c565 >> 13), (((c565 >> 5) & 63) << 2) | ((c565 >> 9) & 3), ((c565 & 31) << 3) | ((c565 >> 2) & 7))


def small_picture(g):
    """The stored picture scaled to SMALL pixels high, the way the panel does it: every new pixel is the
    average of the old pixels under it, weighted by how much of each it covers. Returns (width, height,
    rows from the baseline, pixels) with a pixel as (r, g, b, a), or (a,) for a one-ink picture."""
    import math
    k = math.gcd(SMALL, INK)
    N, D = SMALL // k, INK // k
    w, h = g['w'], g['h']
    y1 = INK - (g['ofs_y'] + DROP)   # the picture's rows within its line of INK rows
    y0 = y1 - h
    j0, j1 = (y0 * N) // D, (y1 * N + D - 1) // D
    nw = (w * N + D - 1) // D
    rgb = [rgb_of(c) for c in g['cols']]
    out = []
    for j in range(j0, j1):
        for i in range(nw):
            sa = sr = sg = sb = 0
            for yy in range((D * j) // N, (D * j + D - 1) // N + 1):
                wy = min(D * j + D, N * yy + N) - max(D * j, N * yy)
                if wy <= 0 or yy < y0 or yy >= y1:
                    continue
                for xx in range((D * i) // N, (D * i + D - 1) // N + 1):
                    wx = min(D * i + D, N * xx + N) - max(D * i, N * xx)
                    if wx <= 0 or xx >= w:
                        continue
                    v = g['body'][(yy - y0) * w + xx]
                    weight = wx * wy * ((v >> 4) * 17)
                    sa += weight
                    if rgb and weight:
                        c = rgb[v & 15]
                        sr += c[0] * weight
                        sg += c[1] * weight
                        sb += c[2] * weight
            a = (sa + D * D // 2) // (D * D)
            if not rgb:
                out.append((a,))
            elif sa:
                out.append((sr // sa, sg // sa, sb // sa, a))
            else:
                out.append((0, 0, 0, 0))
    return nw, j1 - j0, -DROP + (SMALL - j1), out


def fnv(h, data):
    for b in data:
        h = ((h ^ b) * 16777619) & 0xFFFFFFFF
    return h


def main():
    args = [a for a in sys.argv[1:] if not a.startswith('--')]
    if not args:
        sys.exit(__doc__)
    sheet = sys.argv[sys.argv.index('--sheet') + 1] if '--sheet' in sys.argv else None
    if sheet in args:
        args.remove(sheet)
    root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    src = Source(args[0])
    cps = [cp for cp in sorted(src.cmap) if cp >= 0xA0 and not invisible(cp) and not private_use(cp)]
    glyphs = {}
    for cp in cps:
        g = make_glyph(src, cp, INK, DROP)
        if g:
            glyphs[cp] = g
    cps = [cp for cp in cps if cp in glyphs]

    missing = sorted(ONE_INK - set(cps))
    if missing:
        sys.exit('ONE_INK lists characters this font does not have: ' + ' '.join('%X' % c for c in missing))

    # ---- src/ui/emoji_data.h / .c
    max_w = max(g['w'] for g in glyphs.values())
    max_h = max(g['h'] for g in glyphs.values())
    made = '// Generated by tools/make_emoji.py from Noto Color Emoji (%s). Do not edit.\n' % src.version
    head = (made + '// The pictures: %s Under the SIL Open Font License 1.1, see licenses/NotoColorEmoji-OFL.txt.\n'
            '// This file is a modified version of that font\'s pictures and stays under that licence, not under\n'
            '// MESHtop\'s MIT licence.\n' % (src.copyright.rstrip('.') + '.'))
    # Two sums the tests check the panel's code against: every picture unpacked, and every picture scaled small.
    art = small = 2166136261
    for cp in cps:
        g = glyphs[cp]
        art = fnv(art, g['rec_head'] + g['body'])
        nw, nh, oy, px = small_picture(g)
        small = fnv(small, bytes([nw, nh, oy & 0xFF, 0 if g['one_ink'] else 1]))
        for q in px:
            small = fnv(small, bytes(q) if len(q) == 1 else bytes([q[2], q[1], q[0], q[3]]))
    h = [head, '#pragma once', '#include <stdint.h>', '#ifdef __cplusplus', 'extern "C" {', '#endif', '',
         '#define EMOJI_COUNT %d' % len(cps),
         '#define EMOJI_PX %d        // the pictures are stored this high' % INK,
         '#define EMOJI_SMALL_PX %d  // and scaled to this for 12 and 14 pixel text' % SMALL,
         '#define EMOJI_DROP %d       // rows of a line that lie under the text baseline, at both sizes' % DROP,
         '#define EMOJI_MAX_W %d' % max_w,
         '#define EMOJI_MAX_H %d' % max_h,
         '#define EMOJI_BACK_BITS %d  // the packing of the pixels: see tools/make_emoji.py' % BACK_BITS,
         '#define EMOJI_RUN_BITS %d' % RUN_BITS,
         '#define EMOJI_RUN_MIN %d' % RUN_MIN,
         '#define EMOJI_ART_SUM 0x%08Xu    // for the tests: every picture unpacked' % art,
         '#define EMOJI_SMALL_SUM 0x%08Xu  // and every picture scaled to the small size' % small,
         '',
         'extern const uint32_t emoji_cps[EMOJI_COUNT];      // the characters, in rising order',
         'extern const uint32_t emoji_ofs[EMOJI_COUNT + 1];  // where each one\'s picture starts in emoji_blob',
         'extern const uint8_t emoji_blob[];                 // see tools/make_emoji.py for the layout of one picture',
         '',
         '#ifdef __cplusplus', '}', '#endif', '']
    with open(os.path.join(root, 'src/ui/emoji_data.h'), 'w') as f:
        f.write('\n'.join(h))
    c = [head, '#include "emoji_data.h"', '', c_array('emoji_cps', 'uint32_t', cps, 12, '0x%X'), '']
    blob = bytearray()
    ofs = []
    plain = 0
    for cp in cps:
        ofs.append(len(blob))
        blob += glyphs[cp]['rec']
        plain += len(glyphs[cp]['rec_head']) + len(glyphs[cp]['body'])
    ofs.append(len(blob))
    total = len(blob) + 4 * len(ofs)
    c.append(c_array('emoji_ofs', 'uint32_t', ofs, 16))
    c.append(c_array('emoji_blob', 'uint8_t', blob, 40))
    c.append('')
    print('%d emoji at %d px: %d bytes packed (%d unpacked)' % (len(cps), INK, len(blob), plain))
    with open(os.path.join(root, 'src/ui/emoji_data.c'), 'w') as f:
        f.write('\n'.join(c))

    # ---- src/core/emoji_ranges.h
    ranges = []
    for cp in cps:
        if ranges and ranges[-1][1] + 1 == cp:
            ranges[-1][1] = cp
        else:
            ranges.append([cp, cp])
    r = [made + '// Which characters the panel has an emoji picture for. No pictures here: this part has no screen code.',
         '#pragma once', '#include <cstdint>', '', 'namespace st {', '',
         'inline bool isEmoji(uint32_t cp) {',
         '  static const uint32_t R[][2] = {']
    for i in range(0, len(ranges), 6):
        r.append('      ' + ' '.join('{0x%X, 0x%X},' % (a, b) for a, b in ranges[i:i + 6]))
    r += ['  };',
          '  int lo = 0, hi = (int)(sizeof R / sizeof R[0]) - 1;',
          '  while (lo <= hi) {',
          '    int mid = (lo + hi) / 2;',
          '    if (cp < R[mid][0]) hi = mid - 1;',
          '    else if (cp > R[mid][1]) lo = mid + 1;',
          '    else return true;',
          '  }',
          '  return false;',
          '}', '',
          '// Characters that only join or modify the emoji beside them (variation selectors, the joiner, the keycap',
          '// mark, skin tones, tag characters). They are never drawn.',
          'inline bool isEmojiModifier(uint32_t cp) {',
          '  return cp == 0x200D || cp == 0xFE0E || cp == 0xFE0F || cp == 0x20E3 || (cp >= 0x1F3FB && cp <= 0x1F3FF) || (cp >= 0xE0000 && cp <= 0xE007F);',
          '}', '', '}  // namespace st', '']
    with open(os.path.join(root, 'src/core/emoji_ranges.h'), 'w') as f:
        f.write('\n'.join(r))
    print('%d emoji in %d ranges, %d bytes of tables in all, largest picture %d x %d' % (len(cps), len(ranges), total + 4 * len(cps), max_w, max_h))

    if sheet:
        cols_n, cw, ch = 48, 26, 24
        rows_n = (len(cps) + cols_n - 1) // cols_n
        im = Image.new('RGB', (cols_n * cw + 8, 2 * (rows_n * ch + 16)), (15, 21, 29))
        fg = (230, 237, 243)
        for n, cp in enumerate(cps):
            g = glyphs[cp]
            p = preview_rgba(g)
            x = 4 + (n % cols_n) * cw
            y = 8 + (n // cols_n) * ch
            im.paste(p, (x + (cw - g['w']) // 2, y + (INK - g['h'] - (g['ofs_y'] + DROP))), p)
            nw, nh, oy, px = small_picture(g)
            sp = Image.new('RGBA', (nw, nh))
            sp.putdata([(fg + q) if len(q) == 1 else q for q in px])
            im.paste(sp, (x + (cw - nw) // 2, y + rows_n * ch + 16 + (SMALL - nh - (oy + DROP))), sp)
        im.save(sheet)
        print('sheet:', sheet, im.size)

if __name__ == '__main__':
    main()
