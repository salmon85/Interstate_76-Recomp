/*
 * Interstate '76 - the native Linux host.
 *
 * The lifted C of the game's modules (run_lift.py) on pcrecomp's
 * runtime/win32hle: each is mapped and bound to the others (loader.c), and
 * every other import is win32hle's or this host's (shims.c, msvcrt.c). The
 * guest's memory is one 4 GB block of the host's; the game folder is drive
 * C:. A 64-bit host (the based win32hle memory model).
 */
#define _GNU_SOURCE
#include <limits.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <sys/mman.h>

#include "win32hle.h"
#include "host.h"
#include "i76.h"
#include "importer.h"
#include "glide.h"
#include <pthread.h>
static volatile int g_watch_armed;
static void *g_watch_page;
#ifndef _WIN32
#include <ucontext.h>
#include <execinfo.h>
#endif

int i76_headless, i76_frames;
const char *i76_shot;
static char g_orig_cwd[PATH_MAX];
static const char *abs_path(const char *s) {
    static char bufs[8][PATH_MAX]; static int k;
    char *b = bufs[k++ & 7];
    int abs = s[0] == '/' || (s[0] && s[1] == ':');
    if (abs || !g_orig_cwd[0]) snprintf(b, PATH_MAX, "%s", s);
    else snprintf(b, PATH_MAX, "%s/%s", g_orig_cwd, s);
    return b;
}
static long g_frames;
static const char *g_dump_every_ms;
static uint32_t g_start_ms;

#define SHOT_W 1280
#define SHOT_H 960
static void frame_rgb(const uint8_t *px, int w, int h, int pitch, int bpp, const uint32_t *pal,
                      uint8_t *rgb, int ow, int oh) {
    for (int y = 0; y < oh; y++) {
        int sy = y * h / oh;
        for (int x = 0; x < ow; x++) {
            int sx = x * w / ow;
            uint8_t r = 0, g = 0, b = 0;
            if (bpp == 8) {
                uint32_t e = pal ? pal[px[(size_t)sy * pitch + sx]] : 0;
                r = (uint8_t)(e & 0xff); g = (uint8_t)((e >> 8) & 0xff); b = (uint8_t)((e >> 16) & 0xff);
            } else if (bpp == 16) {
                uint16_t p = *(const uint16_t *)(px + (size_t)sy * pitch + 2 * sx);
                r = (uint8_t)((p >> 11) << 3), g = (uint8_t)(((p >> 5) & 63) << 2), b = (uint8_t)((p & 31) << 3);
            } else if (bpp >= 24) {
                const uint8_t *q = px + (size_t)sy * pitch + (size_t)sx * (bpp / 8);
                r = q[2]; g = q[1]; b = q[0];
            }
            uint8_t *o = rgb + ((size_t)(oh - 1 - y) * ow + x) * 3;
            o[0] = b; o[1] = g; o[2] = r;
        }
    }
}
static int write_bmp(const char *path, const uint8_t *rgb, int w, int h) {
    uint32_t row = (uint32_t)((w * 3 + 3) & ~3), size = 54 + row * (uint32_t)h;
    uint8_t hdr[54] = { 'B', 'M' };
    memcpy(hdr + 2, &size, 4);
    hdr[10] = 54, hdr[14] = 40;
    memcpy(hdr + 18, &w, 4); memcpy(hdr + 22, &h, 4);
    hdr[26] = 1, hdr[28] = 24;
    FILE *f = fopen(path, "wb");
    if (!f) return 0;
    fwrite(hdr, 1, 54, f);
    uint8_t *line = (uint8_t *)calloc(1, row);
    for (int y = 0; y < h; y++) {
        memcpy(line, rgb + (size_t)y * w * 3, (size_t)w * 3);
        fwrite(line, 1, row, f);
    }
    free(line);
    fclose(f);
    return 1;
}
static int dump_shot(const char *path) {
    const uint8_t *px; const uint32_t *pal; int w, h, pitch, bpp; unsigned seq;
    pal = NULL;
    if (!i76_glide_get_frame(&px, &w, &h, &pitch, &bpp, &seq) &&
        !hle_dd_frame(&px, &w, &h, &pitch, &bpp, &pal, &seq)) return 0;
    static uint8_t rgb[SHOT_W * SHOT_H * 3];
    int ow = w > SHOT_W ? SHOT_W : w, oh = h > SHOT_H ? SHOT_H : h;
    frame_rgb(px, w, h, pitch, bpp, pal, rgb, ow, oh);
    return write_bmp(path, rgb, ow, oh);
}
/* T12->T13 special transition: synchronise the shared wheel part record's WDF
 * filename from the class table selection.  The normal salvage/config screen
 * does this inside sub_010197C0; the C015 "unconscious" screen serialises
 * vehscn.vcf from the working parts list without that step, leaving the record
 * on the catalog scan default ("wbtck_1a.wdf") instead of the car's selected
 * wheel ("wauto_1a.wdf"), so the wheel filter yields no entries and T13 loads
 * null wheel files. */
void i76_sync_wheel_records(void) {
    uint32_t head = MEM32(0x10CC500u);
    if (!head) return;
    uint32_t c = MEM32(0x10C5AD8u);
    uint32_t cls = c ? MEM32(c + 0x38u) : 0;
    uint32_t src = 0x010589DAu + cls * 0x8C4u;
    uint32_t cur = head;
    for (int guard = 0; guard < 512; guard++) {
        uint32_t rec = MEM32(cur);
        if (rec >= 0x00400000u && rec < 0x01400000u) {
            const char *nm = (const char *)ADDR(rec);
            if (strncmp(nm, "EMPTY", 6) != 0 && MEM32(rec + 0x1Eu) == 5u) {
                char *wf = (char *)ADDR(rec + 0x3Bu);
                size_t n = (strncmp(wf, "wm113_1", 7) == 0) ? 13u : 7u;
                strncpy(wf, (const char *)ADDR(src), n);
            }
        }
        cur = MEM32(cur + 4u);
        if (!cur || cur == head) break;
    }
}
void i76_dbg(int id, unsigned a, unsigned b, unsigned c) {
    static int counts[128];
    if (!getenv("I76_DBG")) return;
    if (id < 128 && counts[id]++ >= 200) return;
    fprintf(stderr, "[dbg] proc%d args %08X %08X %08X\n", id, a, b, c);
}
void i76_dbg_str(int id, const char *p) {
    if (!getenv("I76_DBG")) return;
    fprintf(stderr, "[dbg] proc%d str \"%.60s\"\n", id, p ? p : "(null)");
}
/* Bring-up knob: I76_FORCE_F20=n makes the shell exit report the mode n in the
 * shared request block ([0x5DCEA0]) at 0x0101EB52 — to probe the game's
 * response to each shell exit code without the real screens yet. */
