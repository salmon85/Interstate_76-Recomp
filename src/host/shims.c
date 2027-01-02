/*
 * shims.c - Win32 answers the game's modules need that win32hle hasn't got,
 * or answers differently. Registered before win32hle's, so these win.
 *
 *  - LoadLibraryA/GetProcAddress/FreeLibrary: the lifted game modules
 *    (I76SHELL.DLL, ZDX5DRAW.DLL) and their exports; everything else goes on
 *    to win32hle.
 *  - anetdll.dll (Activision's network wrapper over DirectPlay): no
 *    transports; single player is all this build answers.
 *  - smackw32.dll (RAD Smacker video): answered by smack.c.
 *  - the WINMM aux device: none.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#ifdef _WIN32
#include <windows.h>
#endif

#include "win32hle.h"
#include "i76.h"

static recomp_func_t hle_own(const win32hle_shim *t, const char *name) {
    for (; t->name; t++) if (!strcmp(t->name, name)) return t->fn;
    hle_fatal("win32hle has no %s", name);
    return NULL;
}

/* ---- modules -------------------------------------------------------------- */
static void k_LoadLibraryA(void) {
    const char *name = A32(0) ? ASTR(0) : NULL;
    i76_module *m = name ? i76_module_named(name) : NULL;
    if (m) {
        uint32_t base = i76_load_library(name);
        if (base) RET(base, 1);
    }
    hle_own(win32hle_module, "LoadLibraryA")();
}
static void k_GetProcAddress(void) {
    i76_module *m = i76_module_at(A32(0));
    if (m) {
        uint32_t n = A32(1);
        uint32_t va = n < 0x10000u ? i76_export_of(m, NULL, n) : i76_export_of(m, ASTR(1), 0);
        if (!va) hle_set_last_error(127);
        RET(va, 2);
    }
    hle_own(win32hle_module, "GetProcAddress")();
}
static void k_FreeLibrary(void) {
    if (i76_free_library(A32(0))) RET(1, 1);
    hle_own(win32hle_module, "FreeLibrary")();
}
static void k_DisableThreadLibraryCalls(void) { RET(1, 1); }

/* ---- WINMM aux ------------------------------------------------------------ */
#define MMSYSERR_NODRIVER 6u
static void w_auxGetNumDevs(void)      { RET(0, 0); }
static void w_auxGetDevCapsA(void)     { RET(MMSYSERR_NODRIVER, 3); }
static void w_auxSetVolume(void)       { RET(MMSYSERR_NODRIVER, 2); }

/* ---- anetdll.dll (DirectPlay 3): there are no transports ------------------ */
/* anetdll's exports are __cdecl: the game's own code pops the arguments after
 * every call (`call edi; add esp, 0x18`), so these stubs must pop only the
 * RECOMP_ICALL return slot — popping the arguments too made every call site
 * drift the stack upward (sub_00454090's retry loop ran out of stack).
 *
 * The mission-start path (sub_00452D40 -> sub_00454090) still goes through the
 * anetdll session layer in single player: dpEnumGroups must invoke the game's
 * callback (0x4554E0) with a group id, or sub_00454090 waits for it for ever;
 * then dpEnumPlayers / dpEnumGroupPlayers enumerate one local player (2, the
 * callbacks skip the 0xFA01 sentinel). */
#define DPERR_UNAVAILABLE 0x887700BBu
#define DPERR_NOTCONNECTED 0x887700A2u
#define DPERR_NOMESSAGES 0x88770082u
static void a_fail_0(void)  { RET(DPERR_UNAVAILABLE, 0); }
static void a_ok_0(void)    { RET(0, 0); }
/* A session callback is a guest __stdcall with four arguments (ret 0x10). */
static void a_cb(uint32_t fn, uint32_t a, uint32_t b) {
    if (!fn) return;
    uint32_t args[4] = { a, b, 0, 0 };
    hle_call_guest(fn, 4, args);
}
static void a_dpEnumGroups(void) {                /* (h, ?, cb, ?, ?) */
    a_cb(A32(2), 1, 1); RET(0, 0);
}
static void a_dpEnumPlayers(void) {               /* (h, ?, cb, ?, ?) */
    a_cb(A32(2), 2, 1); RET(0, 0);
}
static void a_dpEnumGroupPlayers(void) {          /* (h, group, ?, cb, ?) */
    a_cb(A32(3), 2, 1); RET(0, 0);
}
static void a_dpGetPlayerName(void) {             /* (h, id, buf, size) */
    uint32_t buf = A32(2), n = A32(3);
    if (buf && n) snprintf((char *)ADDR(buf), n, "Player");
    RET(0, 0);
}
static void a_dpReceive(void) { RET(DPERR_NOMESSAGES, 0); }
static void a_dpSend(void)    { RET(0, 0); }

