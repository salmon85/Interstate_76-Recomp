/* glide_backend.h - backend-neutral Glide draw interface.
 *
 * glide.c owns the Glide 2.x state machine, decodes guest vertices/textures
 * and composes the RGB565 LFB at the selected render size.  A render backend
 * only draws textured, alpha-blended triangles into two offscreen RGBA targets,
 * converts
 * them to/from RGB565, and provides textures.
 */
#pragma once
#include <stddef.h>
#include <stdint.h>

#define GLIDE_TARGET_W 640
#define GLIDE_TARGET_H 480

typedef struct {
    float x, y;                 /* screen pixels, origin top-left */
    float r, g, b, a;           /* iterated colour, 0..1 */
    float sow, tow, oow;        /* Glide texture coords: sow=s/w, tow=t/w, oow=1/w */
} glide_vertex_t;

typedef struct {
    int target;                 /* 0 front, 1 back */
    int has_texture;
    uint32_t tex_id;            /* Glide TMU address */
    int tex_has_alpha;          /* source format was ARGB (1555/4444) */
    float u_scale, v_scale;     /* aspect scale (1/256 etc.) */
    int filter_linear;
    int clamp_s, clamp_t;       /* 0 wrap, 1 clamp */
    int combine_rgb_fn, combine_rgb_fac, combine_rgb_local, combine_rgb_other, combine_rgb_invert;
    int combine_a_fn, combine_a_fac, combine_a_local, combine_a_other, combine_a_invert;
    int blend_src_rgb, blend_dst_rgb, blend_src_a, blend_dst_a;
    int chroma_enable;
    float chroma_r, chroma_g, chroma_b;
    float const_r, const_g, const_b, const_a;
} glide_batch_state_t;

typedef struct glide_backend {
    const char *name;
    void *priv;
    int  (*init)(struct glide_backend *b, int w, int h, char *err, size_t errlen);
    void (*shutdown)(struct glide_backend *b);
    int  (*upload_texture)(struct glide_backend *b, uint32_t id, int w, int h, int has_alpha,
                           const uint8_t *rgba);
    void (*draw_triangles)(struct glide_backend *b, const glide_batch_state_t *st,
                           const glide_vertex_t *v, int ntris);
    void (*clear)(struct glide_backend *b, int target, float cr, float cg, float cb, float ca);
    int  (*read_target)(struct glide_backend *b, int target, uint16_t *dst, int w, int h);
    int  (*upload_target)(struct glide_backend *b, int target, const uint16_t *src, int w, int h);
    void (*swap_targets)(struct glide_backend *b);
} glide_backend_t;

/* Backend constructors.  init returns 0 on success and fills err on failure. */
int glide_backend_gl_init(glide_backend_t *b, int w, int h, char *err, size_t errlen);
int glide_backend_soft_init(glide_backend_t *b, int w, int h, char *err, size_t errlen);
int glide_backend_vk_init(glide_backend_t *b, int w, int h, char *err, size_t errlen);
int glide_backend_d3d_init(glide_backend_t *b, int w, int h, char *err, size_t errlen);

/* Small shared colour helpers. */
static inline uint16_t glide_rgb888_to_565(uint32_t r, uint32_t g, uint32_t b) {
    if (r > 255) r = 255;
    if (g > 255) g = 255;
    if (b > 255) b = 255;
    return (uint16_t)(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
}
static inline void glide_565_to_888(uint16_t p, uint8_t *r, uint8_t *g, uint8_t *b) {
    uint32_t r5 = (p >> 11) & 31, g6 = (p >> 5) & 63, b5 = p & 31;
    *r = (uint8_t)((r5 << 3) | (r5 >> 2));
    *g = (uint8_t)((g6 << 2) | (g6 >> 4));
    *b = (uint8_t)((b5 << 3) | (b5 >> 2));
}
