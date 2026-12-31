#!/usr/bin/env python3
"""Produce a build-dir copy of pcrecomp's win32hle/screen.c with I76 window sizing.

Interstate '76's display window is created before the game picks its mode.
win32hle opens a fixed 1280x960 (4:3) window, which letterboxes the widescreen
modes this port adds.  This sizes the initial window to the desktop's shape
(capped to 1600x1000) so the detected first-start mode fills it.

    python3 tools/patch_screen.py <pcrecomp>/runtime/win32hle/screen.c out.c
"""
import sys


OLD = """    g_win = SDL_CreateWindow(title, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, 1280, 960,"""
NEW = """    int i76_ww = 1280, i76_wh = 960;
    {   /* I76: size the first window to the desktop's shape, capped at 1600x1000 */
        SDL_DisplayMode i76_dm;
        if (SDL_GetDesktopDisplayMode(0, &i76_dm) == 0 && i76_dm.w > 0 && i76_dm.h > 0) {
            int mw = i76_dm.w * 4 / 5, mh = i76_dm.h * 4 / 5;
            if (mw > 1600) mw = 1600;
            if (mh > 1000) mh = 1000;
            if (mw < 640) mw = 640;
            if (mh < 480) mh = 480;
            if ((long long)mw * i76_dm.h > (long long)mh * i76_dm.w) {
                i76_wh = mh;
                i76_ww = (int)((long long)mh * i76_dm.w / i76_dm.h);
            } else {
                i76_ww = mw;
                i76_wh = (int)((long long)mw * i76_dm.h / i76_dm.w);
            }
            if (i76_ww < 640) i76_ww = 640;
            if (i76_wh < 480) i76_wh = 480;
        }
    }
    g_win = SDL_CreateWindow(title, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, i76_ww, i76_wh,"""


def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    src, dst = sys.argv[1], sys.argv[2]
    s = open(src, encoding='utf-8').read()
    if 'I76: size the first window' in s:
        open(dst, 'w', encoding='utf-8').write(s)
        return
    if OLD not in s:
        sys.exit(f'patch_screen.py: window creation hunk not found in {src}')
    s = s.replace(OLD, NEW, 1)
    open(dst, 'w', encoding='utf-8').write(s)


if __name__ == '__main__':
    main()
