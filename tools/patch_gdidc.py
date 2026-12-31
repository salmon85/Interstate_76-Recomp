#!/usr/bin/env python3
"""Produce a build-dir copy of pcrecomp's win32hle/gdidc.c with 8bpp GDI text.

Interstate '76 draws its in-game Options Menu into an 8bpp paletted DIB and
prints the rows with TextOutA.  win32hle's TextOutA renders only 16/24/32bpp
surfaces, so the notepad form drew but every menu label (and the row prices)
was silently skipped.  This applies the small 8bpp palette-index text path to
a copy of pcrecomp's gdidc.c at CMake configure time; pcrecomp itself stays
untouched.

    python3 tools/patch_gdidc.py <pcrecomp>/runtime/win32hle/gdidc.c out.c
"""
import sys


PACK_OLD = """static uint32_t pack(const dc_t *d, uint32_t cr) {       /* COLORREF 0x00BBGGRR -> the surface's pixel */
    uint32_t r = cr & 0xFF, g = (cr >> 8) & 0xFF, b = (cr >> 16) & 0xFF;
    if (d->bpp == 16) return d->is555 ? (r >> 3) << 10 | (g >> 3) << 5 | (b >> 3) : (r >> 3) << 11 | (g >> 2) << 5 | (b >> 3);
    return r << 16 | g << 8 | b;
}"""
PACK_NEW = """static uint32_t pack(const dc_t *d, uint32_t cr) {       /* COLORREF 0x00BBGGRR -> the surface's pixel */
    uint32_t r = cr & 0xFF, g = (cr >> 8) & 0xFF, b = (cr >> 16) & 0xFF;
    if (d->bpp == 16) return d->is555 ? (r >> 3) << 10 | (g >> 3) << 5 | (b >> 3) : (r >> 3) << 11 | (g >> 2) << 5 | (b >> 3);
    if (d->bpp == 8) {                                   /* I76: 8bpp text - nearest palette entry (DIB ctab is 0x00RRGGBB) */
        if (!d->ctab) return (r * 77 + g * 151 + b * 28) >> 10;
        int best = 0;
        uint32_t bestd = 0xFFFFFFFFu;
        for (int i = 0; i < 256; i++) {
            uint32_t c = d->ctab[i];
            int pr = (c >> 16) & 0xFF, pg = (c >> 8) & 0xFF, pb = c & 0xFF;
            uint32_t dd = (uint32_t)((pr - (int)r) * (pr - (int)r) + (pg - (int)g) * (pg - (int)g) + (pb - (int)b) * (pb - (int)b));
            if (dd < bestd) { bestd = dd; best = i; if (!dd) break; }
        }
        return (uint32_t)best;
    }
    return r << 16 | g << 8 | b;
}"""

COND_OLD = """    if (!d || !d->px || n <= 0 || (d->bpp != 16 && d->bpp != 24 && d->bpp != 32)) RET(1, 5);"""
COND_NEW = """    if (!d || !d->px || n <= 0 || (d->bpp != 8 && d->bpp != 16 && d->bpp != 24 && d->bpp != 32)) RET(1, 5);"""

LOOP_OLD = """    uint32_t fg = pack(d, d->text), bg = pack(d, d->bk);
    for (int j = 0; j < ih; j++) {
        int py = y + j;
        if (py < 0 || py >= d->h) continue;
        for (int i = 0; i < iw; i++) {
            int px = x + i, a = ink[j * iw + i];
            if (px < 0 || px >= d->w) continue;
            if (d->bkmode == OPAQUE) put(d, px, py, mix(d, bg, fg, a));
            else if (a) put(d, px, py, mix(d, get(d, px, py), fg, a));
        }
    }"""
LOOP_NEW = """    uint32_t fg = pack(d, d->text), bg = pack(d, d->bk);
    if (d->bpp == 8) {                                   /* I76: palette indices - 1-bit rasterise as GDI did on 8bpp */
        for (int j = 0; j < ih; j++) {
            int py = y + j;
            if (py < 0 || py >= d->h) continue;
            for (int i = 0; i < iw; i++) {
                int px = x + i, a = ink[j * iw + i];
                if (px < 0 || px >= d->w) continue;
                if (a >= 64) put(d, px, py, fg);
                else if (d->bkmode == OPAQUE) put(d, px, py, bg);
            }
        }
    } else {
    for (int j = 0; j < ih; j++) {
        int py = y + j;
        if (py < 0 || py >= d->h) continue;
        for (int i = 0; i < iw; i++) {
            int px = x + i, a = ink[j * iw + i];
            if (px < 0 || px >= d->w) continue;
            if (d->bkmode == OPAQUE) put(d, px, py, mix(d, bg, fg, a));
            else if (a) put(d, px, py, mix(d, get(d, px, py), fg, a));
        }
    }
    }"""


def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    src, dst = sys.argv[1], sys.argv[2]
    s = open(src, encoding='utf-8').read()
    if 'I76: 8bpp text' in s:
        open(dst, 'w', encoding='utf-8').write(s)
        return
    for old, new, what in ((PACK_OLD, PACK_NEW, 'pack'), (COND_OLD, COND_NEW, 'TextOutA guard'),
                           (LOOP_OLD, LOOP_NEW, 'TextOutA loop')):
        if old not in s:
            sys.exit(f'patch_gdidc.py: {what} hunk not found in {src}')
        s = s.replace(old, new, 1)
    open(dst, 'w', encoding='utf-8').write(s)


if __name__ == '__main__':
    main()
