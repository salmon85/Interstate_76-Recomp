/*
 * display.c - widescreen/high-resolution modes and first-start defaults.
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
#include <unistd.h>
#include "win32hle.h"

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

/* Fullscreen option, persisted in the unused player-def bytes 0x56/0x57/0x5D.
 * 0x56/0x57 live in the shell's copy (0x10477B6/7) and the EXE's copy
 * (0x654B96/7); 0x5D is the second magic byte (0x10477BD / 0x654B9D). */
#define SHELL_FS      0x10477B6u
#define SHELL_FS_MAG  0x10477B7u
#define SHELL_FS_BACK 0x10477B9u
#define SHELL_FS_MAG2 0x10477BDu
#define EXE_FS        0x654B96u
#define EXE_FS_MAG    0x654B97u
#define EXE_FS_MAG2   0x654B9Du
#define EXE_FS_BACK   0x654BF6u

#define SHELL_MENU_TEMPLATE 0x1057388u
#define SHELL_WIDGET_SZ     0x2Cu
#define SHELL_WIDGETS       27u
#define EXE_FORM            0x4FCB38u
#define EXE_FORM_ROWS       0x4FC7B0u
#define EXE_ROW_SZ          0x3Cu
#define EXE_ROWS            15u

static int g_fullscreen;
static uint32_t g_shell_chain, g_shell_label, g_shell_values, g_shell_off, g_shell_on;
static uint32_t g_exe_rows, g_exe_label, g_exe_values, g_exe_off, g_exe_on;

static void fs_apply(int on) {
    int prev = g_fullscreen;
    g_fullscreen = on ? 1 : 0;
    MEM8(SHELL_FS) = (uint8_t)g_fullscreen;
    MEM8(SHELL_FS_MAG) = 0x5A;
    MEM8(SHELL_FS_MAG2) = 0xA5;
    MEM8(EXE_FS) = (uint8_t)g_fullscreen;
    MEM8(EXE_FS_MAG) = 0x5A;
    MEM8(EXE_FS_MAG2) = 0xA5;
    if (g_fullscreen != prev) fprintf(stderr, "[display] fullscreen %s\n", g_fullscreen ? "on" : "off");
    int cur = 0;
    hle_screen_settings(NULL, &cur);
    if (cur != g_fullscreen) hle_screen_fullscreen(g_fullscreen);
}

/* Build the shell Graphic Detail widget chain with a Fullscreen row inserted
 * at the blank visual row 3 (y = 164), then return its guest address. */
uint32_t i76_shell_menu_build(void) {
    uint32_t src = SHELL_MENU_TEMPLATE, dst = g_shell_chain;
    uint32_t font = MEM32(src + 0x14u);
    memcpy(hle_ptr(dst), hle_ptr(src), 4u * SHELL_WIDGET_SZ);
    uint32_t w = dst + 4u * SHELL_WIDGET_SZ;
    uint32_t v = w + SHELL_WIDGET_SZ;
    memset(hle_ptr(w), 0, 2u * SHELL_WIDGET_SZ);
    MEM32(w + 0x00u) = 200u; MEM32(w + 0x04u) = 164u;
    MEM32(w + 0x08u) = 0xFFFFFFFFu; MEM32(w + 0x0Cu) = 0xFFFFFFFFu;
    MEM32(w + 0x14u) = font; MEM32(w + 0x1Cu) = 0x01012CF0u; MEM32(w + 0x24u) = g_shell_label;
    MEM32(v + 0x00u) = 397u; MEM32(v + 0x04u) = 164u;
    MEM32(v + 0x08u) = 0xFFFFFFFFu; MEM32(v + 0x0Cu) = 0xFFFFFFFFu;
    MEM32(v + 0x14u) = font;
    MEM32(v + 0x1Cu) = 0x01011EC0u; MEM32(v + 0x20u) = 0x01011F70u;
    MEM32(v + 0x24u) = g_shell_values; MEM32(v + 0x28u) = SHELL_FS;
    memcpy(hle_ptr(dst + 6u * SHELL_WIDGET_SZ),
           hle_ptr(src + 4u * SHELL_WIDGET_SZ),
           (SHELL_WIDGETS - 4u) * SHELL_WIDGET_SZ);
    uint32_t term = dst + (SHELL_WIDGETS + 2u) * SHELL_WIDGET_SZ;
    memset(hle_ptr(term), 0, SHELL_WIDGET_SZ);
    MEM32(term) = 0xFFFFFFFFu;
    return dst;
}

uint32_t i76_shell_menu_chain(void) { return g_shell_chain; }

/* EXE Graphic Detail row id 3 ("Fullscreen") handler, called from the
 * patched Clouds row handler 0x496210. */
int i76_fullscreen_row(unsigned row, unsigned action) {
    switch (action) {
    case 6:                                 /* form open: read live state */
        MEM32(row + 0x18u) = (uint32_t)g_fullscreen;
        MEM8(EXE_FS_BACK) = (uint8_t)g_fullscreen;
        break;
    case 7:                                 /* value changed: apply live */
        fs_apply((int)(MEM32(row + 0x18u) & 1u));
        break;
    case 8:                                 /* Done: commit/apply */
        MEM8(EXE_FS_BACK) = (uint8_t)g_fullscreen;
        fs_apply(g_fullscreen);
        break;
    case 9: {                               /* Cancel: restore backup */
        int val = MEM8(EXE_FS_BACK) & 1;
        MEM32(row + 0x18u) = (uint32_t)val;
        fs_apply(val);
        break;
    }
    }
    return 1;
}