/* ---- misc win32 win32hle hasn't got --------------------------------------- */
/* The game keeps its clock as a float32 of seconds since boot
 * (GetTickCount() * 0.001): with a host uptime of days the float's 62 ms
 * granularity swallows the per-frame deltas (the clock freezes and
 * sub_00452F20's 5 s session timer never expires). Start the guest's clock at
 * 1 s and let it run from there. */
static uint32_t g_tick0;
static void k_GetTickCount_rel(void) {
    uint32_t now = hle_ticks_ms();
    if (!g_tick0) g_tick0 = now - 1000u;
    RET(now - g_tick0, 0);
}
static void k_HeapCompact(void) { RET(0, 2); }
/* CopyFileA by temp file + rename.  The game copies each mission's .TER file
 * to the shared "another.sat" and maps that file; truncating the destination
 * in place while any instance still has the old inode mapped raises SIGBUS
 * on the next terrain sample.  Replacing the path atomically leaves existing
 * mappings of the old inode valid, and a failed copy never leaves a truncated
 * destination behind. */
static void k_CopyFileA(void) {                         /* (src, dst, failIfExists) */
    const char *src = ASTR(0), *dst = ASTR(1);
    char a[1024], b[1024], tmp[1200];
    int ok = 0;
    if (!src || !dst || !*src || !*dst) {
        hle_set_last_error(2);                          /* ERROR_FILE_NOT_FOUND */
        RET(0, 3);
    }
    hle_host_path(src, a, sizeof a);
    int dst_exists = hle_host_path(dst, b, sizeof b);
    hle_host_path_for_write(dst, b, sizeof b, 0);
    if (A32(2) && dst_exists) {
        hle_set_last_error(80);                         /* ERROR_FILE_EXISTS */
        RET(0, 3);
    }
    int in = open(a, O_RDONLY | O_CLOEXEC);
    if (in < 0) {
        hle_set_last_error(2);
        RET(0, 3);
    }
    snprintf(tmp, sizeof tmp, "%s.i76tmp.%ld", b, (long)getpid());
    int out = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (out < 0) {
        close(in);
        hle_set_last_error(5);                          /* ERROR_ACCESS_DENIED */
        RET(0, 3);
    }
    ok = 1;
    char buf[65536];
    for (;;) {
        ssize_t r = read(in, buf, sizeof buf);
        if (r < 0) {
            if (errno == EINTR) continue;
            ok = 0;
            break;
        }
        if (r == 0) break;
        ssize_t off = 0;
        while (off < r) {
            ssize_t w = write(out, buf + off, (size_t)(r - off));
            if (w < 0) {
                if (errno == EINTR) continue;
                ok = 0;
                break;
            }
            if (w == 0) { ok = 0; break; }
            off += w;
        }
        if (!ok) break;
    }
    if (close(out) != 0) ok = 0;
    close(in);
#ifdef _WIN32
    if (ok && !MoveFileExA(tmp, b, MOVEFILE_REPLACE_EXISTING)) ok = 0;
#else
    if (ok && rename(tmp, b) != 0) ok = 0;
#endif
    if (!ok) unlink(tmp);
    if (ok) hle_path_changed();
    else hle_set_last_error(5);
    RET((uint32_t)ok, 3);
}
/* The game's .map animation objects (44A3A6) read +0x14 (rate) and +0x18
 * (flags) right after HeapAlloc(h, 0, 0x34) without initialising them, so
 * they rely on fresh heap blocks being zero. A recycled block with stale data
 * can set the flags bit and start a zero-interval timer, which spins forever
 * in sub_0044B2D0. Keep HeapAlloc zeroed like fresh Windows heap pages. */
static void k_HeapAlloc_zero(void) {                    /* (hHeap, flags, size) */
    RET(hle_va(hle_heap_alloc(A32(2), 1)), 3);
}
/* PostMessageA/SendMessageA tracing: the shell's own screen protocol rides on
 * 0xC0xx messages posted to the game window (I76_MSGS=1). */
static void msg_PostMessageA(void) {
    uint32_t h = A32(0), m = A32(1), w = A32(2), l = A32(3);
    if (getenv("I76_MSGS") || (i76_verbose && m >= 0xC000))
        fprintf(stderr, "[post] hwnd=%X msg=%04X w=%08X l=%08X\n", h, m, w, l);
    hle_post_message(h, m, w, l);
    RET(1, 4);
}
/* Game loops that spin on GetCursorPos / GetAsyncKeyState (the shell's modal
 * dialogs wait like this) never reach a message pump, so the scripted-input
 * queue would stall with a button-down still pending. Run the queue from
 * here too. */
