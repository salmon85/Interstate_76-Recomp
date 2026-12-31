/*
 * keys.c - host keyboard mapping for the SDL window.
 *
 * The game's stock INPUT.MAP drives on the numeric keypad's plain arrow
 * tokens (UpArrow/DownArrow/LeftArrow/RightArrow = scan 0x48/0x50/0x4B/0x4D,
 * non-extended); the dedicated arrow cluster sends the extended Grey* keys
 * (look/glance).  win32hle's screen.c maps SDL keypad scancodes to VKs but
 * leaves their scan codes 0, and the game reads key state from lParam's scan
 * code (a zero scan is dropped in WndProc), so the stock driving keys did
 * nothing in a real window.
 *
 * This hook runs before screen.c's own mapping and supplies the real PS/2
 * set-1 scan codes for keypad keys (and Pause).  It does not remap any other
 * key: the stock INPUT.MAP drives on the keypad's plain arrow tokens, glances
 * with the dedicated arrow cluster (Grey* tokens) and keeps WASD on its
 * vanilla actions (radar camera, ignition, etc.).
 * Held keys remember the mapping chosen on key-down so modifier changes or a
 * state change cannot leave a key stuck down.
 */
#include <stdint.h>
#include <SDL.h>
#include "win32hle.h"
#include "i76.h"

static uint32_t g_vk[SDL_NUM_SCANCODES];
static uint32_t g_scan[SDL_NUM_SCANCODES];

int i76_key_hook(int sc, int down) {
    if (sc < 0 || sc >= SDL_NUM_SCANCODES) return 0;

    if (!down) {
        if (!g_vk[sc]) return 0;
        uint32_t vk = g_vk[sc], scan = g_scan[sc];
        g_vk[sc] = g_scan[sc] = 0;
        hle_input_key(0, vk, scan);
        return 1;
    }

    if (g_vk[sc]) {                  /* repeat of a key already mapped down */
        hle_input_key(1, g_vk[sc], g_scan[sc]);
        return 1;
    }

    uint32_t vk = 0, scan = 0;
    switch (sc) {
    case SDL_SCANCODE_KP_0:      vk = 0x60; scan = 0x52; break;
    case SDL_SCANCODE_KP_1:      vk = 0x61; scan = 0x4F; break;
    case SDL_SCANCODE_KP_2:      vk = 0x62; scan = 0x50; break;
    case SDL_SCANCODE_KP_3:      vk = 0x63; scan = 0x51; break;
    case SDL_SCANCODE_KP_4:      vk = 0x64; scan = 0x4B; break;
    case SDL_SCANCODE_KP_5:      vk = 0x65; scan = 0x4C; break;
    case SDL_SCANCODE_KP_6:      vk = 0x66; scan = 0x4D; break;
    case SDL_SCANCODE_KP_7:      vk = 0x67; scan = 0x47; break;
    case SDL_SCANCODE_KP_8:      vk = 0x68; scan = 0x48; break;
    case SDL_SCANCODE_KP_9:      vk = 0x69; scan = 0x49; break;
    case SDL_SCANCODE_KP_PERIOD: vk = 0x6E; scan = 0x53; break;
    case SDL_SCANCODE_KP_ENTER:  vk = 0x0D; scan = 0x1C; break;
    case SDL_SCANCODE_KP_PLUS:   vk = 0x6B; scan = 0x4E; break;
    case SDL_SCANCODE_KP_MINUS:  vk = 0x6D; scan = 0x4A; break;
    case SDL_SCANCODE_KP_MULTIPLY: vk = 0x6A; scan = 0x37; break;
    case SDL_SCANCODE_KP_DIVIDE: vk = 0x6F; scan = 0x35; break;
    case SDL_SCANCODE_PAUSE:     vk = 0x13; scan = 0x45; break;
    default: break;
    }

    if (!vk) return 0;               /* let win32hle's screen.c handle it */
    g_vk[sc] = vk;
    g_scan[sc] = scan;
    hle_input_key(1, vk, scan);
    return 1;
}
