#!/usr/bin/env python3
"""Produce a build-dir copy of pcrecomp's win32hle/user32.c with I76 mouse routing.

Interstate '76 renders 1280x720 and larger Glide pictures into a guest window
whose HWND stays at the 640x480 size it was created with.  win32hle's SDL
presenter maps the mouse to picture pixels (0..render_w, 0..render_h) and
passes them to hle_input_mouse, whose hle_window_at drops every point outside
the 640x480 HWND, so the right half and bottom of the menu (Done/Cancel and
the right side of rows) cannot be clicked in wide modes.  Route points that
fall outside all guest windows to the first (main) window with the picture
coordinates unchanged.

    python3 tools/patch_user32.py <pcrecomp>/runtime/win32hle/user32.c out.c
"""
import sys


OLD = """    } else {
        t = hle_window_at(sx, sy, &cx, &cy);
    }
    /* DirectInput hears of it whether or not a window is there to message"""
NEW = """    } else {
        t = hle_window_at(sx, sy, &cx, &cy);
        if (!t) {                                        /* I76: picture larger than the guest HWND */
            uint32_t m = hle_first_hwnd();
            if (m && W(m) && visible(W(m))) { t = m; cx = sx, cy = sy; }
        }
    }
    /* DirectInput hears of it whether or not a window is there to message"""


def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    src, dst = sys.argv[1], sys.argv[2]
    s = open(src, encoding='utf-8').read()
    if 'I76: picture larger than the guest HWND' in s:
        open(dst, 'w', encoding='utf-8').write(s)
        return
    if OLD not in s:
        sys.exit(f'patch_user32.py: input routing hunk not found in {src}')
    s = s.replace(OLD, NEW, 1)
    open(dst, 'w', encoding='utf-8').write(s)


if __name__ == '__main__':
    main()