void i76_auto_tick(void);
/* The shell's modal dialogs (Save Bookmark name entry, overwrite YES/NO,
 * "leave field salvage" YES/NO) poll GetCursorPos / GetAsyncKeyState in a
 * tight loop without pumping the window message queue.  In a real SDL
 * window that leaves SDL's event queue undrained, so the mouse and keyboard
 * appear dead and the game looks frozen.  Drain SDL events (and the scripted
 * input queue) on every poll. */
static void u_poll_pump(void) {
    hle_screen_pump();
    i76_auto_tick();
}
static void u_GetCursorPos_tick(void) {
    u_poll_pump();
    int x = 0, y = 0;
    hle_input_position(&x, &y);
    if (A32(0)) { MEM32(A32(0)) = (uint32_t)x; MEM32(A32(0) + 4) = (uint32_t)y; }
    RET(1, 1);
}
static void u_GetAsyncKeyState_tick(void) {
    u_poll_pump();
    uint32_t vk = A32(0) & 0xFF;
    static uint8_t prev[256], hit[256];
    int down = (hle_input_vk(vk) & 0x80) != 0;
    if (down && !prev[vk]) hit[vk] = 1;      /* pressed since the last read */
    prev[vk] = (uint8_t)down;
    uint32_t r = (down ? 0x8000u : 0u) | (hit[vk] ? 1u : 0u);
    hit[vk] = 0;
    RET(r, 1);
}
static void u_GetKeyState_tick(void) {
    u_poll_pump();
    uint32_t vk = A32(0) & 0xFF;
    int down = (hle_input_vk(vk) & 0x80) != 0;
    RET(down ? 0xFF80u : 0u, 1);
}
static void msg_SendMessageA(void) {
    uint32_t h = A32(0), m = A32(1), w = A32(2), l = A32(3);
    if (getenv("I76_MSGS") || (i76_verbose && m >= 0xC000))
        fprintf(stderr, "[send] hwnd=%X msg=%04X w=%08X l=%08X\n", h, m, w, l);
    RET(hle_send(h, m, w, l), 4);
}
static void u_GetKeyboardType(void) {
    uint32_t t = A32(0);
    RET(t == 0 ? 4u : t == 1 ? 0u : 12u, 1);   /* enhanced 101/102-key, 12 function keys */
}
static void u_LoadCursorFromFileA(void) { RET(0x0000C001u, 1); }   /* a plain handle */
static void g_GdiFlush(void) { RET(1, 0); }
static void g_SetMapperFlags(void) { RET(0, 2); }
/* SetDIBitsToDevice(hdc, x, y, dx, dy, srcX, srcY, start, lines, bits, bmi, usage):
 * one-to-one StretchDIBits. */
static void g_SetDIBitsToDevice(void) {
    uint32_t args[13];
    args[0] = A32(0); args[1] = A32(1); args[2] = A32(2); args[3] = A32(3); args[4] = A32(4);
    args[5] = A32(5); args[6] = A32(6) + (int32_t)A32(7);
    args[7] = A32(3); args[8] = A32(8); args[9] = A32(9); args[10] = A32(10);
    args[11] = A32(11); args[12] = 0x00CC0020u;      /* SRCCOPY */
    uint32_t r = hle_call_guest(hle_resolve("StretchDIBits"), 13, args);
    RET(r, 12);
}
/* GetTextExtentExPointA(hdc, str, count, maxExtent, lpnFit, lpDx, lpsize) */
static void g_GetTextExtentExPointA(void) {
    uint32_t hdc = A32(0), str = A32(1), count = A32(2), maxext = A32(3);
    uint32_t pfit = A32(4), pdx = A32(5), psize = A32(6);
    int fit = 0;
    int32_t total = 0;
    uint32_t mark = hle_scratch_mark(), sz = hle_scratch(8);
    for (uint32_t i = 0; i < count; i++) {
        uint32_t args[4] = { hdc, str, i + 1, sz };
        hle_call_guest(hle_resolve("GetTextExtentPoint32A"), 4, args);
        total = (int32_t)MEM32(sz);
        if (pdx) MEM32(pdx + 4 * i) = (uint32_t)total;
        if (maxext && (uint32_t)total > maxext) break;
        fit = (int)i + 1;
    }
    if (pfit) MEM32(pfit) = (uint32_t)fit;
    if (psize) { MEM32(psize) = (uint32_t)total; MEM32(psize + 4) = 16; }
    hle_scratch_release(mark);
    RET(1, 7);
}