int i76_env_int(const char *name, int dflt) {
    const char *s = getenv(name);
    return s ? (int)strtol(s, NULL, 0) : dflt;
}
/* I76_FORCE_VEH=<name>: seed the request block's vehicle file base name
 * ([0x10D2170]+0x4E) that the shell's real scenario screen fills. */
void i76_seed_request(void) {
    const char *v = getenv("I76_FORCE_VEH");
    uint32_t q = MEM32(0x10D2170) + 0x4E;
    if (!v || !MEM32(0x10D2170)) return;
    for (int i = 0; v[i] && i < 30; i++) MEM8(q + (uint32_t)i) = (uint8_t)v[i];
    MEM8(q + (uint32_t)strlen(v)) = 0;
}
static void on_proc_msg(uint32_t hwnd, uint32_t msg, uint32_t w, uint32_t l) {
    if (getenv("I76_MSGS") || (i76_verbose && msg >= 0xC000))
        fprintf(stderr, "[msg] hwnd=%X msg=%04X w=%08X l=%08X\n", hwnd, msg, w, l);
    if (msg >= 0xC000 && getenv("I76_MSGS"))
        fprintf(stderr, "[dbg] session flag=%u screen=%u\n", MEM32(0x10D21AC), MEM32(0x10D2194));
    if (msg == 0xC022 && getenv("I76_MAKE_VEH")) {
        fprintf(stderr, "[host] I76_MAKE_VEH: sub_01027C80 then sub_01007310\n");
        hle_call_guest(0x01027C80u, 0, NULL);
        fprintf(stderr, "[host] globals: %08X %08X %08X %08X %08X\n", MEM32(0x105209C), MEM32(0x10520A0),
                MEM32(0x10520A4), MEM32(0x10520A8), MEM32(0x10520AC));
        fprintf(stderr, "[host] flag 10520B8=%u\n", MEM32(0x10520B8));
        hle_call_guest(0x01007310u, 0, NULL);
        fprintf(stderr, "[host] after sub_01007310: work=%u\n", MEM32(0x10CC4F8));
    }
    if (msg == 0xC022 && !MEM32(0x10581DC) && getenv("I76_CALL_C80")) {
        fprintf(stderr, "[host] invoking unlifted shell loader sub_01016C80 (tick)\n");
        uint32_t a[4] = { MEM32(0x10CC53C), 0x10D2198, 0x10D2178, 0xC004 };
        hle_call_guest(0x01016C80u, 4, a);
        fprintf(stderr, "[host] after sub_01016C80: block=%u work=%u proc=%08X\n",
                MEM32(0x10581DC), MEM32(0x10CC4F8), MEM32(0x10D219C));
    }
    if (msg == 0xC022 && !MEM32(0x10CC4F8) && getenv("I76_PRE_VEH")) {
        fprintf(stderr, "[host] pre-filling shell vehicle table (sub_010147A0)\n");
        hle_call_guest(0x010147A0u, 0, NULL);
        fprintf(stderr, "[host] working vehicles now %u\n", MEM32(0x10CC4F8));
    }
    if (msg == 0xC022 && !MEM32(0x10581DC) && getenv("I76_SESSION")) {
        fprintf(stderr, "[host] activating screen session 1 before C022\n");
        MEM32(0x10D21AC) = 1;
        MEM32(0x10D2194) = 1;
    }
    if (msg == 0xC022 && !MEM32(0x10581DC) && getenv("I76_PRE_C00F")) {
        fprintf(stderr, "[host] C022 with empty vehicle table: drive the 0xC00F screen first\n");
        hle_send(hwnd, 0xC00F, 0, 0);
        if (getenv("I76_PRE_STATUS") && MEM32(0x10CC514)) MEM32(MEM32(0x10CC514) + 0x10) = 1;
        for (int i = 0; i < 400; i++) {
            uint32_t proc = MEM32(0x10D219C);
            if (proc != 0x01003E70u) break;
            uint32_t args[4] = { MEM32(0x10CC53C), 0x10D2178, 0x10D2198, MEM32(0x1049BBC) };
            hle_call_guest(proc, 4, args);
        }
        fprintf(stderr, "[host] vehicle table now %u entries, screen proc %08X, ui obj %08X status %d\n",
                MEM32(0x10581DC), MEM32(0x10D219C),
                MEM32(0x10CC514), MEM32(0x10CC514) ? (int)MEM32(MEM32(0x10CC514) + 0x10) : -1);
    }
}
static void on_primary(void) {
    { extern void i76_fps_gate(void); i76_fps_gate(); }
    g_frames++;
    if (i76_frames && g_frames >= i76_frames) {
        if (i76_shot) dump_shot(i76_shot);
        fprintf(stderr, "[host] %ld frames shown\n", g_frames);
        hle_exit(0);
    }
}
static void on_glide_swap(void) {
    { extern void i76_fps_gate(void); i76_fps_gate(); }
    g_frames++;
    if (i76_frames && g_frames >= i76_frames) {
        if (i76_shot) dump_shot(i76_shot);
        fprintf(stderr, "[host] %ld frames shown\n", g_frames);
        hle_exit(0);
    }
}
static unsigned g_last_seq;
/* ---- scripted headless input (I76_AUTO): "MS:OP[:ARGS],..." ---------------- */
#define WM_MOUSEMOVE 0x200
#define WM_LBUTTONDOWN 0x201
#define WM_LBUTTONUP 0x202
#define WM_RBUTTONDOWN 0x204
#define WM_RBUTTONUP 0x205
typedef struct { uint32_t at; int kind; int a, b; char path[256]; } astep_t;
enum { A_MOVE = 1, A_CLICK, A_RCLICK, A_LDOWN, A_LUP, A_RDOWN, A_RUP, A_KEYDOWN, A_KEYUP, A_SHOT, A_WAIT, A_SEND, A_STAT, A_POKE };
static astep_t g_auto[256];
static int g_nauto, g_auto_i, g_auto_ready;
static const struct { const char *name; uint32_t vk, scan; } g_keynames[] = {
    { "esc", 0x1B, 0x01 }, { "enter", 0x0D, 0x1C }, { "space", 0x20, 0x39 }, { "tab", 0x09, 0x0F },
    { "shift", 0x10, 0x2A }, { "ctrl", 0x11, 0x1D }, { "alt", 0x12, 0x38 },
    { "period", 0xBE, 0x34 }, { "comma", 0xBC, 0x33 }, { "pause", 0x13, 0x45 },
    { "delete", 0x2E, 0x53 }, { "insert", 0x2D, 0x52 },
    { "up", 0x26, 0x48 }, { "down", 0x28, 0x50 }, { "left", 0x25, 0x4B }, { "right", 0x27, 0x4D },
    { "kp8", 0x68, 0x48 }, { "kp2", 0x62, 0x50 }, { "kp4", 0x64, 0x4B }, { "kp6", 0x66, 0x4D },
    { "kp7", 0x67, 0x47 }, { "kp9", 0x69, 0x49 }, { "kp1", 0x61, 0x4F }, { "kp3", 0x63, 0x51 },
    { "kp5", 0x65, 0x4C }, { "kp0", 0x60, 0x52 }, { "kpenter", 0x0D, 0x1C },
    { "f1", 0x70, 0x3B }, { "f2", 0x71, 0x3C }, { "f3", 0x72, 0x3D }, { "f4", 0x73, 0x3E },
    { "f5", 0x74, 0x3F }, { "f6", 0x75, 0x40 }, { "f7", 0x76, 0x41 }, { "f8", 0x77, 0x42 },
    { "f9", 0x78, 0x43 }, { "f10", 0x79, 0x44 }, { "f11", 0x7A, 0x57 }, { "f12", 0x7B, 0x58 },
};
static int key_lookup(const char *n, uint32_t *vk, uint32_t *scan) {
    static const uint8_t letter_scan[26] = {
        0x1E,0x30,0x2E,0x20,0x12,0x21,0x22,0x23,0x17,0x24,0x25,0x26,0x32,
        0x31,0x18,0x19,0x10,0x13,0x1F,0x14,0x16,0x2F,0x11,0x2D,0x15,0x2C
    };
    static const uint8_t digit_scan[10] = { 0x0B,0x02,0x03,0x04,0x05,0x06,0x07,0x08,0x09,0x0A };
    for (size_t i = 0; i < sizeof g_keynames / sizeof *g_keynames; i++)
        if (!strcmp(n, g_keynames[i].name)) { *vk = g_keynames[i].vk; *scan = g_keynames[i].scan; return 1; }
    if (n[0] && !n[1] && ((n[0] >= 'a' && n[0] <= 'z') || (n[0] >= 'A' && n[0] <= 'Z'))) {
        int c = (n[0] | 0x20) - 'a';
        *vk = (uint32_t)(c + 'A'); *scan = letter_scan[c]; return 1;
    }
    if (n[0] && !n[1] && n[0] >= '0' && n[0] <= '9') {
        *vk = (uint32_t)n[0]; *scan = digit_scan[n[0] - '0']; return 1;
    }
    return 0;
}
static void auto_add(uint32_t at, int kind, int a, int b, const char *path) {
    if (g_nauto >= (int)(sizeof g_auto / sizeof *g_auto)) return;
    astep_t *s = &g_auto[g_nauto++];
    memset(s, 0, sizeof *s);
    s->at = at; s->kind = kind; s->a = a; s->b = b;
    if (path) snprintf(s->path, sizeof s->path, "%s", path);
}
static void auto_parse(void) {
    const char *env = getenv("I76_AUTO");
    if (!env || !*env) return;
    char buf[8192];
    snprintf(buf, sizeof buf, "%s", env);
    for (char *tok = strtok(buf, ","); tok; tok = strtok(NULL, ",")) {
        while (*tok == ' ') tok++;
        int ms = atoi(tok);
        char *c1 = strchr(tok, ':'); if (!c1) continue; *c1++ = 0;
        char *c2 = strchr(c1, ':'); if (c2) *c2++ = 0;
        if (!strcmp(c1, "move") && c2) { int x, y; if (sscanf(c2, "%d:%d", &x, &y) == 2) auto_add((uint32_t)ms, A_MOVE, x, y, NULL); }
        else if (!strcmp(c1, "click") && c2) { int x, y; if (sscanf(c2, "%d:%d", &x, &y) == 2) { auto_add((uint32_t)ms, A_CLICK, x, y, NULL); auto_add((uint32_t)ms + 80, A_LUP, x, y, NULL); } }
        else if (!strcmp(c1, "rclick") && c2) { int x, y; if (sscanf(c2, "%d:%d", &x, &y) == 2) { auto_add((uint32_t)ms, A_RCLICK, x, y, NULL); auto_add((uint32_t)ms + 80, A_RUP, x, y, NULL); } }
        else if (!strcmp(c1, "ldown") && c2) { int x, y; if (sscanf(c2, "%d:%d", &x, &y) == 2) auto_add((uint32_t)ms, A_LDOWN, x, y, NULL); }
        else if (!strcmp(c1, "lup") && c2) { int x, y; if (sscanf(c2, "%d:%d", &x, &y) == 2) auto_add((uint32_t)ms, A_LUP, x, y, NULL); }
        else if (!strcmp(c1, "keydown") && c2) { uint32_t vk, sc; if (key_lookup(c2, &vk, &sc)) auto_add((uint32_t)ms, A_KEYDOWN, (int)vk, (int)sc, NULL); }
        else if (!strcmp(c1, "keyup") && c2) { uint32_t vk, sc; if (key_lookup(c2, &vk, &sc)) auto_add((uint32_t)ms, A_KEYUP, (int)vk, (int)sc, NULL); }
        else if (!strcmp(c1, "key") && c2) { uint32_t vk, sc; if (key_lookup(c2, &vk, &sc)) { auto_add((uint32_t)ms, A_KEYDOWN, (int)vk, (int)sc, NULL); auto_add((uint32_t)ms + 90, A_KEYUP, (int)vk, (int)sc, NULL); } }
        else if (!strcmp(c1, "shot") && c2) auto_add((uint32_t)ms, A_SHOT, 0, 0, c2);
        else if (!strcmp(c1, "send") && c2) {
            unsigned m = 0, wp = 0, lp = 0;
            if (sscanf(c2, "%i:%i:%i", &m, &wp, &lp) >= 1) auto_add((uint32_t)ms, A_SEND, (int)m, (int)wp, NULL), g_auto[g_nauto - 1].b = (int)lp;
        }
        else if (!strcmp(c1, "wait")) auto_add((uint32_t)ms, A_WAIT, 0, 0, NULL);
        else if (!strcmp(c1, "stat") && c2) auto_add((uint32_t)ms, A_STAT, atoi(c2), 0, NULL);
        else if (!strcmp(c1, "poke") && c2) { unsigned a, v; if (sscanf(c2, "%i:%i", &a, &v) == 2) { auto_add((uint32_t)ms, A_POKE, (int)a, 0, NULL); g_auto[g_nauto - 1].b = (int)v; } }
    }
    g_auto_ready = g_nauto > 0;
}
static void auto_run(void) {
    if (!g_auto_i && !g_auto_ready) { auto_parse(); }
    if (!g_auto_ready) return;
    uint32_t now = g_start_ms ? hle_ticks_ms() - g_start_ms : 0;
    while (g_auto_i < g_nauto && g_auto[g_auto_i].at <= now) {
        astep_t *s = &g_auto[g_auto_i++];
        if (i76_verbose) {
            int l, t, r, b; uint32_t h = hle_first_hwnd();
            hle_window_screen_rect(h, &l, &t, &r, &b);
            fprintf(stderr, "[auto] %u ms: op %d (%d,%d); win %08X %s rect %d,%d-%d,%d\n", now, s->kind, s->a, s->b,
                    h, hle_window_class(h), l, t, r, b);
        }
        switch (s->kind) {
        case A_MOVE: hle_input_mouse(WM_MOUSEMOVE, s->a, s->b); break;
        case A_CLICK: hle_input_mouse(WM_MOUSEMOVE, s->a, s->b); hle_input_mouse(WM_LBUTTONDOWN, s->a, s->b); break;
        case A_RCLICK: hle_input_mouse(WM_MOUSEMOVE, s->a, s->b); hle_input_mouse(WM_RBUTTONDOWN, s->a, s->b); break;
        case A_LDOWN: hle_input_mouse(WM_LBUTTONDOWN, s->a, s->b); break;
        case A_LUP: hle_input_mouse(WM_LBUTTONUP, s->a, s->b); break;
        case A_RDOWN: hle_input_mouse(WM_RBUTTONDOWN, s->a, s->b); break;
        case A_RUP: hle_input_mouse(WM_RBUTTONUP, s->a, s->b); break;
        case A_KEYDOWN: hle_input_key(1, (uint32_t)s->a, (uint32_t)s->b); break;
        case A_KEYUP: hle_input_key(0, (uint32_t)s->a, (uint32_t)s->b); break;
        case A_SHOT: dump_shot(abs_path(s->path)); break;
        case A_SEND: {
            uint32_t h = hle_first_hwnd();
            fprintf(stderr, "[host] send msg %04X w=%X to hwnd %X\n", (unsigned)s->a, (unsigned)s->b, h);
            hle_send(h, (uint32_t)s->a, (uint32_t)s->b, 0);
            break;
        }
        case A_WAIT: break;
        case A_STAT:
            if (MEM32(0x10CC514)) {
                MEM32(MEM32(0x10CC514) + 0x10) = (uint32_t)s->a;
                fprintf(stderr, "[host] stat: ui %08X status -> %d\n", MEM32(0x10CC514), s->a);
            }
            break;
        case A_POKE:
            fprintf(stderr, "[host] poke: [%08X] = %08X\n", (unsigned)s->a, (unsigned)s->b);
            MEM32((uint32_t)s->a) = (uint32_t)s->b;
            break;
        }
        if (i76_verbose) fprintf(stderr, "[auto] %u ms: %d (%d,%d)\n", now, s->kind, s->a, s->b);
    }
}
void i76_auto_tick(void) {
    static int busy;
    if (busy) return;
    busy = 1;
    auto_run();
    busy = 0;
}
static void i76_pump(void) {
    hle_screen_pump();
    if (getenv("I76_CEA0_WATCH")) {
        static int sh_seen, armed;
        uint32_t sp = MEM32(0x10D219C);
        if (sp) sh_seen = 1;
        if (sh_seen && !sp && !armed) {
            uintptr_t pg = ((uintptr_t)g_mem_base + 0x5DCEA0) & ~(uintptr_t)4095;
            g_watch_page = (void *)pg;
            if (!mprotect(g_watch_page, 4096, PROT_READ)) { g_watch_armed = 1; armed = 1; }
            fprintf(stderr, "[watchpage] armed at %p\n", g_watch_page);
        }
    }
    { static uint32_t last_cea0, last_541030; static int ww;
      if (getenv("I76_WALK")) {
        uint32_t v = MEM32(0x5DCEA0), s = MEM32(0x541030);
        if (!ww) { ww = 1; last_cea0 = v; last_541030 = s; }
        else if (v != last_cea0 || s != last_541030) {
            fprintf(stderr, "[watch] tick %ld: 5DCEA0 %08X->%08X 541030 %08X->%08X (cur %08X, import %s)\n",
                    g_frames, last_cea0, v, last_541030, s, g_cur_func, g_cur_import ? g_cur_import : "-");
            last_cea0 = v; last_541030 = s;
        }
      }
    }
    static int did_a90;
    if (!did_a90 && getenv("I76_INIT_A90") && MEM32(0x1058198) && g_frames >= 1) {
        did_a90 = 1;
        fprintf(stderr, "[host] calling sub_01001A90 (shell vehicle base load)\n");
        hle_call_guest(0x01001A90u, 0, NULL);
        fprintf(stderr, "[host] after a90: block=%u workcount=%u\n", MEM32(0x10581DC), MEM32(0x10CC4F8));
    }
    if (!g_start_ms) g_start_ms = hle_ticks_ms();
    { extern void i76_display_update_aspect(void); i76_display_update_aspect(); }
    {   /* experiment: load the shell's base vehicle .vcf through the game service
         * the same way sub_01001A90 does (I76_LOAD_VPP=ms) */
        static int did_vpp;
        const char *lv = getenv("I76_LOAD_VPP");
        if (!did_vpp && lv && MEM32(0x1058198) && hle_ticks_ms() - g_start_ms > (uint32_t)atoi(lv)) {
            did_vpp = 1;
            uint32_t svc = MEM32(0x1058198);
            uint32_t nam = 0x1043124u;   /* "vppirna1.vcf" */
            if (getenv("I76_VPP_FILE")) nam = hle_guest_strdup(getenv("I76_VPP_FILE"));
            uint32_t a[3] = { 0x10581A0u, nam, 0u };
            uint32_t r = hle_call_guest(MEM32(svc + 0x14), 3, a);
            fprintf(stderr, "[host] I76_LOAD_VPP: svc+14=%08X ret=%08X blockcount=%u work=%u\n",
                    MEM32(svc + 0x14), r, MEM32(0x10581DC), MEM32(0x10CC4F8));
            {
                uint32_t at = MEM32(0x5DACC8), an = MEM32(0x5DACCC);
                fprintf(stderr, "[host] archive table: base=%08X count=%u\n", at, an);
                for (uint32_t i = 0; i < an && i < 6; i++) {
                    char nm[17]; uint32_t a0 = at + i * 0x30u;
                    for (int j = 0; j < 16; j++) nm[j] = (char)MEM8(a0 + (uint32_t)j);
                    nm[16] = 0;
                    fprintf(stderr, "  arc[%u] '%s'\n", i, nm);
                }
            }
            {
                uint32_t db = MEM32(0x58D91C), n = MEM32(0x58D928);
                fprintf(stderr, "[host] pack database: base=%08X count=%u\n", db, n);
                for (uint32_t i = 0; i < n && i < 8; i++) {
                    char nm[17]; uint32_t a0 = db + i * 0x1Cu;
                    for (int j = 0; j < 16; j++) nm[j] = (char)MEM8(a0 + (uint32_t)j);
                    nm[16] = 0;
                    for (int j = 0; j < 16; j++) if (nm[j] && nm[j] < 32) nm[j] = '.';
                    fprintf(stderr, "  db[%u] key='%s' +10=%08X +14=%08X +18=%08X\n", i, nm,
                            MEM32(a0 + 0x10), MEM32(a0 + 0x14), MEM32(a0 + 0x18));
                }
            }
            for (int i = 0; i < 6; i++) {
                char nm[32]; uint32_t a0 = 0x10585A0u + (uint32_t)i * 0x1Eu;
                for (int j = 0; j < 31; j++) { nm[j] = (char)MEM8(a0 + (uint32_t)j); if (!nm[j]) break; nm[j + 1] = 0; }
                fprintf(stderr, "  entry[%d] key=%08X slot=%08X name='%s'\n", i,
                        MEM32(0x10581E0u + (uint32_t)i * 0x20u), MEM32(0x104F87Cu + (uint32_t)i * 0x20u), nm);
            }
            hle_call_guest(0x01002130u, 0, NULL);
            fprintf(stderr, "[host] after 2130: blockcount=%u work=%u\n", MEM32(0x10581DC), MEM32(0x10CC4F8));
            for (int i = 0; i < 6; i++) {
                char nm[32]; uint32_t a0 = 0x10585A0u + (uint32_t)i * 0x1Eu;
                for (int j = 0; j < 31; j++) { nm[j] = (char)MEM8(a0 + (uint32_t)j); if (!nm[j]) break; nm[j + 1] = 0; }
                fprintf(stderr, "  wn[%d]='%s' wkey=%08X\n", i, nm, MEM32(0x104F860u + (uint32_t)i * 0x20u));
            }
            { char b[96]; uint32_t a0 = 0x10581B0u;
              for (int j = 0; j < 95; j++) { b[j] = (char)MEM8(a0 + (uint32_t)j); if (b[j] && (b[j] < 32 || b[j] > 126)) b[j] = '.'; if (!b[j]) { for (int k = j + 1; k < 96; k++) b[k] = 0; break; } }
              fprintf(stderr, "  block+0x10='%s'\n", b);
              for (int j = 0; j < 95; j++) { b[j] = (char)MEM8(0x10589C0u + (uint32_t)j); if (b[j] && (b[j] < 32 || b[j] > 126)) b[j] = '.'; if (!b[j]) { for (int k = j + 1; k < 96; k++) b[k] = 0; break; } }
              fprintf(stderr, "  block+0x820='%s'\n", b);
            }
            for (int i = 0; i < 30; i++) {
                char nm[33]; uint32_t a0 = 0x104F730u + (uint32_t)i * 1u;
                (void)nm; (void)a0; break;
            }
        }
    }
    i76_auto_tick();
    {   /* debug: the shell UI object's screen-state field (I76_DBG) */
        static uint32_t last_obj, last_st, last_proc;
        uint32_t o = MEM32(0x10CC514);
        if (getenv("I76_DBG") && MEM32(0x10D219C) != last_proc) {
            last_proc = MEM32(0x10D219C);
            fprintf(stderr, "[dbg] screen proc -> %08X\n", last_proc);
        }
        static uint32_t last_work;
        if (getenv("I76_DBG") && MEM32(0x10CC4F8) != last_work) {
            last_work = MEM32(0x10CC4F8);
            fprintf(stderr, "[dbg] working vehicle count -> %u\n", last_work);
        }
        static uint32_t last_blk;
        if (getenv("I76_DBG") && MEM32(0x10581DC) != last_blk) {
            last_blk = MEM32(0x10581DC);
            fprintf(stderr, "[dbg] block count -> %u\n", last_blk);
        }
        if (getenv("I76_DBG") && o && MEM32(o + 0x10) != last_st) {
            last_st = MEM32(o + 0x10); last_obj = o;
            fprintf(stderr, "[dbg] ui obj %08X status -> %u (veh table %u, session %u/%u) pos %d,%d\n", o, last_st,
                    MEM32(0x10581DC), MEM32(0x10D21AC), MEM32(0x10D2194),
                    (int)MEM32(o + 0x2c), (int)MEM32(o + 0x30));
        }
        static uint32_t last_c1c, last_e534;
        if (getenv("I76_DBG")) {
            if (MEM32(0x504C1C) != last_c1c) {
                last_c1c = MEM32(0x504C1C);
                fprintf(stderr, "[dbg] 504C1C active -> %u (4FE534 %08X)\n", last_c1c, MEM32(0x4FE534));
            }
            if (MEM32(0x4FE534) != last_e534) {
                last_e534 = MEM32(0x4FE534);
                fprintf(stderr, "[dbg] 4FE534 -> %08X\n", last_e534);
            }
            static uint32_t last_f21cc, last_d17c;
            if (MEM32(0x10F21CC) != last_f21cc) {
                last_f21cc = MEM32(0x10F21CC);
                fprintf(stderr, "[dbg] 10F21CC -> %u (1043224 %08X, 10D217C %08X)\n",
                        last_f21cc, MEM32(0x1043224), MEM32(0x10D217C));
            }
            if (MEM32(0x10D217C) != last_d17c) {
                last_d17c = MEM32(0x10D217C);
                fprintf(stderr, "[dbg] 10D217C -> %08X\n", last_d17c);
            }
            static char last_p370[17], last_b29[17];
            {
                const char *p = (const char *)ADDR(0x5DD370);
                char buf[17]; memcpy(buf, p, 16); buf[16] = 0;
                if (strcmp(buf, last_p370)) {
                    memcpy(last_p370, buf, 17);
                    fprintf(stderr, "[dbg] 5DD370 = \"%s\"\n", buf);
                }
            }
            {
                const char *p = (const char *)ADDR(0x5DCEA9);
                char buf[17]; memcpy(buf, p, 16); buf[16] = 0;
                if (strcmp(buf, last_b29)) {
                    memcpy(last_b29, buf, 17);
                    fprintf(stderr, "[dbg] block+29 = \"%s\"\n", buf);
                }
            }
            {
                static char last[4][17];
                static const uint32_t off[4] = { 0x0E, 0x4E, 0x5D, 0x70 };
                for (int k = 0; k < 4; k++) {
                    char buf[17]; memcpy(buf, (const char *)ADDR(0x5DCE80 + off[k]), 16); buf[16] = 0;
                    if (strcmp(buf, last[k])) {
                        memcpy(last[k], buf, 17);
                        fprintf(stderr, "[dbg] block+%02X = \"%s\"\n", off[k], buf);
                    }
                }
            }
            static uint32_t last_101d2170;
            if (last_101d2170 != MEM32(0x10D2170) && MEM32(0x10D2170)) {
                last_101d2170 = MEM32(0x10D2170);
                fprintf(stderr, "[dbg] [10D2170] = %08X\n", last_101d2170);
            }
            static uint32_t last_541028, last_541024, last_541064;
            if (MEM16(0x541028) != last_541028 || MEM32(0x541024) != last_541024 || MEM16(0x541064) != last_541064) {
                last_541028 = MEM16(0x541028); last_541024 = MEM32(0x541024); last_541064 = MEM16(0x541064);
                fprintf(stderr, "[dbg] 541028=%04X 541024=%08X 541064=%04X 541060=%04X\n",
                        last_541028, last_541024, last_541064, MEM16(0x541060));
            }
        }
        (void)last_obj;
    }
    if (getenv("I76_WIDGETS")) {
        static uint32_t last_t;
        uint32_t t = MEM32(0x10520B8);
        if (t && t != last_t) {
            last_t = t;
            uint32_t n = MEM32(t + 4), arr = MEM32(t + 8);
            fprintf(stderr, "[widgets] table %08X count %u arr %08X\n", t, n, arr);
            for (uint32_t i = 0; i < n && i < 64; i++) {
                uint32_t p = MEM32(arr + i * 4);
                if (!p) continue;
                fprintf(stderr, "[widgets]  %2u id=%u rect %d,%d-%d,%d\n", i, MEM32(p),
                        (int)MEM32(p + 8), (int)MEM32(p + 12), (int)MEM32(p + 16), (int)MEM32(p + 20));
            }
        }
    }
    if (getenv("I76_CTX")) {
        /* Dump the active mission-script thread list every 60 flipped frames.
         * [0x51F628] is the list head; each script context links the next at
         * +0x10B8 and holds code base +0x10A4, pc +0x10A8, vars +0x10AC,
         * expression stack +0x10B0, arg stack +0x10B4, condition +0x10A0. */
        static long last_f = -1000;
        if ((g_frames % 60) == 0 && g_frames != last_f) {
            last_f = g_frames;
            float mt; uint32_t mtu = MEM32(0x5A7E14u); memcpy(&mt, &mtu, 4);
            fprintf(stderr, "[ctx] f=%ld mt=%.2f state=%u cbhead=%08X\n",
                    g_frames, mt, MEM32(0x4C2164u), MEM32(0x52457Cu));
            uint32_t p = MEM32(0x51F628u);
            for (int nc = 0; p >= 0x10000000u && p < 0x14000000u && nc < 24; nc++) {
                uint32_t pc = MEM32(p + 0x10A8u), base = MEM32(p + 0x10A4u);
                uint32_t varb = MEM32(p + 0x10ACu), next = MEM32(p + 0x10B8u);
                if (base < 0x10000000u || base >= 0x14000000u || pc < base || pc >= base + 0x200000u) break;
                fprintf(stderr, "[ctx]  #%d ctx@%X pc=%08X base=%08X flags=%u sp=%08X",
                        nc, p, pc, base, MEM32(p + 0x10A0u), MEM32(p + 0x10B0u));
                if (varb >= 0x10000000u && varb < 0x14000000u)
                    fprintf(stderr, " v1=%d v2=%d v3=%d v4=%d", (int32_t)MEM32(varb + 4u),
                            (int32_t)MEM32(varb + 8u), (int32_t)MEM32(varb + 12u), (int32_t)MEM32(varb + 16u));
                fprintf(stderr, " next=%08X\n", next);
                if (next == p) break;
                p = next;
            }
        }
    }
    const uint8_t *px; const uint32_t *pal; int w, h, pitch, bpp; unsigned seq;
    pal = NULL;
    if (!i76_glide_get_frame(&px, &w, &h, &pitch, &bpp, &seq) &&
        !hle_dd_frame(&px, &w, &h, &pitch, &bpp, &pal, &seq)) return;
    if (seq != g_last_seq) {
        g_last_seq = seq;
        uint32_t now = hle_ticks_ms();
        if (g_frames == 0) g_start_ms = now;
        if (!(g_frames % 120)) {
            uint32_t sum = 0;
            for (int y = 0; y < h; y += 16) for (int x = 0; x < pitch; x += 64) sum = sum * 31 + px[(size_t)y * pitch + x];
            fprintf(stderr, "[frame] %ld seq %u %dx%d %dbpp sum %08X at %.1fs\n", g_frames, seq, w, h, bpp, sum,
                    (now - g_start_ms) / 1000.0);
        }
    }
}
static pthread_t g_main_thread;
static void *watchdog_thread(void *arg) {
    int s = (int)(intptr_t)arg;
    sleep((unsigned)s);
    if (i76_shot) dump_shot(i76_shot);
    fprintf(stderr, "[watchdog] %d s: in sub_%08X, last import %s, %ld frames\n", s, g_cur_func,
            g_cur_import ? g_cur_import : "(none)", g_frames);
    { extern void i76_glide_report(void); i76_glide_report(); }
    if (getenv("I76_WALK")) {   /* dump the game's block lists the commit walker uses */
        fprintf(stderr, "[walk] state: 5A7CD0=%08X 504C1C=%08X 4FE534=%08X 5DCF98=%08X 5DCF7C=%08X 4C2164=%08X 5DCEA0=%08X 541030=%08X 541034=%08X 504C00=%08X sh164=%08X\n",
                MEM32(0x5A7CD0), MEM32(0x504C1C), MEM32(0x4FE534), MEM32(0x5DCF98), MEM32(0x5DCF7C), MEM32(0x4C2164),
                MEM32(0x5DCEA0), MEM32(0x541030), MEM32(0x541034), MEM32(0x504C00), MEM32(0x10D2164));
        { uint32_t b = MEM32(0x10D2170); char t[32]; int j;
          for (j = 0; j < 31; j++) { t[j] = (char)MEM8(b + 0x5Du + (uint32_t)j); if (!t[j]) break; } t[j] = 0;
          fprintf(stderr, "[walk] shell req: base=%08X name@+5D='%s' sh170=%08X sh2180=%08X sh156=%08X\n", b, t, MEM32(0x10D2170), MEM32(0x10D2180), MEM32(0x1056C2C)); }
        for (uint32_t h = 0x52DBA8u; h < 0x52FB5Cu; h += 4) {
            uint32_t n = MEM32(h); if (!n) continue;
            fprintf(stderr, "[walk] head %08X:", h);
            for (int k = 0; k < 64 && n; k++) {
                fprintf(stderr, " %08X(b=%08X)", n, MEM32(n + 0xC));
                n = MEM32(n + 0x10);
                if (k == 63) fprintf(stderr, " ...");
            }
            fprintf(stderr, "\n");
        }
    }
#ifndef _WIN32
    if (g_main_thread) { pthread_kill(g_main_thread, SIGUSR1); usleep(300000); }
#endif
    hle_exit(4);
    return NULL;
}