/* Called at the end of the EXE's config load (sub_004970F0). */
void i76_display_on_config_load(void) {
    unsigned char v = MEM8(EXE_FS), m1 = MEM8(EXE_FS_MAG), m2 = MEM8(EXE_FS_MAG2);
    int val = g_fullscreen;
    if (m1 == 0x5A && m2 == 0xA5 && v <= 1) val = v & 1;
    fs_apply(val);
}

static void setup_fullscreen_menus(void) {
    /* shell chain copy + strings/value array */
    g_shell_chain = hle_va(hle_alloc(30u * SHELL_WIDGET_SZ));
    g_shell_label = hle_guest_strdup("Fullscreen");
    g_shell_off = hle_guest_strdup("Off");
    g_shell_on = hle_guest_strdup("On");
    g_shell_values = hle_va(hle_alloc(8u));
    MEM32(g_shell_values) = g_shell_off;
    MEM32(g_shell_values + 4u) = g_shell_on;

    /* EXE row table copy with the Fullscreen row inserted before id 4 */
    g_exe_rows = hle_va(hle_alloc((EXE_ROWS + 1u) * EXE_ROW_SZ));
    g_exe_label = hle_guest_strdup("Fullscreen");
    g_exe_off = hle_guest_strdup("Off");
    g_exe_on = hle_guest_strdup("On");
    g_exe_values = hle_va(hle_alloc(8u));
    MEM32(g_exe_values) = g_exe_off;
    MEM32(g_exe_values + 4u) = g_exe_on;
    uint32_t old = EXE_FORM_ROWS, nw = g_exe_rows;
    memcpy(hle_ptr(nw), hle_ptr(old), 2u * EXE_ROW_SZ);
    uint32_t row = nw + 2u * EXE_ROW_SZ;
    memset(hle_ptr(row), 0, EXE_ROW_SZ);
    MEM32(row + 0x00u) = 0x8u;
    MEM32(row + 0x04u) = g_exe_label;
    MEM32(row + 0x08u) = 0x00496210u;
    MEM32(row + 0x0Cu) = 3u;
    MEM32(row + 0x10u) = 2u;
    MEM32(row + 0x14u) = g_exe_values;
    memcpy(hle_ptr(nw + 3u * EXE_ROW_SZ), hle_ptr(old + 2u * EXE_ROW_SZ),
           (EXE_ROWS - 2u) * EXE_ROW_SZ);
    MEM32(EXE_FORM + 0x18u) = nw;
    MEM32(EXE_FORM + 0x1Cu) = EXE_ROWS + 1u;
}

static void pump_fullscreen(void) {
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
    char path[1024];
    snprintf(path, sizeof path, "%s/I76PLYR.DEF", game_dir ? game_dir : "game");
    int has_cfg = access(path, R_OK) == 0;
    g_initial_idx = idx;
    g_fullscreen = 0;
    int cur_fs = 0;
    hle_screen_settings(NULL, &cur_fs);
    if (has_cfg) {
        FILE *f = fopen(path, "rb");
        if (f) {
            unsigned char b[0x60];
            size_t n = fread(b, 1, sizeof b, f);
            fclose(f);
            if (n == sizeof b) {
                if (b[0x40] >= 1 && b[0x40] <= 7) g_initial_idx = b[0x40];
                if (b[0x57] == 0x5A && b[0x5D] == 0xA5 && b[0x56] <= 1)
                    g_fullscreen = b[0x56] & 1;
            }
        }
    }
    if (cur_fs) g_fullscreen = 1;           /* --fullscreen CLI override */
    patch_resolution_table();
    patch_hud_tables();
    patch_presets(idx);
    /* Terrain Detail pass (sub_0045C380): 120 m detail radius -> 600 m. */
    MEM32(0x4BE0D0u) = fbits(600.0f);
    setup_fullscreen_menus();
    fs_apply(g_fullscreen);
    fprintf(stderr, "[display] desktop %dx%d, default mode %d (%dx%d, render %dx%d, %s), fullscreen %s, I76PLYR.DEF %s\n",
            dw, dh, idx, g_modes[idx].w, g_modes[idx].h, g_modes[idx].rw, g_modes[idx].rh,
            g_modes[idx].label, g_fullscreen ? "on" : "off",
            has_cfg ? "present (keeping saved settings)" : "absent (first start: high defaults)");
    i76_display_update_aspect();
}

/* Far visibility range: original world far clip is 600 m; extend it so
 * terrain/mountains stay visible further away. */
uint32_t i76_extend_far_clip(uint32_t bits) {
    float f;
    memcpy(&f, &bits, 4);
    if (f > 0.0f && f < 1500.0f) return fbits(1500.0f);
    return bits;
}

void i76_display_update_aspect(void) {
    pump_fullscreen();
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

/* Widen a 4:3 horizontal FOV for the current render aspect (Hor+). */
uint32_t i76_fov_bits(uint32_t base_bits) {
    int idx = cur_index();
    double D = (double)g_modes[idx].rw / (double)g_modes[idx].rh;
    double base = bitsf(base_bits);
    double out = 2.0 * atan(0.75 * D * tan(base * 0.5));
    return fbits((float)out);
}