/* ---- virtual CD-ROM drives: D: I76_CD2, E: I76_CD1 ----------------------- */
extern const win32hle_shim win32hle_kernel32_ext[];
extern const win32hle_shim win32hle_kernel32_crt[];
static int cd_label(char letter, const char **label) {
    if (letter == 'D' || letter == 'd') { *label = "I76_CD2"; return 1; }
    if (letter == 'E' || letter == 'e') { *label = "I76_CD1"; return 1; }
    return 0;
}
static void k_GetLogicalDrives(void) { if (getenv("I76_DEBUG_CD")) fprintf(stderr, "[cd] GetLogicalDrives\n"); RET(0x4u | 0x8u | 0x10u | (1u << 25), 0); }
static void k_GetDriveTypeA(void) {
    const char *r = ASTR(0), *label;
    if (getenv("I76_DEBUG_CD")) fprintf(stderr, "[cd] GetDriveTypeA(%s)\n", r ? r : "(null)");
    if (r && r[0] && r[1] == ':' && cd_label(r[0], &label)) RET(5u, 1);   /* DRIVE_CDROM */
    hle_own(win32hle_kernel32_ext, "GetDriveTypeA")();
}
static void k_GetVolumeInformationA(void) {
    const char *r = ASTR(0), *label;
    if (getenv("I76_DEBUG_CD")) fprintf(stderr, "[cd] GetVolumeInformationA(%s)\n", r ? r : "(null)");
    if (r && r[0] && r[1] == ':' && cd_label(r[0], &label)) {
        char *name = ASTR(1), *fs = ASTR(6);
        if (name && A32(2)) snprintf(name, A32(2), "%s", label);
        if (A32(3)) MEM32(A32(3)) = 0x1234ABCDu;
        if (A32(4)) MEM32(A32(4)) = 255;
        if (A32(5)) MEM32(A32(5)) = 0u;
        if (fs && A32(7)) snprintf(fs, A32(7), "CDFS");
        RET(1, 8);
    }
    hle_own(win32hle_kernel32_ext, "GetVolumeInformationA")();
}

const win32hle_shim i76_shims[] = {
    { "LoadLibraryA", k_LoadLibraryA }, { "GetProcAddress", k_GetProcAddress }, { "FreeLibrary", k_FreeLibrary },
    { "DisableThreadLibraryCalls", k_DisableThreadLibraryCalls },
    { "GetLogicalDrives", k_GetLogicalDrives }, { "GetDriveTypeA", k_GetDriveTypeA },
    { "GetVolumeInformationA", k_GetVolumeInformationA },
    { "HeapCompact", k_HeapCompact }, { "CopyFileA", k_CopyFileA }, { "GetKeyboardType", u_GetKeyboardType },
    { "LoadCursorFromFileA", u_LoadCursorFromFileA },
    { "GdiFlush", g_GdiFlush }, { "SetMapperFlags", g_SetMapperFlags },
    { "SetDIBitsToDevice", g_SetDIBitsToDevice }, { "GetTextExtentExPointA", g_GetTextExtentExPointA },
    { "auxGetNumDevs", w_auxGetNumDevs }, { "auxGetDevCapsA", w_auxGetDevCapsA }, { "auxSetVolume", w_auxSetVolume },
    { "PostMessageA", msg_PostMessageA }, { "SendMessageA", msg_SendMessageA },
    { "GetTickCount", k_GetTickCount_rel }, { "timeGetTime", k_GetTickCount_rel },
    { "HeapAlloc", k_HeapAlloc_zero },
    { "GetCursorPos", u_GetCursorPos_tick }, { "GetAsyncKeyState", u_GetAsyncKeyState_tick },
    { "GetKeyState", u_GetKeyState_tick },

    /* anetdll (all __cdecl: pop no arguments) */
    { "anetdll.dll#1", a_fail_0 }, { "dpCreate", a_fail_0 }, { "dpDestroy", a_ok_0 },
    { "dpEnumTransports", a_fail_0 }, { "dpEnumSessions", a_fail_0 }, { "dpGetSessionDesc", a_fail_0 },
    { "dpOpen", a_fail_0 }, { "dpClose", a_ok_0 }, { "dpCreatePlayer", a_fail_0 }, { "dpDestroyPlayer", a_ok_0 },
    { "dpSetGameServer", a_fail_0 }, { "dpSetPlayerData", a_ok_0 }, { "dpGetPlayerData", a_ok_0 },
    { "dpSend", a_dpSend }, { "dpReceive", a_dpReceive }, { "dpEnumPlayers", a_dpEnumPlayers }, { "dpEnumGroups", a_dpEnumGroups },
    { "dpEnumGroupPlayers", a_dpEnumGroupPlayers }, { "dpCreateGroup", a_fail_0 }, { "dpAddPlayerToGroup", a_ok_0 },
    { "dpFreeze", a_fail_0 }, { "dpGetPlayerName", a_dpGetPlayerName }, { "dp_enableDebugPrint", a_ok_0 },

    { NULL, NULL }
};
