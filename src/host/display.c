/*
 * display.c - widescreen/high-resolution modes, first-start defaults, and the
 * Graphic Detail menu extensions (Fullscreen, Graphics API, FPS Limit).
 *
 * The game's resolution table at 0x4F9E08 has 8 menu-selectable entries
 * (indices 1..7, stride 0x1C: display W, H, render W, H).  The software
 * rasteriser packs a span into a dword (11-bit x, 11-bit length, 10-bit y),
 * so the render surface is capped at 2048x1024; larger display modes keep
 * their aspect and render at the largest 8-pixel-aligned size inside that
 * cap, then the game's own 8bpp stretch blit fills the display surface.
 *
 * The HUD layout tables (0x4F67D8 .. 0x4F6FD8, nine tables, 8 entries of
 * 0x20 bytes) are indexed by the resolution index (0x5DD360).  For the new
 * modes each table entry is rebuilt from the 640x480 layout (index 5),
 * scaled by render height and centred horizontally, so HUD sprites keep
 * their proportions and stay inside the widescreen frame.
 *
 * On first start (no I76PLYR.DEF) the desktop mode is detected and the
 * matching widescreen mode is selected; all four CPU presets are filled
 * with high graphics settings so the first-run defaults are high detail.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>
#include "win32hle.h"
#include "glide.h"

/* Implemented in the build-dir win32hle/screen.c (tools/patch_screen.py). */
extern int hle_screen_set_api(int api);
extern int hle_screen_api(void);
extern void hle_screen_set_fps_limit(int fps);
extern int hle_screen_fps_limit(void);

typedef struct { int w, h, rw, rh; const char *label; } i76_mode_t;
static const i76_mode_t g_modes[8] = {
    {    0,    0,    0,    0, "Error" },
    { 1920, 1080, 1824, 1024, "1920x1080" },
    { 1920, 1200, 1632, 1020, "1920x1200" },
    { 1024,  768, 1024,  768, "1024x768" },
    { 1600,  900, 1600,  900, "1600x900" },
    {  640,  480,  640,  480, "640x480" },
    { 1280,  720, 1280,  720, "1280x720" },
    { 1280,  800, 1280,  800, "1280x800" },
};

#define RES_TABLE 0x4F9E08u
#define RES_STRINGS 0x4FC790u
#define BMASK_NAMES 0x4F7C98u   /* 9 entries x 13 bytes: bmask file per mode */
#define SHELL_RES_STRINGS 0x1046C50u
#define HUD_TABLES 0x4F67D8u
#define PRESET_TABLE 0x4FE200u
#define CFG_BASE 0x654B40u

void i76_display_update_aspect(void);

