/* glide.h - host implementation of the Glide 2.x exports ZGLIDE.DLL imports,
 * plus the backend-agnostic renderer state and IRenderBackend interface. */
#pragma once
#include <stdint.h>
#include "win32hle.h"

extern const win32hle_shim i76_glide_shims[];
void i76_glide_state_reset(void);
void i76_glide_report(void);

/* Graphics API selection (0 software, 1 opengl, 2 direct3d, 3 vulkan). */
void i76_glide_set_api(int api);
int  i76_glide_api(void);
/* Frame provider for the patched SDL presenter / screenshots. */
int  i76_glide_get_frame(const uint8_t **px, int *w, int *h, int *pitch, int *bpp, unsigned *seq);
extern void (*i76_glide_swap_hook)(void);
extern int i76_skip_screen_pace;

/* Snapshot counters useful to a watchdog/status line or tests. */
typedef struct {
    uint64_t frames, swaps, lfb_locks, tris, lines, points;
    uint64_t tex_uploads, tex_sources, tex_tables;
} i76_glide_stats_t;
void i76_glide_stats(i76_glide_stats_t *out);