void recomp_not_lifted(uint32_t va) { hle_fatal("sub_%08X was not lifted", va); }

static void report(const char *why) {
    fprintf(stderr, "\n=== %s ===\n  in lifted sub_%08X, last import %s\n", why, g_cur_func,
            g_cur_import ? g_cur_import : "(none)");
    fprintf(stderr, "  eax=%08X ecx=%08X edx=%08X ebx=%08X esp=%08X ebp=%08X esi=%08X edi=%08X\n",
            g_eax, g_ecx, g_edx, g_ebx, g_esp, g_ebp, g_esi, g_edi);
    fprintf(stderr, "last indirect calls (newest first):\n");
    for (int i = 1; i <= 24 && i <= (int)g_icall_trace_idx; i++) {
        uint32_t k = (g_icall_trace_idx - i) & (ICALL_TRACE_SIZE - 1);
        const char *nm = hle_name(g_icall_trace[k]);
        fprintf(stderr, "  0x%08X  from 0x%08X  %s\n", g_icall_trace[k], g_icall_from[k], nm ? nm : "");
    }
    fprintf(stderr, "guest stack at %08X:\n", g_esp);
    for (int k = 0; k < 48; k++) fprintf(stderr, "%s%08X", k % 8 ? " " : "\n  ", MEM32(g_esp + 4 * k));
    fprintf(stderr, "\n");
}

