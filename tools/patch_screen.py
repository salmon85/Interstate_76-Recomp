#!/usr/bin/env python3
"""Produce a build-dir copy of pcrecomp's win32hle/screen.c with I76 changes.

* sizes the initial window to the desktop's shape (widescreen modes);
* adds a selectable presentation API (software/opengl/direct3d/vulkan) that
  can be switched live from the Graphic Detail menu, without vsync so the
  game's own FPS limit controls pacing;
* replaces the flip pacer with the selectable FPS limit;
* keeps Glide-frame mouse coordinates in display-mode space (the game scales
  them by render/display itself) so pause/options form clicks align.

    python3 tools/patch_screen.py <pcrecomp>/runtime/win32hle/screen.c out.c
"""
import sys


WIN_OLD = """    g_win = SDL_CreateWindow(title, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, 1280, 960,"""
WIN_NEW = """    int i76_ww = 1280, i76_wh = 960;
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

API_BLOCK_OLD = "static void pace(void) {"
API_BLOCK_NEW = """/* ---- I76 graphics API + FPS limit ---- */
static int g_api = 1; /* 0 software, 1 opengl, 2 direct3d, 3 vulkan */
static int g_fps_limit = 60;
static const char *i76_api_name(int api) {
    switch (api) {
    case 0: return "software";
    case 1: return "opengl";
    case 2: return "direct3d";
    case 3: return "vulkan";
    default: return "?";
    }
}
static void i76_destroy_targets(void) {
    if (g_tex) { SDL_DestroyTexture(g_tex); g_tex = NULL; }
    if (g_pre) { SDL_DestroyTexture(g_pre); g_pre = NULL; }
    if (g_small) { SDL_DestroyTexture(g_small); g_small = NULL; }
    if (g_ov_tex) { SDL_DestroyTexture(g_ov_tex); g_ov_tex = NULL; }
    g_tex_w = g_tex_h = g_tex_fmt = 0;
    g_pre_w = g_pre_h = 0;
    g_ov_tw = g_ov_th = 0;
}
static int i76_create_renderer(int api) {
    static const char *drv[] = { "software", "opengl", "direct3d", "vulkan" };
    SDL_RendererInfo ri;
    if (api < 0 || api > 3) api = 1;
    if (api == 2) {
#ifndef _WIN32
        fprintf(stderr, "[screen] direct3d is only available on Windows; using opengl\\n");
        api = 1;
#endif
    }
    SDL_SetHint(SDL_HINT_RENDER_VSYNC, "0");
    for (int tries = 0; tries < 3; tries++) {
        int want = tries == 0 ? api : (tries == 1 ? 1 : 0);
        SDL_SetHint(SDL_HINT_RENDER_DRIVER, drv[want]);
        Uint32 flags = want == 0 ? SDL_RENDERER_SOFTWARE : SDL_RENDERER_ACCELERATED;
        g_ren = SDL_CreateRenderer(g_win, -1, flags);
        if (!g_ren) g_ren = SDL_CreateRenderer(g_win, -1, SDL_RENDERER_SOFTWARE);
        if (g_ren) {
            SDL_GetRendererInfo(g_ren, &ri);
            fprintf(stderr, "[screen] api %s -> renderer %s\\n", i76_api_name(api), ri.name);
            return 0;
        }
    }
    fprintf(stderr, "[screen] renderer: %s\\n", SDL_GetError());
    return -1;
}
int hle_screen_set_api(int api) {
    if (api < 0 || api > 3) return -1;
    if (!g_win) { g_api = api; return 0; }
    if (g_api == api && g_ren) return 0;
    g_api = api;
    if (g_ren) { i76_destroy_targets(); SDL_DestroyRenderer(g_ren); g_ren = NULL; }
    if (i76_create_renderer(api) != 0) return -1;
    g_shown_seq = ~0u;
    return 0;
}
int hle_screen_api(void) { return g_api; }
void hle_screen_set_fps_limit(int fps) {
    if (fps < 1) fps = 60;
    if (fps > 1000) fps = 1000;
    g_fps_limit = fps;
}
int hle_screen_fps_limit(void) { return g_fps_limit; }

