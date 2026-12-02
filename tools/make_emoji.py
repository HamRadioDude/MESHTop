#!/usr/bin/env python3
"""Builds the panel's colour emoji tables from Google's Noto Color Emoji font.

    python3 tools/make_emoji.py /path/to/NotoColorEmoji.ttf

The font is at https://github.com/googlefonts/noto-emoji (fonts/NotoColorEmoji.ttf) and is under the
SIL Open Font License 1.1 (see licenses/NotoColorEmoji-OFL.txt). Needs Pillow and fontTools.

Writes
    src/ui/emoji_data.c    the pictures, two sizes
    src/ui/emoji_data.h
    src/core/emoji_ranges.h    which characters have a picture (used when text is prepared for the screen)

How one emoji is stored (src/ui/emoji_font.cpp reads this):
    byte 0  width in pixels          byte 1  height in pixels
    byte 2  rows from the text baseline up to the picture's bottom edge (signed; negative = hangs below)
    byte 3  number of colours, 1..16; 0 means "one ink": drawn in the colour of the text around it
    then    that many colours, RGB565, low byte first
    then    width x height bytes: transparency (0..15) in the high half, colour number in the low half

Options
    --sheet FILE    also save a picture of every emoji at both sizes, to look the result over
"""
import os
import sys
from PIL import Image, ImageDraw, ImageFont
from fontTools.ttLib import TTFont

SIZES = [(15, 3), (18, 3)]   # (picture height in pixels, rows below the baseline): for 12/14 px text, and for 16 px and up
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
    g['rec'] = bytes(rec) + g['body']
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
    sets = []
    for ink, drop in SIZES:
        glyphs = {}
        for cp in cps:
            g = make_glyph(src, cp, ink, drop)
            if g:
                glyphs[cp] = g
        sets.append(glyphs)
    cps = [cp for cp in cps if all(cp in s for s in sets)]

    missing = sorted(ONE_INK - set(cps))
    if missing:
        sys.exit('ONE_INK lists characters this font does not have: ' + ' '.join('%X' % c for c in missing))

    # ---- src/ui/emoji_data.h / .c
    max_w = max(g['w'] for s in sets for g in s.values())
    max_h = max(g['h'] for s in sets for g in s.values())
    made = '// Generated by tools/make_emoji.py from Noto Color Emoji (%s). Do not edit.\n' % src.version
    head = (made + '// The pictures: %s Under the SIL Open Font License 1.1, see licenses/NotoColorEmoji-OFL.txt.\n'
            '// This file is a modified version of that font\'s pictures and stays under that licence, not under\n'
            '// MESHtop\'s MIT licence.\n' % (src.copyright.rstrip('.') + '.'))
    h = [head, '#pragma once', '#include <stdint.h>', '#ifdef __cplusplus', 'extern "C" {', '#endif', '',
         '#define EMOJI_COUNT %d   // pictures per size' % len(cps),
         '#define EMOJI_SETS %d' % len(SIZES),
         '#define EMOJI_MAX_W %d' % max_w, '#define EMOJI_MAX_H %d' % max_h, '',
         'typedef struct {',
         '  uint8_t px;            // picture height: %s' % ', '.join(str(s[0]) for s in SIZES),
         '  uint8_t drop;          // rows a full-height picture hangs below the text baseline',
         '  const uint32_t *ofs;   // EMOJI_COUNT + 1 offsets into blob, in the order of emoji_cps',
         '  const uint8_t *blob;   // see tools/make_emoji.py for the layout of one picture',
         '} emoji_set_t;', '',
         'extern const uint32_t emoji_cps[EMOJI_COUNT];   // the characters, sorted',
         'extern const emoji_set_t emoji_sets[EMOJI_SETS];', '',
         '#ifdef __cplusplus', '}', '#endif', '']
    with open(os.path.join(root, 'src/ui/emoji_data.h'), 'w') as f:
        f.write('\n'.join(h))
    c = [head, '#include "emoji_data.h"', '', c_array('emoji_cps', 'uint32_t', cps, 12, '0x%X'), '']
    total = 0
    for (ink, drop), glyphs in zip(SIZES, sets):
        blob = bytearray()
        ofs = []
        for cp in cps:
            ofs.append(len(blob))
            blob += glyphs[cp]['rec']
        ofs.append(len(blob))
        total += len(blob) + 4 * len(ofs)
        c.append('static ' + c_array('emoji%d_ofs' % ink, 'uint32_t', ofs, 16))
        c.append('static ' + c_array('emoji%d_blob' % ink, 'uint8_t', blob, 40))
        c.append('')
        print('%d px: %d emoji, %d bytes' % (ink, len(cps), len(blob) + 4 * len(ofs)))
    c.append('const emoji_set_t emoji_sets[EMOJI_SETS] = {')
    for ink, drop in SIZES:
        c.append('  {%d, %d, emoji%d_ofs, emoji%d_blob},' % (ink, drop, ink, ink))
    c.append('};\n')
    with open(os.path.join(root, 'src/ui/emoji_data.c'), 'w') as f:
        f.write('\n'.join(c))
    total += 4 * len(cps)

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
    print('%d emoji in %d ranges, %d bytes of tables in all, largest picture %d x %d' % (len(cps), len(ranges), total, max_w, max_h))

    if sheet:
        cols_n, cw, ch = 48, 26, 24
        rows_n = (len(cps) + cols_n - 1) // cols_n
        im = Image.new('RGB', (cols_n * cw + 8, 2 * (rows_n * ch + 16)), (15, 21, 29))
        for si, glyphs in enumerate(sets):
            top = si * (rows_n * ch + 16) + 8
            for n, cp in enumerate(cps):
                g = glyphs[cp]
                p = preview_rgba(g)
                x = 4 + (n % cols_n) * cw + (cw - g['w']) // 2
                y = top + (n // cols_n) * ch + (SIZES[si][0] - g['h'] - (g['ofs_y'] + SIZES[si][1]))
                im.paste(p, (x, y), p)
        im.save(sheet)
        print('sheet:', sheet, im.size)


if __name__ == '__main__':
    main()