#ifndef _WIN32
static void on_fault(int sig, siginfo_t *si, void *uc) {
    static volatile int once;
    if (g_watch_armed && (char *)si->si_addr >= (char *)g_watch_page && (char *)si->si_addr < (char *)g_watch_page + 4096) {
        mprotect(g_watch_page, 4096, PROT_READ | PROT_WRITE);
        g_watch_armed = 0;
        fprintf(stderr, "[watchpage] write at guest %08X\n",
                (uint32_t)((uintptr_t)si->si_addr - (uintptr_t)g_mem_base));
        void *bt[32]; int nb = backtrace(bt, 32);
        backtrace_symbols_fd(bt, nb, 2);
        return;
    }
    if (__sync_lock_test_and_set(&once, 1)) _exit(3);
    char why[96];
    uintptr_t a = (uintptr_t)si->si_addr, base = (uintptr_t)g_mem_base;
    if (a >= base && a - base < 0x100000000ull)
        snprintf(why, sizeof why, "fault: signal %d at guest 0x%08X", sig, (uint32_t)(a - base));
    else
        snprintf(why, sizeof why, "fault: signal %d, host address %p", sig, si->si_addr);
    if (uc) {
        ucontext_t *u = (ucontext_t *)uc;
        fprintf(stderr, "[host] host RIP=%016llx RSP=%016llx\n",
                (unsigned long long)u->uc_mcontext.gregs[REG_RIP], (unsigned long long)u->uc_mcontext.gregs[REG_RSP]);
        if (getenv("I76_DBG")) {
            uint32_t o = MEM32(0x10C5AD8), o2 = MEM32(0x10CC514);
            fprintf(stderr, "[host] fault glue: 0x10C5AD8=%08X +38=%08X blk0count=%u work=%u uiobj=%08X st=%u\n",
                    o, o ? MEM32(o + 0x38) : 0u, MEM32(0x10581DC), MEM32(0x10CC4F8), o2, o2 ? MEM32(o2 + 0x10) : 0u);
        }
        void *bt[32];
        int n = backtrace(bt, 32);
        fprintf(stderr, "[host] backtrace:\n");
        backtrace_symbols_fd(bt, n, 2);
    }
    report(why);
    _exit(3);
}
#endif