int i76_skip_screen_pace;
static void pace(void) {
    if (i76_skip_screen_pace) return;
    if (g_fps_limit > 0) {
        static uint64_t last;
        double freq = (double)SDL_GetPerformanceFrequency(), period = 1.0 / g_fps_limit;
        uint64_t now = SDL_GetPerformanceCounter();
        if (last) {
            uint64_t due = last + (uint64_t)(period * freq);
            if (now < due && due - now < (uint64_t)freq) {
                hle_block_begin();
                double s = (double)(due - now) / freq;
                if (s > 0.0002) {
                    double t = s - 0.0002;
                    struct timespec ts = { (time_t)t, (long)((t - (double)(time_t)t) * 1e9) };
                    nanosleep(&ts, NULL);
                }
                while (SDL_GetPerformanceCounter() < due) {}
                hle_block_end();
                now = due;
            }
        }
        last = now;
        g_pace_k = 1, g_pace_hz = g_fps_limit;
        return;
    }
    static uint64_t last_call;"""

PACE_OLD = """static void pace(void) {
    static uint64_t last_call;"""

PRESENT_OLD = """static void present(int flip) {
    const uint8_t *px;
    const uint32_t *pal;
    int w, h, pitch, bpp;
    unsigned seq;
    pal = NULL;
    if (!hle_dd_frame(&px, &w, &h, &pitch, &bpp, &pal, &seq) && !hle_gdi_window_frame(&px, &w, &h, &pitch, &bpp, &seq)) return;
    uint32_t now = hle_ticks_ms();
    g_src_w = w, g_src_h = h;"""

PRESENT_NEW = """extern int i76_glide_get_frame(const uint8_t **px, int *w, int *h, int *pitch, int *bpp, unsigned *seq);
static void present(int flip) {
    const uint8_t *px;
    const uint32_t *pal;
    int w, h, pitch, bpp;
    unsigned seq;
    pal = NULL;
    int i76_gl = i76_glide_get_frame(&px, &w, &h, &pitch, &bpp, &seq);
    if (!i76_gl && !hle_dd_frame(&px, &w, &h, &pitch, &bpp, &pal, &seq) && !hle_gdi_window_frame(&px, &w, &h, &pitch, &bpp, &seq)) return;
    uint32_t now = hle_ticks_ms();
    g_src_w = w, g_src_h = h;
    if (i76_gl) {   /* I76 forms scale mouse input from the display mode to the Glide render size */
        extern void i76_mouse_display_size(int *, int *);
        i76_mouse_display_size(&g_src_w, &g_src_h);
    }"""

OPEN_OLD = """#ifdef __EMSCRIPTEN__
    /* In a browser the game runs on a worker thread and the canvas belongs
     * to the page's: SDL's GL renderer would need the WebGL context made
     * current on this thread, which its EGL path (proxied to the page's
     * thread) does not do. The software renderer draws into the window's
     * framebuffer, which SDL hands to the canvas from the page's thread. */
    g_ren = SDL_CreateRenderer(g_win, -1, SDL_RENDERER_SOFTWARE);
#else
    g_ren = SDL_CreateRenderer(g_win, -1, SDL_RENDERER_PRESENTVSYNC);
    if (!g_ren) g_ren = SDL_CreateRenderer(g_win, -1, SDL_RENDERER_SOFTWARE);
#endif
    if (!g_ren) { fprintf(stderr, "[screen] renderer: %s\\n", SDL_GetError()); return -1; }
    SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "0");
    SDL_ShowCursor(SDL_DISABLE);                         /* the game draws its own */
    hle_cursor_hook = warp;
    SDL_RendererInfo ri;
    SDL_GetRendererInfo(g_ren, &ri);
    g_video_thread = pthread_self();
    hle_dd_primary_hook = primary_changed;
    fprintf(stderr, "[screen] %s, renderer %s, scaling %s (F12), fullscreen F11%s\\n", SDL_GetCurrentVideoDriver(), ri.name,
            k_modes[g_mode], g_confine ? ", mouse held in the picture (" RELEASE_KEYS " lets go)" : "");"""

OPEN_NEW = """    g_video_thread = pthread_self();
#ifdef __EMSCRIPTEN__
    /* In a browser the game runs on a worker thread and the canvas belongs
     * to the page's: SDL's GL renderer would need the WebGL context made
     * current on this thread, which its EGL path (proxied to the page's
     * thread) does not do. The software renderer draws into the window's
     * framebuffer, which SDL hands to the canvas from the page's thread. */
    g_ren = SDL_CreateRenderer(g_win, -1, SDL_RENDERER_SOFTWARE);
    if (!g_ren) { fprintf(stderr, "[screen] renderer: %s\\n", SDL_GetError()); return -1; }
#else
    if (i76_create_renderer(g_api) != 0) return -1;
#endif
    SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "0");
    SDL_ShowCursor(SDL_DISABLE);                         /* the game draws its own */
    hle_cursor_hook = warp;
    SDL_RendererInfo ri;
    SDL_GetRendererInfo(g_ren, &ri);
    hle_dd_primary_hook = primary_changed;
    fprintf(stderr, "[screen] %s, api %s, renderer %s, scaling %s (F12), fullscreen F11%s\\n", SDL_GetCurrentVideoDriver(),
            i76_api_name(g_api), ri.name, k_modes[g_mode],
            g_confine ? ", mouse held in the picture (" RELEASE_KEYS " lets go)" : "");"""


def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    src, dst = sys.argv[1], sys.argv[2]
    s = open(src, encoding='utf-8').read()
    if 'I76 graphics API + FPS limit' in s:
        open(dst, 'w', encoding='utf-8').write(s)
        return
    for old, new, what in ((WIN_OLD, WIN_NEW, 'window creation'),
                           (PACE_OLD, API_BLOCK_NEW, 'pace'),
                           (PRESENT_OLD, PRESENT_NEW, 'present'),
                           (OPEN_OLD, OPEN_NEW, 'renderer creation')):
        if old not in s:
            sys.exit(f'patch_screen.py: {what} hunk not found in {src}')
        s = s.replace(old, new, 1)
    open(dst, 'w', encoding='utf-8').write(s)


if __name__ == '__main__':
    main()