static uint32_t fbits(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
static float bitsf(uint32_t u) { float f; memcpy(&f, &u, 4); return f; }

static int g_initial_idx = 5;
static int cur_index(void) {
    int idx = (int)(MEM8(CFG_BASE + 0x40u) & 0xFFu);
    if (idx < 1 || idx > 7) idx = g_initial_idx;
    return idx;
}

uint32_t i76_display_render_w(void) {
    return (uint32_t)g_modes[cur_index()].rw;
}
uint32_t i76_display_render_h(void) {
    return (uint32_t)g_modes[cur_index()].rh;
}
uint32_t i76_display_render_w_bits(void) { return fbits((float)g_modes[cur_index()].rw); }
uint32_t i76_display_render_h_bits(void) { return fbits((float)g_modes[cur_index()].rh); }
uint32_t i76_display_render_wm1_bits(void) { return fbits((float)g_modes[cur_index()].rw - 1.0f); }
uint32_t i76_display_render_hm1_bits(void) { return fbits((float)g_modes[cur_index()].rh - 1.0f); }

/* Mouse messages reach the game in display-mode coordinates; its form
 * hit-testing (sub_004972D0) scales them by render/display from the
 * resolution table.  The Glide 16bpp frame is the render-sized LFB, so the
 * SDL presenter must keep mouse coordinates in display space instead of
 * mapping them to the render picture size.  Use the game's active resolution
 * index (0x5DD360) so this exactly matches its own scaling factors. */
/* The zoom/binocular mask builder (sub_004621E0) decodes a linear 16-bit
 * RLE mask (bit15 = black run, low15 = pixel count) directly into a
 * render-size buffer, so the RLE must cover the active render surface
 * exactly.  Stock modes use masks matching their own resolution; the
 * widescreen modes all point at bmask800.msk (800x600), so scale that mask
 * to the active render size here.  Non-widescreen modes return the loaded
 * file unchanged. */
uint32_t i76_zoom_mask_rle(uint32_t orig) {
    int idx = (int)MEM32(0x5DD360);
    int sw = 0, sh = 0;
    switch (idx) {
    case 1: case 2: case 4: case 6: case 7: sw = 800; sh = 600; break;
    case 3: sw = 1024; sh = 768; break;
    case 5: sw = 640; sh = 480; break;
    default: return orig;
    }
    if (!orig) return orig;
    int W = (int)i76_display_render_w(), H = (int)i76_display_render_h();
    if (W == sw && H == sh) return orig;
    static uint16_t *rle_buf;
    static uint32_t rle_w, rle_h;
    uint8_t *src = (uint8_t *)malloc((size_t)sw * (size_t)sh);
    if (!src) return orig;
    memset(src, 0, (size_t)sw * (size_t)sh);
    const uint16_t *w = (const uint16_t *)hle_ptr(orig);
    size_t total = (size_t)sw * (size_t)sh, pos = 0;
    while (pos < total) {
        uint16_t v = *w++;
        if (!v) break;
        size_t n = v & 0x7fffu;
        if (!n) break;
        if (n > total - pos) n = total - pos;
        if (v & 0x8000) memset(src + pos, 1, n);
        pos += n;
    }
    if (!rle_buf || rle_w != (uint32_t)W || rle_h != (uint32_t)H) {
        if (rle_buf) hle_free(rle_buf);
        size_t cap = (size_t)W * (size_t)H + 2u;
        rle_buf = (uint16_t *)hle_alloc((uint32_t)(cap * sizeof(uint16_t)));
        if (!rle_buf) { free(src); return orig; }
        rle_w = (uint32_t)W; rle_h = (uint32_t)H;
    }
    uint16_t *out = rle_buf;
    size_t out_n = 0;
    int cur = 0, run = 0;
    for (int y = 0; y < H; y++) {
        int sy = (int)((int64_t)y * sh / H);
        for (int x = 0; x < W; x++) {
            int sx = (int)((int64_t)x * sw / W);
            int black = src[(size_t)sy * (size_t)sw + (size_t)sx] != 0;
            if (black == cur && run < 0x7fff) { run++; continue; }
            if (run) out[out_n++] = (uint16_t)(cur ? (0x8000u | (uint32_t)run) : (uint32_t)run);
            cur = black; run = 1;
        }
    }
    if (run) out[out_n++] = (uint16_t)(cur ? (0x8000u | (uint32_t)run) : (uint32_t)run);
    out[out_n++] = 0;
    free(src);
    return hle_va(rle_buf);
}

void i76_mouse_display_size(int *w, int *h) {
    int idx = (int)MEM32(0x5DD360);
    if (idx < 1 || idx > 7) idx = cur_index();
    if (w) *w = g_modes[idx].w;
    if (h) *h = g_modes[idx].h;
}

static int pick_mode(int dw, int dh) {
    if (dw <= 0 || dh <= 0) return 5;
    double a = (double)dw / (double)dh;
    if (a >= 1.70) {                       /* 16:9 or wider */
        if (dw >= 1600 && dh >= 900) return 1;   /* 1920x1080 (render 1824x1024) */
        if (dw >= 1280 && dh >= 720) return 6;   /* 1280x720 */
        return 5;
    }
    if (a >= 1.50) {                       /* 16:10 */
        if (dw >= 1600 && dh >= 1000) return 2;  /* 1920x1200 (render 1632x1020) */
        if (dw >= 1280 && dh >= 720) return 7;   /* 1280x800 */
        return 5;
    }
    if (dw >= 1024 && dh >= 768) return 3;       /* 1024x768 */
    return 5;
}

/* Rebuild the HUD layout entry for every replaced mode index from the
 * 640x480 layout. */
static void patch_hud_tables(void) {
    static const int changed[] = { 1, 2, 4, 6, 7 };
    for (int t = 0; t < 9; t++) {
        uint32_t base = HUD_TABLES + (uint32_t)t * 0x100u;
        uint32_t src = base + 5u * 0x20u;
        int bx = (int)MEM32(src + 0x08u);
        int by = (int)MEM32(src + 0x0Cu);
        float bsx = bitsf(MEM32(src + 0x18u));
        float bsy = bitsf(MEM32(src + 0x1Cu));
        for (size_t c = 0; c < sizeof changed / sizeof *changed; c++) {
            int i = changed[c];
            uint32_t dst = base + (uint32_t)i * 0x20u;
            for (int k = 0; k < 8; k++) MEM32(dst + (uint32_t)k * 4u) = MEM32(src + (uint32_t)k * 4u);
            MEM32(dst) = 0;                 /* runtime fills the sprite pointer */
            double W = g_modes[i].rw, H = g_modes[i].rh;
            double S = H / 480.0;
            double off = (W - 640.0 * S) * 0.5;
            if (off < 0.0) off = 0.0;
            int nx = (int)llround(off + bx * S);
            int ny = (int)llround(by * S);
            float sx = (float)(bsx * (4.0 * H) / (3.0 * W));
            MEM32(dst + 0x08u) = (uint32_t)nx;
            MEM32(dst + 0x0Cu) = (uint32_t)ny;
            MEM32(dst + 0x18u) = fbits(sx);
            MEM32(dst + 0x1Cu) = fbits(bsy);
        }
    }
}

static void patch_resolution_table(void) {
    for (int i = 1; i <= 7; i++) {
        uint32_t e = RES_TABLE + (uint32_t)i * 0x1Cu;
        MEM32(e + 0x00u) = 0;               /* marked available by enum callback */
        MEM32(e + 0x04u) = 0;
        MEM32(e + 0x08u) = 0;
        MEM32(e + 0x0Cu) = (uint32_t)g_modes[i].w;
        MEM32(e + 0x10u) = (uint32_t)g_modes[i].h;
        MEM32(e + 0x14u) = (uint32_t)g_modes[i].rw;
        MEM32(e + 0x18u) = (uint32_t)g_modes[i].rh;
        MEM32(RES_STRINGS + (uint32_t)i * 4u) = hle_guest_strdup(g_modes[i].label);
        MEM32(SHELL_RES_STRINGS + (uint32_t)i * 4u) = MEM32(RES_STRINGS + (uint32_t)i * 4u);
    }
    /* The widescreen modes replaced the stock 1600x1200 / 1280x1024
     * entries, whose bmask files are not in the GOG archive.  The zoom
     * (binocular) mask builder scales the mask to the active display size,
     * so point every replaced mode at the largest shipped mask
     * (bmask800.msk) instead of a missing file (null deref on zoom). */
    static const char mask800[13] = "bmask800.msk";
    static const int maskmodes[] = { 1, 2, 4, 6, 7 };
    for (size_t c = 0; c < sizeof maskmodes / sizeof *maskmodes; c++)
        memcpy((void*)ADDR(BMASK_NAMES + (uint32_t)maskmodes[c] * 13u), mask800, sizeof mask800);
    /* UI form variant selector: stock modes 1..5 use the 640x480 forms ('6');
     * modes 6/7 shipped the 320x200 ("3") forms, which makes in-game menus
     * (pause/options) load a tiny 128x180 notepad on our replacement
     * 1280x720/1280x800 modes.  Use the 640x480 UI forms for all modes. */
    for (int i = 1; i <= 7; i++) MEM8(0x4F8AAFu + (uint32_t)i) = (uint8_t)'6';
}

static void patch_presets(int idx) {
    static const uint8_t high[16] = {
        0, 1, 1, 1, 1, 1, 2, 2, 1, 1, 2, 1, 3, 2, 1, 1
    };
    for (int p = 0; p < 4; p++) {
        uint32_t a = PRESET_TABLE + (uint32_t)p * 16u;
        for (int k = 0; k < 16; k++)
            MEM8(a + (uint32_t)k) = (uint8_t)(k == 0 ? idx : high[k]);
    }
}

/* Player-def persistence (96-byte I76PLYR.DEF):
 *   0x56 fullscreen flag, 0x57 magic 0x5A, 0x5D magic 0xA5
 *   0x5E API    (0xA0 | api id), 0x5F FPS (0x50 | fps index)
 * The shell and EXE keep separate copies of the same 0x60-byte block. */
#define SHELL_FS      0x10477B6u
#define SHELL_FS_MAG  0x10477B7u
#define SHELL_FS_BACK 0x10477B9u
#define SHELL_FS_MAG2 0x10477BDu
#define SHELL_API     0x10477BEu
#define SHELL_FPS     0x10477BFu
#define EXE_FS        0x654B96u
#define EXE_FS_MAG    0x654B97u
#define EXE_FS_MAG2   0x654B9Du
#define EXE_API       0x654B9Eu
#define EXE_FPS       0x654B9Fu
#define EXE_FS_BACK   0x654BF6u

#define SHELL_MENU_TEMPLATE 0x1057388u
#define SHELL_WIDGET_SZ     0x2Cu
#define SHELL_WIDGETS       27u
#define EXE_FORM            0x4FCB38u
#define EXE_FORM_ROWS       0x4FC7B0u
#define EXE_ROW_SZ          0x3Cu
#define EXE_ROWS            15u

#define API_SOFTWARE 0
#define API_OPENGL   1
#define API_D3D      2
#define API_VULKAN   3
static const char *const g_api_names[4] = { "software", "opengl", "direct3d", "vulkan" };
static const int g_fps_values[6] = { 20, 30, 60, 120, 165, 200 };
#define FPS_COUNT 6
#define FPS_DEFAULT_IDX 2                 /* 60 */

static int g_fullscreen, g_fullscreen_back;
static int g_exe_gd_active;
static int g_api = API_OPENGL, g_api_back = API_OPENGL;
static int g_fps_idx = FPS_DEFAULT_IDX, g_fps_back = FPS_DEFAULT_IDX;
static char g_cfg_path[1024];

/* shared menu strings / value arrays */
static uint32_t g_str_fullscreen, g_str_api, g_str_fps, g_str_adv, g_str_back;
static uint32_t g_values_fs, g_values_api, g_values_fps, g_values_adv, g_values_back;

/* shell chain and state bytes */
static uint32_t g_shell_chain;
static uint32_t g_shell_state_page, g_shell_state_api, g_shell_state_fps;
static int g_shell_page;
#define SHELL_CHAIN_SLOTS 32u
static uint32_t g_shell_page1_fields[SHELL_CHAIN_SLOTS * 11u];
static int g_shell_page1_saved;

/* EXE row tables */
static uint32_t g_exe_rows, g_exe_rows2;
static int g_exe_page;

static int api_count(void) {
#ifdef _WIN32
    return 4;
#else
    return 3;                             /* direct3d is Windows-only */
#endif
}
static int api_choice_to_id(int c) {
#ifdef _WIN32
    if (c < 0 || c > 3) c = 0;
    return c;
#else
    if (c <= 0) return API_SOFTWARE;
    if (c == 1) return API_OPENGL;
    return API_VULKAN;
#endif
}
static int api_id_to_choice(int id) {
#ifdef _WIN32
    if (id < 0 || id > 3) return 1;
    return id;
#else
    if (id == API_SOFTWARE) return 0;
    if (id == API_VULKAN) return 2;
    return 1;
#endif
}
static int api_sanitize(int id) {
#ifdef _WIN32
    return (id >= 0 && id <= 3) ? id : API_OPENGL;
#else
    if (id == API_D3D) return API_OPENGL;
    return (id == API_SOFTWARE || id == API_OPENGL || id == API_VULKAN) ? id : API_OPENGL;
#endif
}

static void cfg_write_guest(void) {
    uint8_t ab = (uint8_t)(0xA0u | (uint32_t)(g_api & 0x0F));
    uint8_t fb = (uint8_t)(0x50u | (uint32_t)(g_fps_idx & 0x0F));
    MEM8(SHELL_API) = ab; MEM8(SHELL_FPS) = fb;
    MEM8(EXE_API) = ab;   MEM8(EXE_FPS) = fb;
}

/* Update our bytes in I76PLYR.DEF immediately (in-game Done); keep the rest
 * of the file untouched. If it does not exist yet, seed it from the EXE's
 * 0x60-byte config copy. */
static void cfg_file_persist_fields(int all) {
    if (!g_cfg_path[0]) return;
    unsigned char b[0x60];
    FILE *f = fopen(g_cfg_path, "rb");
    size_t n = f ? fread(b, 1, sizeof b, f) : 0;
    if (f) fclose(f);
    if (n != sizeof b) {
        for (unsigned i = 0; i < sizeof b; i++) b[i] = MEM8(CFG_BASE + i);
    }
    b[0x56] = (uint8_t)g_fullscreen;
    b[0x57] = 0x5A;
    b[0x5D] = 0xA5;
    if (all) {
        b[0x5E] = (uint8_t)(0xA0u | (uint32_t)(g_api & 0x0F));
        b[0x5F] = (uint8_t)(0x50u | (uint32_t)(g_fps_idx & 0x0F));
    }
    f = fopen(g_cfg_path, "wb");
    if (f) {
        fwrite(b, 1, sizeof b, f);
        fclose(f);
    }
}
static void cfg_file_persist(void) { cfg_file_persist_fields(1); }
static void cfg_file_persist_fullscreen(void) { cfg_file_persist_fields(0); }

static void fs_apply(int on) {
    int prev = g_fullscreen;
    g_fullscreen = on ? 1 : 0;
    MEM8(SHELL_FS) = (uint8_t)g_fullscreen;
    MEM8(SHELL_FS_MAG) = 0x5A;
    MEM8(SHELL_FS_MAG2) = 0xA5;
    MEM8(EXE_FS) = (uint8_t)g_fullscreen;
    MEM8(EXE_FS_MAG) = 0x5A;
    MEM8(EXE_FS_MAG2) = 0xA5;
    if (g_fullscreen != prev) {
        fprintf(stderr, "[display] fullscreen %s\n", g_fullscreen ? "on" : "off");
        cfg_file_persist_fullscreen();
    }
    int cur = 0;
    hle_screen_settings(NULL, &cur);
    if (cur != g_fullscreen) hle_screen_fullscreen(g_fullscreen);
}

static void api_apply(int id) {
    id = api_sanitize(id);
    int prev = g_api;
    g_api = id;
    cfg_write_guest();
    if (g_api != prev) fprintf(stderr, "[display] graphics api %s\n", g_api_names[g_api]);
    hle_screen_set_api(g_api);
    i76_glide_set_api(g_api);
}

static void fps_apply(int idx) {
    if (idx < 0 || idx >= FPS_COUNT) idx = FPS_DEFAULT_IDX;
    int prev = g_fps_idx;
    g_fps_idx = idx;
    cfg_write_guest();
    if (g_fps_idx != prev) fprintf(stderr, "[display] fps limit %d\n", g_fps_values[g_fps_idx]);
    hle_screen_set_fps_limit(g_fps_values[g_fps_idx]);
}

/* ---- shell Graphic Detail widget chain ----------------------------------- */
static uint32_t g_shell_font;

static void shell_label(uint32_t dst, uint32_t x, uint32_t y, uint32_t font, uint32_t str,
                        uint32_t w, uint32_t h) {
    uint32_t keep = MEM32(dst + 0x18u);
    memset(hle_ptr(dst), 0, SHELL_WIDGET_SZ);
    MEM32(dst + 0x00u) = x; MEM32(dst + 0x04u) = y;
    MEM32(dst + 0x08u) = w; MEM32(dst + 0x0Cu) = h;
    MEM32(dst + 0x14u) = font;
    MEM32(dst + 0x18u) = keep;
    MEM32(dst + 0x1Cu) = 0x01012CF0u;
    MEM32(dst + 0x24u) = str;
}

static void shell_value(uint32_t dst, uint32_t x, uint32_t y, uint32_t font,
                        uint32_t values, uint32_t state, uint32_t w, uint32_t h) {
    uint32_t keep = MEM32(dst + 0x18u);
    memset(hle_ptr(dst), 0, SHELL_WIDGET_SZ);
    MEM32(dst + 0x00u) = x; MEM32(dst + 0x04u) = y;
    MEM32(dst + 0x08u) = w; MEM32(dst + 0x0Cu) = h;
    MEM32(dst + 0x14u) = font;
    MEM32(dst + 0x18u) = keep;
    MEM32(dst + 0x1Cu) = 0x01011EC0u;
    MEM32(dst + 0x20u) = 0x01011F70u;
    MEM32(dst + 0x24u) = values; MEM32(dst + 0x28u) = state;
}

static void shell_hide(uint32_t dst) {
    uint32_t keep = MEM32(dst + 0x18u);
    memset(hle_ptr(dst), 0, SHELL_WIDGET_SZ);
    MEM32(dst + 0x00u) = 1000u;           /* off-screen, not the -1 chain terminator */
    MEM32(dst + 0x04u) = 1000u;
    MEM32(dst + 0x18u) = keep;
}

static void shell_build_chain(void) {
    uint32_t src = SHELL_MENU_TEMPLATE, dst = g_shell_chain;
    g_shell_font = MEM32(src + 0x14u);
    memcpy(hle_ptr(dst), hle_ptr(src), 4u * SHELL_WIDGET_SZ);
    shell_label(dst + 4u * SHELL_WIDGET_SZ, 200u, 164u, g_shell_font, g_str_fullscreen,
                0xFFFFFFFFu, 0xFFFFFFFFu);
    shell_value(dst + 5u * SHELL_WIDGET_SZ, 397u, 164u, g_shell_font, g_values_fs, SHELL_FS,
                0xFFFFFFFFu, 0xFFFFFFFFu);
    memcpy(hle_ptr(dst + 6u * SHELL_WIDGET_SZ), hle_ptr(src + 4u * SHELL_WIDGET_SZ),
           10u * SHELL_WIDGET_SZ);
    shell_label(dst + 16u * SHELL_WIDGET_SZ, 200u, 302u, g_shell_font, g_str_adv,
                0xFFFFFFFFu, 0xFFFFFFFFu);
    shell_value(dst + 17u * SHELL_WIDGET_SZ, 397u, 302u, g_shell_font, g_values_adv,
                g_shell_state_page, 0xFFFFFFFFu, 0xFFFFFFFFu);
    memcpy(hle_ptr(dst + 18u * SHELL_WIDGET_SZ), hle_ptr(src + 14u * SHELL_WIDGET_SZ),
           13u * SHELL_WIDGET_SZ);
    uint32_t term = dst + 31u * SHELL_WIDGET_SZ;
    memset(hle_ptr(term), 0, SHELL_WIDGET_SZ);
    MEM32(term) = 0xFFFFFFFFu;
}

static void shell_snapshot_page1(void) {
    uint32_t dst = g_shell_chain;
    for (unsigned i = 0; i < SHELL_CHAIN_SLOTS; i++)
        for (unsigned k = 0; k < 11u; k++) {
            if (k == 6u) continue;            /* preserve live +0x18 text objects */
            g_shell_page1_fields[i * 11u + k] = MEM32(dst + i * SHELL_WIDGET_SZ + k * 4u);
        }
    g_shell_page1_saved = 1;
}

static void shell_restore_page1(void) {
    uint32_t dst = g_shell_chain;
    for (unsigned i = 0; i < SHELL_CHAIN_SLOTS; i++) {
        uint32_t keep = MEM32(dst + i * SHELL_WIDGET_SZ + 0x18u);
        for (unsigned k = 0; k < 11u; k++) {
            if (k == 6u) continue;
            MEM32(dst + i * SHELL_WIDGET_SZ + k * 4u) = g_shell_page1_fields[i * 11u + k];
        }
        MEM32(dst + i * SHELL_WIDGET_SZ + 0x18u) = keep;
    }
}

/* Rewrite the chain fields for page 2 while keeping +0x18 so the shell's
 * next sub_010166F0 pass destroys the old text objects and makes new ones. */
static void shell_show_page2(void) {
    if (!g_shell_page1_saved) shell_snapshot_page1();
    uint32_t dst = g_shell_chain, f = g_shell_font;
    shell_label(dst + 0u * SHELL_WIDGET_SZ, 200u, 118u, f, g_str_api, 260u, 20u);
    shell_value(dst + 1u * SHELL_WIDGET_SZ, 397u, 118u, f, g_values_api, g_shell_state_api, 90u, 20u);
    shell_label(dst + 2u * SHELL_WIDGET_SZ, 200u, 141u, f, g_str_fps, 260u, 20u);
    shell_value(dst + 3u * SHELL_WIDGET_SZ, 397u, 141u, f, g_values_fps, g_shell_state_fps, 90u, 20u);
    shell_label(dst + 16u * SHELL_WIDGET_SZ, 200u, 302u, f, g_str_back, 260u, 20u);
    shell_value(dst + 17u * SHELL_WIDGET_SZ, 397u, 302u, f, g_values_back, g_shell_state_page, 90u, 20u);
    for (unsigned i = 4u; i <= 15u; i++) shell_hide(dst + i * SHELL_WIDGET_SZ);
    for (unsigned i = 18u; i <= 27u; i++) shell_hide(dst + i * SHELL_WIDGET_SZ);
}

static void shell_switch_page(int page) {
    g_shell_page = page ? 1 : 0;
    if (g_shell_page) {
        MEM8(g_shell_state_api) = (uint8_t)api_id_to_choice(g_api);
        MEM8(g_shell_state_fps) = (uint8_t)g_fps_idx;
        shell_show_page2();
    } else {
        shell_restore_page1();
    }
    MEM8(g_shell_state_page) = 0;
}

/* Called from the patched shell value-widget click callback 0x01011F70. */
int i76_shell_widget_click(unsigned widget) {
    if (!widget) return 0;
    uint32_t state = MEM32(widget + 0x28u);
    if (state == g_shell_state_page) {
        shell_switch_page(g_shell_page ? 0 : 1);
        return 1;
    }
    if (state == g_shell_state_api) {
        unsigned n = (unsigned)api_count();
        unsigned c = ((unsigned)MEM8(state) + 1u) % n;
        MEM8(state) = (uint8_t)c;
        api_apply(api_choice_to_id((int)c));
        return 1;
    }
    if (state == g_shell_state_fps) {
        unsigned c = ((unsigned)MEM8(state) + 1u) % FPS_COUNT;
        MEM8(state) = (uint8_t)c;
        fps_apply((int)c);
        return 1;
    }
    return 0;
}

uint32_t i76_shell_menu_build(void) {
    g_api_back = g_api;
    g_fps_back = g_fps_idx;
    g_shell_page = 0;
    g_shell_page1_saved = 0;
    MEM8(g_shell_state_page) = 0;
    MEM8(g_shell_state_api) = (uint8_t)api_id_to_choice(g_api);
    MEM8(g_shell_state_fps) = (uint8_t)g_fps_idx;
    shell_build_chain();
    return g_shell_chain;
}

uint32_t i76_shell_menu_chain(void) { return g_shell_chain; }

/* Shell menu Done / Cancel / Reset hooks. */
void i76_shell_done(void) {
    g_api_back = g_api;
    g_fps_back = g_fps_idx;
    cfg_write_guest();
}

void i76_shell_cancel(void) {
    api_apply(g_api_back);
    fps_apply(g_fps_back);
}

void i76_shell_reset(void) {
    api_apply(API_OPENGL);
    fps_apply(FPS_DEFAULT_IDX);
    MEM8(g_shell_state_api) = (uint8_t)api_id_to_choice(g_api);
    MEM8(g_shell_state_fps) = (uint8_t)g_fps_idx;
}

/* ---- EXE Graphic Detail rows --------------------------------------------- */
static uint32_t exe_make_row(uint32_t dst, uint32_t flags, uint32_t label,
                             uint32_t id, uint32_t count, uint32_t values) {
    memset(hle_ptr(dst), 0, EXE_ROW_SZ);
    MEM32(dst + 0x00u) = flags;
    MEM32(dst + 0x04u) = label;
    MEM32(dst + 0x08u) = 0x00496210u;
    MEM32(dst + 0x0Cu) = id;
    MEM32(dst + 0x10u) = count;
    MEM32(dst + 0x14u) = values;
    return dst;
}

static void exe_set_page(int page) {
    g_exe_page = page ? 1 : 0;
    MEM32(EXE_FORM + 0x18u) = g_exe_page ? g_exe_rows2 : g_exe_rows;
    MEM32(EXE_FORM + 0x1Cu) = g_exe_page ? 5u : (EXE_ROWS + 2u);
    MEM32(EXE_FORM + 0x20u) = 0u;
    if (g_exe_page) {
        MEM32(g_exe_rows2 + 0u * EXE_ROW_SZ + 0x18u) = (uint32_t)api_id_to_choice(g_api);
        MEM32(g_exe_rows2 + 1u * EXE_ROW_SZ + 0x18u) = (uint32_t)g_fps_idx;
        MEM32(g_exe_rows2 + 2u * EXE_ROW_SZ + 0x18u) = 0u;
    } else {
        MEM32(g_exe_rows + 2u * EXE_ROW_SZ + 0x18u) = (uint32_t)g_fullscreen;
        MEM32(g_exe_rows + 8u * EXE_ROW_SZ + 0x18u) = 0u;
    }
}

void i76_exe_form_open(unsigned form) {
    if (form != EXE_FORM) { g_exe_gd_active = 0; return; }
    g_exe_gd_active = 1;
    g_fullscreen_back = g_fullscreen;
    g_api_back = g_api;
    g_fps_back = g_fps_idx;
    MEM8(EXE_FS_BACK) = (uint8_t)g_fullscreen;
    exe_set_page(0);
}

void i76_exe_done(void) {
    if (!g_exe_gd_active) return;
    g_exe_gd_active = 0;
    g_fullscreen_back = g_fullscreen;
    g_api_back = g_api;
    g_fps_back = g_fps_idx;
    MEM8(EXE_FS_BACK) = (uint8_t)g_fullscreen;
    cfg_write_guest();
    cfg_file_persist();
}

void i76_exe_cancel(void) {
    if (!g_exe_gd_active) return;
    g_exe_gd_active = 0;
    fs_apply(g_fullscreen_back);
    api_apply(g_api_back);
    fps_apply(g_fps_back);
}

/* EXE Graphic Detail custom row handler, called from the patched Clouds
 * handler 0x496210 for our row ids 1, 2, 3 and 9. */
int i76_exe_row(unsigned row, unsigned action) {
    if (!row) return 1;
    uint32_t id = MEM32(row + 0x0Cu);
    switch (id) {
    case 3:                                 /* Fullscreen */
        switch (action) {
        case 6:
            MEM32(row + 0x18u) = (uint32_t)g_fullscreen;
            MEM8(EXE_FS_BACK) = (uint8_t)g_fullscreen;
            break;
        case 7:
            fs_apply((int)(MEM32(row + 0x18u) & 1u));
            break;
        case 8:
            MEM8(EXE_FS_BACK) = (uint8_t)g_fullscreen;
            fs_apply(g_fullscreen);
            break;
        case 9: {
            int val = MEM8(EXE_FS_BACK) & 1;
            MEM32(row + 0x18u) = (uint32_t)val;
            fs_apply(val);
            break;
        }
        }
        break;
    case 9:                                 /* Advanced / Back */
        if (action == 7) {
            if (!g_exe_page) {
                exe_set_page(1);
            } else {
                exe_set_page(0);
                /* refresh fullscreen row value from live state */
                MEM32(g_exe_rows + 2u * EXE_ROW_SZ + 0x18u) = (uint32_t)g_fullscreen;
            }
        }
        break;
    case 1:                                 /* Graphics API (page 2) */
        switch (action) {
        case 6:
            MEM32(row + 0x18u) = (uint32_t)api_id_to_choice(g_api);
            break;
        case 7: {
            unsigned c = MEM32(row + 0x18u) % (unsigned)api_count();
            MEM32(row + 0x18u) = c;
            api_apply(api_choice_to_id((int)c));
            break;
        }
        case 8:
            g_api_back = g_api;
            cfg_write_guest();
            break;
        case 9:
            api_apply(g_api_back);
            MEM32(row + 0x18u) = (uint32_t)api_id_to_choice(g_api);
            break;
        }
        break;
    case 2:                                 /* FPS Limit (page 2) */
        switch (action) {
        case 6:
            MEM32(row + 0x18u) = (uint32_t)g_fps_idx;
            break;
        case 7: {
            unsigned c = MEM32(row + 0x18u) % FPS_COUNT;
            MEM32(row + 0x18u) = c;
            fps_apply((int)c);
            break;
        }
        case 8:
            g_fps_back = g_fps_idx;
            cfg_write_guest();
            break;
        case 9:
            fps_apply(g_fps_back);
            MEM32(row + 0x18u) = (uint32_t)g_fps_idx;
            break;
        }
        break;
    }
    return 1;
}

/* Called at the end of the EXE's config load (sub_004970F0). */
void i76_display_on_config_load(void) {
    unsigned char v = MEM8(EXE_FS), m1 = MEM8(EXE_FS_MAG), m2 = MEM8(EXE_FS_MAG2);
    int val = g_fullscreen;
    if (m1 == 0x5A && m2 == 0xA5 && v <= 1) val = v & 1;
    fs_apply(val);
    unsigned char ab = MEM8(EXE_API), fb = MEM8(EXE_FPS);
    if ((ab & 0xF0u) == 0xA0u && (ab & 0x0Fu) <= 3u) api_apply(api_sanitize(ab & 0x0Fu));
    else cfg_write_guest();
    if ((fb & 0xF0u) == 0x50u && (fb & 0x0Fu) < FPS_COUNT) fps_apply(fb & 0x0Fu);
    else cfg_write_guest();
}

/* Called from the patched shell config load (sub_01016F70). */
void i76_cfg_shell_loaded(void) {
    unsigned char ab = MEM8(SHELL_API), fb = MEM8(SHELL_FPS);
    if ((ab & 0xF0u) == 0xA0u && (ab & 0x0Fu) <= 3u) api_apply(api_sanitize(ab & 0x0Fu));
    if ((fb & 0xF0u) == 0x50u && (fb & 0x0Fu) < FPS_COUNT) fps_apply(fb & 0x0Fu);
    cfg_write_guest();
}

/* The EXE fills its original row-table label pointers at runtime (from the
 * localized string table); our copied tables were made before that ran, so
 * keep the original rows' label pointers mirrored into the copies. */
static void sync_exe_labels(void) {
    if (!g_exe_rows) return;
    uint32_t orig = EXE_FORM_ROWS;
    uint32_t tables[2] = { g_exe_rows, g_exe_rows2 };
    unsigned counts[2] = { EXE_ROWS + 2u, 5u };
    for (unsigned i = 0; i < EXE_ROWS; i++) {
        uint32_t o = orig + i * EXE_ROW_SZ;
        uint32_t id = MEM32(o + 0x0Cu);
        uint32_t lbl = MEM32(o + 0x04u);
        if (!lbl) continue;
        for (int t = 0; t < 2; t++) {
            for (unsigned j = 0; j < counts[t]; j++) {
                uint32_t r = tables[t] + j * EXE_ROW_SZ;
                if (MEM32(r + 0x0Cu) == id && MEM32(r + 0x04u) == 0) {
                    MEM32(r + 0x04u) = lbl;
                    break;
                }
            }
        }
    }
}

static void pump_state(void) {
    sync_exe_labels();
    /* fullscreen */
    int cur = 0;
    hle_screen_settings(NULL, &cur);
    int vsh = -1, vex = -1;
    if (MEM8(SHELL_FS_MAG) == 0x5A && MEM8(SHELL_FS_MAG2) == 0xA5)
        vsh = MEM8(SHELL_FS) & 1;
    if (MEM8(EXE_FS_MAG) == 0x5A && MEM8(EXE_FS_MAG2) == 0xA5)
        vex = MEM8(EXE_FS) & 1;
    int want = g_fullscreen;
    if (vsh >= 0 && vsh != g_fullscreen) want = vsh;
    else if (vsh < 0 && vex >= 0 && vex != g_fullscreen) want = vex;
    else if (cur != g_fullscreen) want = cur;     /* F11 / host toggle */
    if (want != g_fullscreen) fs_apply(want);
    else {
        MEM8(SHELL_FS) = (uint8_t)g_fullscreen;
        MEM8(SHELL_FS_MAG) = 0x5A; MEM8(SHELL_FS_MAG2) = 0xA5;
        MEM8(EXE_FS) = (uint8_t)g_fullscreen;
        MEM8(EXE_FS_MAG) = 0x5A; MEM8(EXE_FS_MAG2) = 0xA5;
    }
    /* API + FPS: pick up changes made through the shell/EXE config copies */
    int sa = -1, sf = -1, ea = -1, ef = -1;
    unsigned char sb = MEM8(SHELL_API), sfb = MEM8(SHELL_FPS);
    unsigned char eb = MEM8(EXE_API), efb = MEM8(EXE_FPS);
    if ((sb & 0xF0u) == 0xA0u && (sb & 0x0Fu) <= 3u) sa = api_sanitize(sb & 0x0Fu);
    if ((sfb & 0xF0u) == 0x50u && (sfb & 0x0Fu) < FPS_COUNT) sf = sfb & 0x0Fu;
    if ((eb & 0xF0u) == 0xA0u && (eb & 0x0Fu) <= 3u) ea = api_sanitize(eb & 0x0Fu);
    if ((efb & 0xF0u) == 0x50u && (efb & 0x0Fu) < FPS_COUNT) ef = efb & 0x0Fu;
    int wa = sa >= 0 ? sa : ea, wf = sf >= 0 ? sf : ef;
    if (wa >= 0 && wa != g_api) api_apply(wa);
    if (wf >= 0 && wf != g_fps_idx) fps_apply(wf);
    if (wa < 0 || wf < 0 || wa != g_api || wf != g_fps_idx) cfg_write_guest();
}

static int read_cfg(const char *game_dir, unsigned char b[0x60]) {
    char path[1024];
    snprintf(path, sizeof path, "%s/I76PLYR.DEF", game_dir ? game_dir : "game");
    snprintf(g_cfg_path, sizeof g_cfg_path, "%s", path);
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    size_t n = fread(b, 1, 0x60, f);
    fclose(f);
    return n == 0x60;
}

/* Called before hle_screen_open so the initial SDL renderer is the saved one. */
void i76_display_preinit(const char *game_dir) {
    unsigned char b[0x60];
    g_fullscreen = 0;
    g_api = API_OPENGL;
    g_fps_idx = FPS_DEFAULT_IDX;
    if (read_cfg(game_dir, b)) {
        if (b[0x57] == 0x5A && b[0x5D] == 0xA5 && b[0x56] <= 1)
            g_fullscreen = b[0x56] & 1;
        if ((b[0x5E] & 0xF0u) == 0xA0u && (b[0x5E] & 0x0Fu) <= 3u)
            g_api = api_sanitize(b[0x5E] & 0x0Fu);
        if ((b[0x5F] & 0xF0u) == 0x50u && (b[0x5F] & 0x0Fu) < FPS_COUNT)
            g_fps_idx = b[0x5F] & 0x0Fu;
    }
    const char *e = getenv("I76_API");
    if (e && *e) {
        for (int i = 0; i < 4; i++) if (!strcasecmp(e, g_api_names[i])) g_api = i;
        g_api = api_sanitize(g_api);
    }
    e = getenv("I76_FPS");
    if (e && *e) {
        int v = atoi(e);
        for (int i = 0; i < FPS_COUNT; i++) if (v == g_fps_values[i]) g_fps_idx = i;
    }
    cfg_write_guest();
    hle_screen_set_api(g_api);
    i76_glide_set_api(g_api);
    hle_screen_set_fps_limit(g_fps_values[g_fps_idx]);
}

static void setup_menus(void) {
    /* shared strings */
    g_str_fullscreen = hle_guest_strdup("Fullscreen");
    g_str_api = hle_guest_strdup("Graphics API");
    g_str_fps = hle_guest_strdup("FPS Limit");
    g_str_adv = hle_guest_strdup("Advanced");
    g_str_back = hle_guest_strdup("Back");

    uint32_t s_off = hle_guest_strdup("Off"), s_on = hle_guest_strdup("On");
    g_values_fs = hle_va(hle_alloc(8u));
    MEM32(g_values_fs) = s_off; MEM32(g_values_fs + 4u) = s_on;

    g_values_api = hle_va(hle_alloc(4u * 4u));
    for (int c = 0; c < api_count(); c++) {
        uint32_t s = hle_guest_strdup(g_api_names[api_choice_to_id(c)]);
        MEM32(g_values_api + (uint32_t)c * 4u) = s;
    }
    g_values_fps = hle_va(hle_alloc(FPS_COUNT * 4u));
    for (int i = 0; i < FPS_COUNT; i++) {
        char buf[16];
        snprintf(buf, sizeof buf, "%d", g_fps_values[i]);
        MEM32(g_values_fps + (uint32_t)i * 4u) = hle_guest_strdup(buf);
    }
    g_values_adv = hle_va(hle_alloc(4u));
    MEM32(g_values_adv) = hle_guest_strdup("Open >");
    g_values_back = hle_va(hle_alloc(4u));
    MEM32(g_values_back) = hle_guest_strdup("< Back");

    /* shell chain + state bytes */
    g_shell_chain = hle_va(hle_alloc(SHELL_CHAIN_SLOTS * SHELL_WIDGET_SZ));
    g_shell_state_page = hle_va(hle_alloc(4u));
    g_shell_state_api = hle_va(hle_alloc(4u));
    g_shell_state_fps = hle_va(hle_alloc(4u));
    memset(hle_ptr(g_shell_state_page), 0, 4u);
    memset(hle_ptr(g_shell_state_api), 0, 4u);
    memset(hle_ptr(g_shell_state_fps), 0, 4u);

    /* EXE page 1: 15 original rows + Fullscreen (row 3) + Advanced (row 9) */
    uint32_t old = EXE_FORM_ROWS;
    g_exe_rows = hle_va(hle_alloc((EXE_ROWS + 2u) * EXE_ROW_SZ));
    uint32_t nw = g_exe_rows;
    memcpy(hle_ptr(nw), hle_ptr(old), 2u * EXE_ROW_SZ);
    exe_make_row(nw + 2u * EXE_ROW_SZ, 0x8u, g_str_fullscreen, 3u, 2u, g_values_fs);
    memcpy(hle_ptr(nw + 3u * EXE_ROW_SZ), hle_ptr(old + 2u * EXE_ROW_SZ), 5u * EXE_ROW_SZ);
    exe_make_row(nw + 8u * EXE_ROW_SZ, 0x8u, g_str_adv, 9u, 1u, g_values_adv);
    memcpy(hle_ptr(nw + 9u * EXE_ROW_SZ), hle_ptr(old + 7u * EXE_ROW_SZ), 8u * EXE_ROW_SZ);

    /* EXE page 2: Graphics API, FPS Limit, Back, Done, Cancel */
    g_exe_rows2 = hle_va(hle_alloc(5u * EXE_ROW_SZ));
    uint32_t p2 = g_exe_rows2;
    exe_make_row(p2 + 0u * EXE_ROW_SZ, 0x8u, g_str_api, 1u, (uint32_t)api_count(), g_values_api);
    exe_make_row(p2 + 1u * EXE_ROW_SZ, 0x8u, g_str_fps, 2u, FPS_COUNT, g_values_fps);
    exe_make_row(p2 + 2u * EXE_ROW_SZ, 0x8u, g_str_back, 9u, 1u, g_values_back);
    memcpy(hle_ptr(p2 + 3u * EXE_ROW_SZ), hle_ptr(old + 13u * EXE_ROW_SZ), 2u * EXE_ROW_SZ);
    MEM32(EXE_FORM + 0x18u) = nw;
    MEM32(EXE_FORM + 0x1Cu) = EXE_ROWS + 2u;
    MEM32(EXE_FORM + 0x20u) = 0u;
}

void i76_display_setup(const char *game_dir) {
    int dw = 0, dh = 0;
    if (!hle_screen_desktop(&dw, &dh)) dw = dh = 0;
    int idx = pick_mode(dw, dh);
    const char *env = getenv("I76_RES");
    if (env && *env) {
        int v = atoi(env);
        if (v >= 1 && v <= 7) idx = v;
        else fprintf(stderr, "[display] I76_RES=%s ignored (index 1..7)\n", env);
    }
    unsigned char b[0x60];
    int has_cfg = read_cfg(game_dir, b);
    g_initial_idx = idx;
    int cur_fs = 0;
    hle_screen_settings(NULL, &cur_fs);
    if (has_cfg) {
        if (b[0x40] >= 1 && b[0x40] <= 7) g_initial_idx = b[0x40];
        if (b[0x57] == 0x5A && b[0x5D] == 0xA5 && b[0x56] <= 1)
            g_fullscreen = b[0x56] & 1;
    }
    if (cur_fs) g_fullscreen = 1;           /* --fullscreen CLI override */
    patch_resolution_table();
    patch_hud_tables();
    patch_presets(idx);
    { extern void i76_engine_detail_setup(void); i76_engine_detail_setup(); }
    setup_menus();
    fs_apply(g_fullscreen);
    api_apply(g_api);
    fps_apply(g_fps_idx);
    fprintf(stderr, "[display] desktop %dx%d, default mode %d (%dx%d, render %dx%d, %s), fullscreen %s, api %s, fps %d, I76PLYR.DEF %s\n",
            dw, dh, idx, g_modes[idx].w, g_modes[idx].h, g_modes[idx].rw, g_modes[idx].rh,
            g_modes[idx].label, g_fullscreen ? "on" : "off", g_api_names[g_api],
            g_fps_values[g_fps_idx],
            has_cfg ? "present (keeping saved settings)" : "absent (first start: high defaults)");
    i76_display_update_aspect();
}

/* Frame pacing for the game's DirectDraw primary draws (I76 does not Flip or
 * wait for vblank; it draws straight to the primary surface). */
void i76_fps_gate(void) {
    static struct timespec last;
    static int have;
    int fps = g_fps_values[g_fps_idx];
    if (fps <= 0) return;
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    if (have) {
        double due = (double)last.tv_sec + (double)last.tv_nsec / 1e9 + 1.0 / (double)fps;
        double cur = (double)now.tv_sec + (double)now.tv_nsec / 1e9;
        if (cur < due) {
            double wait = due - cur;
            if (wait > 0.002) {
                double t = wait - 0.002;
                struct timespec ts = { (time_t)t, (long)((t - (double)(time_t)t) * 1e9) };
                hle_block_begin();
                nanosleep(&ts, NULL);
                hle_block_end();
            }
            do {
                clock_gettime(CLOCK_MONOTONIC, &now);
                cur = (double)now.tv_sec + (double)now.tv_nsec / 1e9;
            } while (cur < due);
            last = now;
            return;
        }
    }
    last = now;
    have = 1;
}

/* Far visibility range: original world far clip is 600 m; extend it so
 * terrain/mountains stay visible further away. */
uint32_t i76_extend_far_clip(uint32_t bits) {
    float f;
    memcpy(&f, &bits, 4);
    if (f > 0.0f && f < 1500.0f) return fbits(1500.0f);
    return bits;
}

/* T03 vehicle headlights: all hlight instances share the stock HEADLT.MAP
 * 8-vertex beam footprint, which ends 20 m ahead of the lamp.  Stretch the
 * forward (local z) axis x10 (200 m throw) while widening the cone only
 * modestly, so it reads as a long narrow beam down the road rather than a
 * giant flat wedge.  The shared vertex pool is scaled in place once per load;
 * the unscaled-mesh check rescales it if a later mission reloads the resource. */
void i76_hlight_stretch(unsigned root) {
    if (!root) return;
    int n = (int)MEM32(root + 4);
    uint32_t p = MEM32(root + 0xCu);
    if (n != 8 || !p) return;
    float v[24];
    memcpy(v, (void*)ADDR(p), sizeof v);
    if (fabsf(v[2] - 20.0f) > 0.25f || fabsf(v[4 * 3 + 2]) > 0.25f) return;
    for (int i = 0; i < 8; i++) {
        v[i * 3 + 0] *= 2.0f;
        v[i * 3 + 2] *= 10.0f;
    }
    memcpy((void*)ADDR(p), v, sizeof v);
}

void i76_display_update_aspect(void) {
    pump_state();
    int idx = cur_index();
    double D = (double)g_modes[idx].rw / (double)g_modes[idx].rh;
    float cst = (float)(4.0 / D);
    MEM32(0x4BC510u) = fbits(cst);
    double k = 0.75 * D;
    double f90 = 2.0 * atan(k);
    double f120 = 2.0 * atan(k * tan(120.0 * 3.14159265358979323846 / 360.0));
    double mx = f120 > f90 ? f120 : f90;
    double clamp = mx + 0.08;
    if (clamp < 2.3561944901923448) clamp = 2.3561944901923448;
    MEM32(0x4BE5ACu) = fbits((float)clamp);
}

/* Current render aspect ratio (render width / height), used by engine.c's
 * HUD sprite squeeze. */
float i76_hud_aspect(void) {
    int idx = cur_index();
    return (float)g_modes[idx].rw / (float)g_modes[idx].rh;
}

/* Widen a 4:3 horizontal FOV for the current render aspect (Hor+). */
uint32_t i76_fov_bits(uint32_t base_bits) {
    int idx = cur_index();
    double D = (double)g_modes[idx].rw / (double)g_modes[idx].rh;
    double base = bitsf(base_bits);
    double out = 2.0 * atan(0.75 * D * tan(base * 0.5));
    return fbits((float)out);
}