static void usage(void) {
    printf("usage: i76 [--game DIR] --run [--headless] [--verbose] [--trace] [--watchdog S]\n"
           "           [--fullscreen] [--mute] [--frames N] [--shot FILE.bmp]\n"
           "           [--data-dir DIR] [--source DIR] [--import] [--] [GUEST ARGS...]\n"
           "  --game DIR    the game folder (bypasses the config-dir importer)\n"
           "  --data-dir DIR  config root for imported data (default: ~/.config/i76-recomp\n"
           "                  on Linux, %%APPDATA%%/i76-recomp on Windows)\n"
           "  --source DIR  folder to search for the discs or GOG installers\n"
           "  --import      force re-import even when game data is already present\n"
           "  --run         run the game (I76.EXE) -- without it the host only loads the modules\n"
           "  --headless    no window, no sound device\n"
           "  --verbose     each module and stub as it is bound\n"
           "  GUEST ARGS    passed to the game, e.g. -glide (after -- everything is a guest arg)\n");
}

static int i76_cursor_visible(void) { return hle_cursor_shown(); }

int main(int argc, char **argv) {
    const char *game = NULL, *data_dir = NULL, *source_dir = NULL;
    int game_given = 0, force_import = 0;
    int run = 0, fullscreen = 0, watchdog = 0, mute = 0, guest_only = 0;
    static char guest_cmdline[8192] = "\"C:\\I76.EXE\"";
    size_t guest_len = strlen(guest_cmdline);
    setvbuf(stderr, NULL, _IONBF, 0);
    for (int i = 1; i < argc; i++) {
        if (!guest_only && !strcmp(argv[i], "--")) { guest_only = 1; continue; }
        if (!guest_only && !strcmp(argv[i], "--game") && i + 1 < argc) { game = argv[++i]; game_given = 1; }
        else if (!guest_only && !strcmp(argv[i], "--data-dir") && i + 1 < argc) data_dir = argv[++i];
        else if (!guest_only && !strcmp(argv[i], "--source") && i + 1 < argc) source_dir = argv[++i];
        else if (!guest_only && !strcmp(argv[i], "--import")) force_import = 1;
        else if (!guest_only && !strcmp(argv[i], "--run")) run = 1;
        else if (!guest_only && !strcmp(argv[i], "--headless")) i76_headless = 1;
        else if (!guest_only && !strcmp(argv[i], "--fullscreen")) fullscreen = 1;
        else if (!guest_only && !strcmp(argv[i], "--mute")) mute = 1;
        else if (!guest_only && !strcmp(argv[i], "--verbose")) i76_verbose = 1;
        else if (!guest_only && !strcmp(argv[i], "--trace")) win32hle_trace = 1;
        else if (!guest_only && !strcmp(argv[i], "--watchdog") && i + 1 < argc) watchdog = atoi(argv[++i]);
        else if (!guest_only && !strcmp(argv[i], "--frames") && i + 1 < argc) i76_frames = atoi(argv[++i]);
        else if (!guest_only && !strcmp(argv[i], "--shot") && i + 1 < argc) {
            static char path[PATH_MAX];
            const char *s = argv[++i];
            if (s[0] != '/' && !(s[0] && s[1] == ':')) { char cwd[PATH_MAX]; snprintf(path, sizeof path, "%s/%s", getcwd(cwd, sizeof cwd) ? cwd : ".", s); }
            else snprintf(path, sizeof path, "%s", s);
            i76_shot = path;
        }
        else if (!guest_only && !strcmp(argv[i], "--help")) { usage(); return 0; }
        else if (!guest_only && argv[i][0] == '-' && argv[i][1] == '-') { usage(); return 1; }
        else {
            /* Forward the game's own arguments (-glide, -redline, -recordLoads, ...). */
            const char *a = argv[i];
            int needq = 0;
            for (const char *p = a; *p; p++) if (*p == ' ' || *p == '\t' || *p == '"') needq = 1;
            if (guest_len + strlen(a) + 4 >= sizeof guest_cmdline) { usage(); return 1; }
            guest_cmdline[guest_len++] = ' ';
            if (needq) {
                guest_cmdline[guest_len++] = '"';
                for (const char *p = a; *p; p++) {
                    if (*p == '"') guest_cmdline[guest_len++] = '\\';
                    guest_cmdline[guest_len++] = *p;
                }
                guest_cmdline[guest_len++] = '"';
            } else {
                memcpy(guest_cmdline + guest_len, a, strlen(a));
                guest_len += strlen(a);
            }
            guest_cmdline[guest_len] = 0;
        }
    }
    /* The host's hardware path is the game's Glide renderer unless the caller
     * explicitly passed -glide already. */
    if (!strstr(guest_cmdline, "-glide")) {
        if (guest_len + 8 < sizeof guest_cmdline) {
            memcpy(guest_cmdline + guest_len, " -glide", 7);
            guest_len += 7;
        }
    }
    if (!game_given) {
        static char cfg_game[PATH_MAX];
        char cfg_root[PATH_MAX];
        if (!data_dir || !*data_dir) data_dir = getenv("I76_DATA_DIR");
        if (!source_dir || !*source_dir) source_dir = getenv("I76_SOURCE_DIR");
        if (data_dir && *data_dir) snprintf(cfg_root, sizeof cfg_root, "%s", data_dir);
        else if (i76_config_root(cfg_root, sizeof cfg_root) != 0) {
            fprintf(stderr, "cannot determine config directory\n");
            return 1;
        }
        if (snprintf(cfg_game, sizeof cfg_game, "%s/game", cfg_root) >= (int)sizeof cfg_game) {
            fprintf(stderr, "config path is too long\n");
            return 1;
        }
        if (force_import || !i76_game_data_ok(cfg_game)) {
            if (i76_import_game_data(cfg_game, source_dir && *source_dir ? source_dir : NULL, 1) != 0)
                return 1;
        }
        game = cfg_game;
    }
    char full[PATH_MAX];
    if (!getcwd(g_orig_cwd, sizeof g_orig_cwd)) g_orig_cwd[0] = 0;
    if (!realpath(game, full)) { fprintf(stderr, "no game folder at %s\n", game); return 1; }

#ifndef _WIN32
    {   /* faults report on their own stack */
        static uint8_t alt[1 << 16];
        stack_t ss = { .ss_sp = alt, .ss_size = sizeof alt };
        sigaltstack(&ss, NULL);
        struct sigaction sa;
        memset(&sa, 0, sizeof sa);
        sa.sa_sigaction = on_fault;
        sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
        int sigs[] = { SIGSEGV, SIGBUS, SIGFPE, SIGILL, SIGUSR1 };
        for (int i = 0; i < 5; i++) sigaction(sigs[i], &sa, NULL);
    }
#endif
#ifdef _WIN32
    if (i76_headless) _putenv_s("SDL_AUDIODRIVER", "dummy");
#else
    if (i76_headless) setenv("SDL_AUDIODRIVER", "dummy", 1);
#endif
    if (mute) hle_dsound_set_master(0.0f);

    win32hle_register(i76_shims);
    win32hle_register(i76_glide_shims);
    win32hle_register(i76_smack_shims);
    win32hle_register(i76_msvcrt_shims);
    win32hle_register(i76_mci_shims);
    win32hle_register(win32hle_eh32);
    hle_set_command_line(guest_cmdline);
    recomp_host_init();
    i76_msvcrt_init(guest_cmdline);
    {   /* CD audio: the user's own I76_CD2 image, beside the game or in the project */
        char cue[PATH_MAX];
        const char *found = NULL;
        static const char *cands[] = { "I76_CD2.CUE", "../Disc Images/I76_CD2.CUE", "../../Disc Images/I76_CD2.CUE", NULL };
        if (getenv("I76_CD_CUE")) found = getenv("I76_CD_CUE");
        for (int k = 0; !found && cands[k]; k++) {
            snprintf(cue, sizeof cue, "%s/%s", full, cands[k]);
            if (access(cue, R_OK) == 0) found = cue;
        }
        i76_mci_init(full, found);
    }
    hle_set_drive('C', full);
    hle_set_drive('D', full);   /* CD2: CUTSCENE, MISSIONS */
    hle_set_drive('E', full);   /* CD1: I76.ZFS and the rest */
    if (i76_load(full) != 0) return 1;
    printf(I76_TITLE " recomp host: %u lifted functions, %d modules, %d imports not implemented yet%s\n",
           recomp_dispatch_count, g_i76_nmod, g_i76_stubs, g_i76_stubs && !i76_verbose ? " (--verbose lists them)" : "");
    if (!run) {
        printf("\nmodules loaded only -- nothing was run.\n");
        printf("to start the game:  %s --game %s --run\n", argv[0], game);
        return 0;
    }
    fflush(stdout);
    if (chdir(full) != 0) { fprintf(stderr, "cannot enter %s\n", full); return 1; }
    int bad = i76_attach_dlls();
    if (bad) { fprintf(stderr, "%d modules would not attach\n", bad); return 1; }
    { extern void i76_display_preinit(const char *); i76_display_preinit(full); }
    if (hle_screen_open(I76_TITLE, fullscreen, i76_headless) != 0) return 1;
    { extern void i76_display_setup(const char *); i76_display_setup(full); }
    /* The shell uses the Windows cursor (LoadCursorA/SetCursor/ShowCursor), it
     * does not draw one into the framebuffer: show the host's cursor while the
     * game's ShowCursor count says visible. */
    hle_screen_cursor_hook = i76_cursor_visible;
    hle_screen_key_hook = i76_key_hook;
    hle_dd_primary_hook = on_primary;
    i76_glide_swap_hook = on_glide_swap;
    hle_proc_hook = on_proc_msg;
    hle_set_pump_hook(i76_pump);
    if (watchdog) {
        pthread_t t;
        g_main_thread = pthread_self();
        pthread_create(&t, NULL, watchdog_thread, (void *)(intptr_t)watchdog);
        pthread_detach(t);
    }
    i76_module *exe = i76_exe();
    printf("  entering 0x%08X\n\n", exe->img.entry);
    fflush(stdout);
    uint32_t rc = hle_call_guest(exe->img.entry, 0, NULL);
    printf("\nentry returned eax=%08X\n", rc);
    hle_exit((int)rc);
    return 0;
}
