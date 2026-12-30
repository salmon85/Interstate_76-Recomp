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

#include "win32hle.h"
#include "host.h"
#include "i76.h"
#include <pthread.h>

int i76_headless, i76_frames;
const char *i76_shot;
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
    const uint8_t *px; const uint32_t *pal; int w, h, pitch, bpp;
    if (!hle_dd_frame(&px, &w, &h, &pitch, &bpp, &pal, NULL)) return 0;
    static uint8_t rgb[SHOT_W * SHOT_H * 3];
    int ow = w > SHOT_W ? SHOT_W : w, oh = h > SHOT_H ? SHOT_H : h;
    frame_rgb(px, w, h, pitch, bpp, pal, rgb, ow, oh);
    return write_bmp(path, rgb, ow, oh);
}
static void on_primary(void) {
    g_frames++;
    if (i76_frames && g_frames >= i76_frames) {
        if (i76_shot) dump_shot(i76_shot);
        fprintf(stderr, "[host] %ld frames shown\n", g_frames);
        hle_exit(0);
    }
}
static unsigned g_last_seq;
static void i76_pump(void) {
    hle_screen_pump();
    const uint8_t *px; const uint32_t *pal; int w, h, pitch, bpp; unsigned seq;
    if (!hle_dd_frame(&px, &w, &h, &pitch, &bpp, &pal, &seq)) return;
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
static void *watchdog_thread(void *arg) {
    int s = (int)(intptr_t)arg;
    sleep((unsigned)s);
    if (i76_shot) dump_shot(i76_shot);
    fprintf(stderr, "[watchdog] %d s: in sub_%08X, last import %s, %ld frames\n", s, g_cur_func,
            g_cur_import ? g_cur_import : "(none)", g_frames);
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

static void on_fault(int sig, siginfo_t *si, void *uc) {
    static volatile int once;
    (void)uc;
    if (__sync_lock_test_and_set(&once, 1)) _exit(3);
    char why[96];
    uintptr_t a = (uintptr_t)si->si_addr, base = (uintptr_t)g_mem_base;
    if (a >= base && a - base < 0x100000000ull)
        snprintf(why, sizeof why, "fault: signal %d at guest 0x%08X", sig, (uint32_t)(a - base));
    else
        snprintf(why, sizeof why, "fault: signal %d, host address %p", sig, si->si_addr);
    report(why);
    _exit(3);
}

static void usage(void) {
    printf("usage: i76 [--game DIR] [--run] [--headless] [--verbose] [--trace] [--watchdog S]\n"
           "           [--fullscreen] [--mute]\n"
           "  --game DIR    the game folder (default: game)\n"
           "  --run         run the game (I76.EXE)\n"
           "  --headless    no window, no sound device\n"
           "  --verbose     each module and stub as it is bound\n");
}

int main(int argc, char **argv) {
    const char *game = "game";
    int run = 0, fullscreen = 0, watchdog = 0, mute = 0;
    setvbuf(stderr, NULL, _IONBF, 0);
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--game") && i + 1 < argc) game = argv[++i];
        else if (!strcmp(argv[i], "--run")) run = 1;
        else if (!strcmp(argv[i], "--headless")) i76_headless = 1;
        else if (!strcmp(argv[i], "--fullscreen")) fullscreen = 1;
        else if (!strcmp(argv[i], "--fullscreen")) fullscreen = 1;
        else if (!strcmp(argv[i], "--mute")) mute = 1;
        else if (!strcmp(argv[i], "--verbose")) i76_verbose = 1;
        else if (!strcmp(argv[i], "--trace")) win32hle_trace = 1;
        else if (!strcmp(argv[i], "--watchdog") && i + 1 < argc) watchdog = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--frames") && i + 1 < argc) i76_frames = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--shot") && i + 1 < argc) {
            static char path[PATH_MAX];
            const char *s = argv[++i];
            if (s[0] != '/') { char cwd[PATH_MAX]; snprintf(path, sizeof path, "%s/%s", getcwd(cwd, sizeof cwd) ? cwd : ".", s); }
            else snprintf(path, sizeof path, "%s", s);
            i76_shot = path;
        }
        else { usage(); return strcmp(argv[i], "--help") != 0; }
    }
    char full[PATH_MAX];
    if (!realpath(game, full)) { fprintf(stderr, "no game folder at %s\n", game); return 1; }

    {   /* faults report on their own stack */
        static uint8_t alt[1 << 16];
        stack_t ss = { .ss_sp = alt, .ss_size = sizeof alt };
        sigaltstack(&ss, NULL);
        struct sigaction sa;
        memset(&sa, 0, sizeof sa);
        sa.sa_sigaction = on_fault;
        sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
        int sigs[] = { SIGSEGV, SIGBUS, SIGFPE, SIGILL };
        for (int i = 0; i < 4; i++) sigaction(sigs[i], &sa, NULL);
    }
    if (i76_headless) setenv("SDL_AUDIODRIVER", "dummy", 1);
    if (mute) hle_dsound_set_master(0.0f);

    win32hle_register(i76_shims);
    win32hle_register(i76_msvcrt_shims);
    win32hle_register(i76_mci_shims);
    win32hle_register(win32hle_eh32);
    recomp_host_init();
    i76_msvcrt_init();
    {   /* CD audio: the user's own I76_CD2 image, beside the game or in the project */
        char cue[PATH_MAX];
        const char *found = NULL;
        static const char *cands[] = { "I76_CD2.CUE", "../Disc Images/I76_CD2.CUE", "../../Disc Images/I76_CD2.CUE", NULL };
        if (getenv("I76_CD_CUE")) found = getenv("I76_CD_CUE");
        for (int k = 0; !found && cands[k]; k++) {
            snprintf(cue, sizeof cue, "%s/%s", full, cands[k]);
            if (access(cue, R_OK) == 0) found = cue;
        }
        i76_mci_init(found);
    }
    hle_set_drive('C', full);
    hle_set_drive('D', full);   /* CD2: CUTSCENE, MISSIONS */
    hle_set_drive('E', full);   /* CD1: I76.ZFS and the rest */
    hle_set_command_line("\"C:\\I76.EXE\"");
    if (i76_load(full) != 0) return 1;
    printf(I76_TITLE " recomp host: %u lifted functions, %d modules, %d imports not implemented yet%s\n",
           recomp_dispatch_count, g_i76_nmod, g_i76_stubs, g_i76_stubs && !i76_verbose ? " (--verbose lists them)" : "");
    if (!run) return 0;
    fflush(stdout);
    if (chdir(full) != 0) { fprintf(stderr, "cannot enter %s\n", full); return 1; }
    int bad = i76_attach_dlls();
    if (bad) { fprintf(stderr, "%d modules would not attach\n", bad); return 1; }
    if (hle_screen_open(I76_TITLE, fullscreen, i76_headless) != 0) return 1;
    hle_dd_primary_hook = on_primary;
    hle_set_pump_hook(i76_pump);
    if (watchdog) {
        pthread_t t;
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
