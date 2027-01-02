/* glide.c - host-side glide2x.dll: the 39 exports ZGLIDE.DLL imports.
 *
 * Backend-agnostic Glide 2.x layer.  ZGLIDE translates the game's renderer
 * commands into these calls; this shim decodes GrVertex/GrTexInfo, keeps the
 * Glide state, batches triangles, manages the RGB565 LFB sized to the selected
 * render mode and asks an IRenderBackend (OpenGL, Vulkan, Direct3D or software)
 * to rasterise and present frames.  The composed LFB is shown by the host's SDL
 * presenter.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <math.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "win32hle.h"
#include "i76.h"
#include "glide.h"
#include "glide_backend.h"

#define RET0(n) RETV(n)
#define RV(v, n) RET((uint32_t)(v), (n))

#define GLIDE_TMU_COUNT 1
#define GLIDE_TMU_BYTES 0x800000u       /* 8 MB TMU (avoids ZGLIDE 2 MB texture rewinds) */
#define GLIDE_BIAS 786432.0f            /* 0x49400000, ZGLIDE screen bias */
#define GLIDE_W GLIDE_TARGET_W
#define GLIDE_H GLIDE_TARGET_H
#define GLIDE_LFB_INFO_SIZE 20u

/* ---- Glide ABI structs --------------------------------------------------- */
typedef struct {
    float x, y, z;
    float r, g, b;
    float ooz;
    float a;
    float oow;
    struct { float sow, tow, oow; } tmu[2];
} gr_vertex_t;                          /* 60 bytes, GLIDE_NUM_TMU == 2 */

typedef struct {
    int32_t smallLod;
    int32_t largeLod;
    int32_t aspectRatio;
    int32_t format;
    uint32_t data;                      /* guest VA */
} gr_texinfo_t;

/* Glide state enums used here. */
#define GR_COMBINE_FUNCTION_ZERO                         0x0
#define GR_COMBINE_FUNCTION_LOCAL                        0x1
#define GR_COMBINE_FUNCTION_LOCAL_ALPHA                  0x2
#define GR_COMBINE_FUNCTION_SCALE_OTHER                  0x3
#define GR_COMBINE_FUNCTION_SCALE_OTHER_ADD_LOCAL        0x4
#define GR_COMBINE_FUNCTION_SCALE_OTHER_ADD_LOCAL_ALPHA  0x5
#define GR_COMBINE_FUNCTION_SCALE_OTHER_MINUS_LOCAL      0x6
#define GR_COMBINE_FUNCTION_BLEND                        0x7
#define GR_COMBINE_FUNCTION_SCALE_OTHER_MINUS_LOCAL_ADD_LOCAL_ALPHA 0x8
#define GR_COMBINE_FUNCTION_BLEND_LOCAL                  0x9
#define GR_COMBINE_FUNCTION_SCALE_MINUS_LOCAL_ADD_LOCAL_ALPHA 0x10

#define GR_COMBINE_FACTOR_ZERO                    0x0
#define GR_COMBINE_FACTOR_LOCAL                   0x1
#define GR_COMBINE_FACTOR_OTHER_ALPHA             0x2
#define GR_COMBINE_FACTOR_LOCAL_ALPHA             0x3
#define GR_COMBINE_FACTOR_TEXTURE_ALPHA           0x4
#define GR_COMBINE_FACTOR_LOD_FRACTION            0x5
#define GR_COMBINE_FACTOR_ONE                     0x8
#define GR_COMBINE_FACTOR_ONE_MINUS_LOCAL         0x9
#define GR_COMBINE_FACTOR_ONE_MINUS_OTHER_ALPHA   0xa
#define GR_COMBINE_FACTOR_ONE_MINUS_LOCAL_ALPHA   0xb
#define GR_COMBINE_FACTOR_ONE_MINUS_TEXTURE_ALPHA 0xc
#define GR_COMBINE_FACTOR_ONE_MINUS_LOD_FRACTION  0xd

#define GR_COMBINE_LOCAL_ITERATED  0x0
#define GR_COMBINE_LOCAL_CONSTANT  0x1
#define GR_COMBINE_LOCAL_DEPTH     0x2
#define GR_COMBINE_OTHER_ITERATED  0x0
#define GR_COMBINE_OTHER_TEXTURE   0x1
#define GR_COMBINE_OTHER_CONSTANT  0x2

#define GR_TEXFMT_RGB_565          0xa
#define GR_TEXFMT_ARGB_1555        0xb
#define GR_TEXFMT_ARGB_4444        0xc
#define GR_TEXFMT_P_8              0x5
#define GR_TEXFMT_INTENSITY_8      0x3

#define GR_LFB_WRITE_ONLY          0x01u
#define GR_LFB_READ_ONLY           0x00u
#define GR_BUFFER_FRONTBUFFER      0
#define GR_BUFFER_BACKBUFFER       1
#define GR_BUFFER_AUXBUFFER        2
#define GR_LFBWRITEMODE_565        0
#define GR_ORIGIN_UPPER_LEFT       0

#define GR_CHROMAKEY_DISABLE       0
#define GR_CHROMAKEY_ENABLE        1

#define GR_BLEND_ZERO              0x0
#define GR_BLEND_SRC_ALPHA         0x1
#define GR_BLEND_SRC_COLOR         0x2
#define GR_BLEND_DST_ALPHA         0x3
#define GR_BLEND_ONE               0x4
#define GR_BLEND_ONE_MINUS_SRC_ALPHA 0x5
#define GR_BLEND_ONE_MINUS_SRC_COLOR 0x6
#define GR_BLEND_ONE_MINUS_DST_ALPHA 0x7
#define GR_BLEND_ALPHA_SATURATE    0xf

#define STATE_BLOB_SIZE 312u

typedef struct {
    int32_t combine_rgb_fn, combine_rgb_fac, combine_rgb_local, combine_rgb_other, combine_rgb_invert;
    int32_t combine_a_fn, combine_a_fac, combine_a_local, combine_a_other, combine_a_invert;
    int32_t tex_rgb_fn, tex_rgb_fac, tex_a_fn, tex_a_fac, tex_rgb_invert, tex_a_invert;
    int32_t blend_src_rgb, blend_dst_rgb, blend_src_a, blend_dst_a;
    int32_t cull_mode;
    int32_t depth_mode, depth_func, depth_mask;
    int32_t fog_mode;
    uint32_t fog_color;
    int32_t chroma_mode;
    uint32_t chroma_value;
    uint32_t constant_color;
    int32_t render_buffer;
    int32_t clamp_s[GLIDE_TMU_COUNT], clamp_t[GLIDE_TMU_COUNT];
    int32_t filter_min[GLIDE_TMU_COUNT], filter_mag[GLIDE_TMU_COUNT];
    int32_t mip_mode[GLIDE_TMU_COUNT], mip_blend[GLIDE_TMU_COUNT];
    uint32_t tex_addr[GLIDE_TMU_COUNT];
    uint32_t tex_start[GLIDE_TMU_COUNT];
    int32_t tex_aspect[GLIDE_TMU_COUNT];
    int32_t tex_present;
} gr_state_t;

static gr_state_t g_gs;
static int g_inited, g_open, g_width = GLIDE_W, g_height = GLIDE_H;
static uint8_t *g_lfb;
static uint32_t g_lfb_va;
static int g_target_synced[2];
static uint8_t *g_present_px;
static unsigned g_present_seq;
static int g_has_presented;
static int g_trace = -1;
static i76_glide_stats_t g_stats;
static uint64_t g_call_count[64];

/* ---- render backend + API selection -------------------------------------- */
static glide_backend_t g_be;
static int g_be_valid, g_be_fallback;
static int g_api_requested = 1;          /* 0 software, 1 opengl, 2 d3d, 3 vulkan */
static int g_active_api = -1;
void (*i76_glide_swap_hook)(void);
extern uint32_t i76_display_render_w(void);
extern uint32_t i76_display_render_h(void);
static int g_be_w = GLIDE_W, g_be_h = GLIDE_H;
static size_t g_lfb_cap, g_present_cap;

static void switch_backend_live(int api);

void i76_glide_set_api(int api) {
    if (api < 0 || api > 3) api = 1;
    if (api == g_api_requested) return;
    g_api_requested = api;
    if (g_be_valid && !g_open) {
        g_be.shutdown(&g_be);
        memset(&g_be, 0, sizeof g_be);
        g_be_valid = 0;
        g_active_api = -1;
    } else if (g_be_valid && g_open) {
        switch_backend_live(api);
    }
}
int i76_glide_api(void) { return g_api_requested; }

static int init_backend_for(int api, char *err, size_t errlen) {
    if (g_be_valid) { g_be.shutdown(&g_be); memset(&g_be, 0, sizeof g_be); g_be_valid = 0; }
    int rc = -1;
    g_be_fallback = 0;
    char e[256] = { 0 };
    if (api == 0) {
        rc = glide_backend_soft_init(&g_be, g_width, g_height, err, errlen);
        g_active_api = 0;
    } else if (api == 2) {
#ifdef _WIN32
        rc = glide_backend_d3d_init(&g_be, g_width, g_height, e, sizeof e);
        if (rc != 0) { fprintf(stderr, "[glide] direct3d backend unavailable: %s\n", e); }
        g_active_api = 2;
#else
        rc = glide_backend_soft_init(&g_be, g_width, g_height, e, sizeof e);
        g_active_api = 0;
        g_be_fallback = 1;
#endif
    } else if (api == 3) {
        rc = glide_backend_vk_init(&g_be, g_width, g_height, e, sizeof e);
        if (rc != 0) fprintf(stderr, "[glide] vulkan backend unavailable: %s\n", e);
        g_active_api = 3;
    } else {
        rc = glide_backend_gl_init(&g_be, g_width, g_height, e, sizeof e);
        if (rc != 0) fprintf(stderr, "[glide] opengl backend unavailable: %s\n", e);
        g_active_api = 1;
    }
    if (rc != 0) {
        if (api != 0) {
            fprintf(stderr, "[glide] falling back to software backend\n");
            rc = glide_backend_soft_init(&g_be, g_width, g_height, err, errlen);
            g_active_api = 0;
            g_be_fallback = 1;
        } else {
            if (err) snprintf(err, errlen, "software backend failed");
            return -1;
        }
    }
    g_be_valid = 1;
    return 0;
}

static void glide_flush_batch(void);
static void mark_all_textures_dirty(void);

/* Live backend switch while a Glide session is open: preserve both offscreen
 * targets (RGB565 round-trip), then re-upload every cached texture lazily. */
static void switch_backend_live(int api) {
    if (!g_be_valid) return;
    glide_flush_batch();
    size_t bytes = (size_t)g_width * g_height * 2u;
    uint16_t *save = (uint16_t *)malloc(bytes * 2u);
    if (save) {
        g_be.read_target(&g_be, 0, save, g_width, g_height);
        g_be.read_target(&g_be, 1, save + (size_t)g_width * g_height, g_width, g_height);
    }
    g_be.shutdown(&g_be);
    memset(&g_be, 0, sizeof g_be);
    g_be_valid = 0;
    char err[256] = { 0 };
    if (init_backend_for(api, err, sizeof err) != 0) {
        fprintf(stderr, "[glide] backend switch failed: %s\n", err);
        free(save);
        return;
    }
    mark_all_textures_dirty();
    if (save) {
        g_be.upload_target(&g_be, 0, save, g_width, g_height);
        g_be.upload_target(&g_be, 1, save + (size_t)g_width * g_height, g_width, g_height);
        free(save);
    }
    fprintf(stderr, "[glide] backend -> %s%s\n", g_be.name ? g_be.name : "?",
            g_be_fallback ? " (fallback)" : "");
}

/* ---- texture cache ------------------------------------------------------- */
#define TEX_HASH 32768
typedef struct {
    int used;
    uint32_t key;               /* tmu<<24 | addr */
    uint32_t addr;
    int w, h, aspect, format, has_alpha;
    int generation, uploaded_gen;
    uint8_t *rgba;
} glide_tex_t;
static glide_tex_t g_tex[TEX_HASH];
static int g_ntex;
static uint32_t g_light_tex_key;

static uint32_t tex_key_of(uint32_t tmu, uint32_t addr) { return (tmu << 24) | (addr & 0x00ffffffu); }
static int tex_slot(uint32_t key) {
    uint32_t h = key; h ^= h >> 16; h *= 0x7feb352du; h ^= h >> 15; h *= 0x846ca68bu; h ^= h >> 16;
    uint32_t s = h & (TEX_HASH - 1);
    for (int i = 0; i < TEX_HASH; i++) {
        uint32_t p = (s + (uint32_t)i) & (TEX_HASH - 1);
        if (!g_tex[p].used || g_tex[p].key == key) return (int)p;
    }
    return -1;
}
static glide_tex_t *tex_find(uint32_t key) {
    int s = tex_slot(key);
    if (s < 0) return NULL;
    return (g_tex[s].used && g_tex[s].key == key) ? &g_tex[s] : NULL;
}
static void mark_all_textures_dirty(void) {
    for (int i = 0; i < (int)(sizeof g_tex / sizeof g_tex[0]); i++)
        if (g_tex[i].used) g_tex[i].uploaded_gen = -1;
}

static void lod_dims(int aspect, int lod, int *w, int *h) {
    if (aspect < 0) aspect = 0;
    if (aspect > 6) aspect = 6;
    if (lod < 0) lod = 0;
    if (lod > 8) lod = 8;
    int base = 256 >> lod;
    int ww = base, hh = base;
    if (aspect < 3) hh = base >> (3 - aspect);
    else if (aspect > 3) ww = base >> (aspect - 3);
    if (ww < 1) ww = 1;
    if (hh < 1) hh = 1;
    *w = ww; *h = hh;
}
static void aspect_scales(int aspect, float *u, float *v) {
    static const float us[7] = { 1.0f/256, 1.0f/256, 1.0f/256, 1.0f/256, 2.0f/256, 4.0f/256, 8.0f/256 };
    static const float vs[7] = { 8.0f/256, 4.0f/256, 2.0f/256, 1.0f/256, 1.0f/256, 1.0f/256, 1.0f/256 };
    if (aspect < 0 || aspect > 6) aspect = 3;
    *u = us[aspect]; *v = vs[aspect];
}

static int tex_uploaded(glide_tex_t *t) {
    if (!t || !g_be_valid) return 0;
    if (t->uploaded_gen == t->generation) return 1;
    if (!g_be.upload_texture(&g_be, t->key, t->w, t->h, t->has_alpha, t->rgba)) return 0;
    t->uploaded_gen = t->generation;
    return 1;
}

/* ---- batching ------------------------------------------------------------ */
#define BATCH_MAX_VERTS (4096 * 3)
static glide_vertex_t g_batch_verts[BATCH_MAX_VERTS];
static int g_batch_nverts, g_batch_ntris;

static void encode_vertex(const gr_vertex_t *gv, glide_vertex_t *v) {
    v->x = gv->x - GLIDE_BIAS;
    v->y = gv->y - GLIDE_BIAS;
    v->r = gv->r * (1.0f / 255.0f);
    v->g = gv->g * (1.0f / 255.0f);
    v->b = gv->b * (1.0f / 255.0f);
    v->a = gv->a * (1.0f / 255.0f);
    /* Soft headlight pool: the engine authors the light pass at 30/255 alpha;
     * lift it so the long gradient beam is readable at night without washing
     * out the road. */
    if (g_light_tex_key && g_gs.tex_present && g_gs.tex_addr[0] == (g_light_tex_key & 0x00ffffffu)) {
        v->a *= 2.2f;
        if (v->a > 1.0f) v->a = 1.0f;
    }
    v->sow = gv->tmu[0].sow;
    v->tow = gv->tmu[0].tow;
    v->oow = gv->oow;
}

static int combine_uses_texture(int fn, int fac, int other) {
    /* LOCAL / LOCAL_ALPHA / ZERO do not read OTHER or the factor. */
    if (fn == GR_COMBINE_FUNCTION_ZERO || fn == GR_COMBINE_FUNCTION_LOCAL ||
        fn == GR_COMBINE_FUNCTION_LOCAL_ALPHA) return 0;
    if (fn >= GR_COMBINE_FUNCTION_SCALE_OTHER && fn <= GR_COMBINE_FUNCTION_SCALE_OTHER_MINUS_LOCAL_ADD_LOCAL_ALPHA &&
        other == GR_COMBINE_OTHER_TEXTURE) return 1;
    if (fac == GR_COMBINE_FACTOR_TEXTURE_ALPHA || fac == GR_COMBINE_FACTOR_ONE_MINUS_TEXTURE_ALPHA) return 1;
    if (fac == GR_COMBINE_FACTOR_OTHER_ALPHA && other == GR_COMBINE_OTHER_TEXTURE) return 1;
    return 0;
}
static int blend_uses_alpha(const glide_batch_state_t *bs) {
    if (bs->blend_src_rgb == GR_BLEND_ONE && bs->blend_dst_rgb == GR_BLEND_ZERO) return 0;
    int f[4] = { bs->blend_src_rgb, bs->blend_dst_rgb, bs->blend_src_a, bs->blend_dst_a };
    for (int i = 0; i < 4; i++)
        if (f[i] == GR_BLEND_SRC_ALPHA || f[i] == GR_BLEND_DST_ALPHA ||
            f[i] == GR_BLEND_ONE_MINUS_SRC_ALPHA || f[i] == GR_BLEND_ONE_MINUS_DST_ALPHA ||
            f[i] == GR_BLEND_ALPHA_SATURATE) return 1;
    return 0;
}
static int state_uses_texture(void) {
    if (!g_gs.tex_present) return 0;
    int rgb_fn = g_gs.combine_rgb_fn;
    int a_fn = g_gs.combine_a_fn;
    int rgb_other_tex = g_gs.combine_rgb_other == GR_COMBINE_OTHER_TEXTURE &&
                        (rgb_fn == GR_COMBINE_FUNCTION_SCALE_OTHER ||
                         rgb_fn == GR_COMBINE_FUNCTION_SCALE_OTHER_ADD_LOCAL ||
                         rgb_fn == GR_COMBINE_FUNCTION_SCALE_OTHER_ADD_LOCAL_ALPHA ||
                         rgb_fn == GR_COMBINE_FUNCTION_SCALE_OTHER_MINUS_LOCAL ||
                         rgb_fn == GR_COMBINE_FUNCTION_BLEND ||
                         rgb_fn == GR_COMBINE_FUNCTION_SCALE_OTHER_MINUS_LOCAL_ADD_LOCAL_ALPHA);
    int a_other_tex = g_gs.combine_a_other == GR_COMBINE_OTHER_TEXTURE &&
                      (a_fn == GR_COMBINE_FUNCTION_SCALE_OTHER ||
                       a_fn == GR_COMBINE_FUNCTION_SCALE_OTHER_ADD_LOCAL ||
                       a_fn == GR_COMBINE_FUNCTION_SCALE_OTHER_ADD_LOCAL_ALPHA ||
                       a_fn == GR_COMBINE_FUNCTION_SCALE_OTHER_MINUS_LOCAL ||
                       a_fn == GR_COMBINE_FUNCTION_BLEND ||
                       a_fn == GR_COMBINE_FUNCTION_SCALE_OTHER_MINUS_LOCAL_ADD_LOCAL_ALPHA);
    return rgb_other_tex || a_other_tex;
}

static void make_batch_state(glide_batch_state_t *bs) {
    memset(bs, 0, sizeof *bs);
    bs->target = (g_gs.render_buffer == GR_BUFFER_FRONTBUFFER) ? 0 : 1;
    bs->has_texture = state_uses_texture();
    if (bs->has_texture && g_gs.tex_present) {
        bs->tex_id = tex_key_of(0, g_gs.tex_addr[0]);
        aspect_scales(g_gs.tex_aspect[0], &bs->u_scale, &bs->v_scale);
        glide_tex_t *t = tex_find(bs->tex_id);
        bs->tex_has_alpha = t ? t->has_alpha : 0;
    } else {
        bs->u_scale = bs->v_scale = 1.0f / 256.0f;
    }
    bs->filter_linear = (g_gs.filter_min[0] == 1 || g_gs.filter_mag[0] == 1);
    bs->clamp_s = g_gs.clamp_s[0] ? 1 : 0;
    bs->clamp_t = g_gs.clamp_t[0] ? 1 : 0;
    bs->combine_rgb_fn = g_gs.combine_rgb_fn;
    bs->combine_rgb_fac = g_gs.combine_rgb_fac;
    bs->combine_rgb_local = g_gs.combine_rgb_local;
    bs->combine_rgb_other = g_gs.combine_rgb_other;
    bs->combine_rgb_invert = g_gs.combine_rgb_invert;
    bs->combine_a_fn = g_gs.combine_a_fn;
    bs->combine_a_fac = g_gs.combine_a_fac;
    bs->combine_a_local = g_gs.combine_a_local;
    bs->combine_a_other = g_gs.combine_a_other;
    bs->combine_a_invert = g_gs.combine_a_invert;
    bs->blend_src_rgb = g_gs.blend_src_rgb;
    bs->blend_dst_rgb = g_gs.blend_dst_rgb;
    bs->blend_src_a = g_gs.blend_src_a;
    bs->blend_dst_a = g_gs.blend_dst_a;
    int rgb_tex = combine_uses_texture(g_gs.combine_rgb_fn, g_gs.combine_rgb_fac, g_gs.combine_rgb_other);
    int a_tex = combine_uses_texture(g_gs.combine_a_fn, g_gs.combine_a_fac, g_gs.combine_a_other);
    bs->chroma_enable = bs->has_texture && (g_gs.chroma_mode == GR_CHROMAKEY_ENABLE) &&
                        (rgb_tex || (a_tex && blend_uses_alpha(bs)));
    bs->chroma_r = ((g_gs.chroma_value >> 16) & 255) / 255.0f;
    bs->chroma_g = ((g_gs.chroma_value >> 8) & 255) / 255.0f;
    bs->chroma_b = (g_gs.chroma_value & 255) / 255.0f;
    bs->const_r = ((g_gs.constant_color >> 16) & 255) / 255.0f;
    bs->const_g = ((g_gs.constant_color >> 8) & 255) / 255.0f;
    bs->const_b = (g_gs.constant_color & 255) / 255.0f;
    bs->const_a = ((g_gs.constant_color >> 24) & 255) / 255.0f;
}

static void glide_flush_batch(void) {
    if (!g_batch_ntris || !g_be_valid || !g_open) { g_batch_nverts = 0; g_batch_ntris = 0; return; }
    glide_batch_state_t bs;
    make_batch_state(&bs);
    if (bs.has_texture) {
        glide_tex_t *t = tex_find(bs.tex_id);
        if (t) tex_uploaded(t);
    }
    g_be.draw_triangles(&g_be, &bs, g_batch_verts, g_batch_ntris);
    int target = bs.target;
    g_target_synced[target] = 0;
    g_batch_nverts = 0; g_batch_ntris = 0;
}

static void batch_add_triangle(const gr_vertex_t *a, const gr_vertex_t *b, const gr_vertex_t *c) {
    if (!g_open || !g_be_valid) return;
    if (g_gs.render_buffer != GR_BUFFER_FRONTBUFFER && g_gs.render_buffer != GR_BUFFER_BACKBUFFER) return;
    if (g_batch_nverts + 3 > BATCH_MAX_VERTS) glide_flush_batch();
    encode_vertex(a, &g_batch_verts[g_batch_nverts + 0]);
    encode_vertex(b, &g_batch_verts[g_batch_nverts + 1]);
    encode_vertex(c, &g_batch_verts[g_batch_nverts + 2]);
    if (!isfinite(g_batch_verts[g_batch_nverts].x) || !isfinite(g_batch_verts[g_batch_nverts].y) ||
        !isfinite(g_batch_verts[g_batch_nverts + 1].x) || !isfinite(g_batch_verts[g_batch_nverts + 1].y) ||
        !isfinite(g_batch_verts[g_batch_nverts + 2].x) || !isfinite(g_batch_verts[g_batch_nverts + 2].y)) return;
    g_batch_nverts += 3;
    g_batch_ntris++;
}

#define NEED_FLUSH_IF_CHANGED(slot, newval) do { if ((slot) != (newval)) glide_flush_batch(); } while (0)

/* ---- LFB / frame capture -------------------------------------------------- */
static int lfb_ensure(void) {
    size_t need = (size_t)g_width * g_height * 2u;
    if (need > g_lfb_cap) {
        g_lfb = (uint8_t *)hle_alloc((uint32_t)need);
        if (!g_lfb) return 0;
        g_lfb_va = hle_va(g_lfb);
        g_lfb_cap = need;
    }
    if (need > g_present_cap) {
        uint8_t *np = (uint8_t *)realloc(g_present_px, need);
        if (!np) return 0;
        g_present_px = np;
        memset(g_present_px + g_present_cap, 0, need - g_present_cap);
        g_present_cap = need;
    }
    return g_lfb != NULL;
}

int i76_glide_get_frame(const uint8_t **px, int *w, int *h, int *pitch, int *bpp, unsigned *seq) {
    if (!g_open || !g_has_presented || !g_present_px) return 0;
    *px = g_present_px;
    if (w) *w = g_width;
    if (h) *h = g_height;
    if (pitch) *pitch = g_width * 2;
    if (bpp) *bpp = 16;
    if (seq) *seq = g_present_seq;
    return 1;
}

/* ---- trace/report helpers ------------------------------------------------- */
static int trace_on(void) {
    if (g_trace < 0) {
        const char *e = getenv("I76_GLIDE_TRACE");
        g_trace = e ? atoi(e) : 0;
    }
    return g_trace;
}
static void trace_call(int cat, const char *name, const char *fmt, ...) {
    if (!trace_on()) return;
    uint64_t n = ++g_call_count[cat];
    int lim = 8;
    if (cat == 6 || cat == 7 || cat == 8 || cat == 12) lim = 3;
    if (trace_on() >= 2) lim = 1000000;
    if (n > (uint64_t)lim && (n & 0xffffu)) return;
    char msg[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    fprintf(stderr, "[glide] %s%s\n", name, msg);
}

enum {
    C_GLIDE_INIT, C_QUERY_HW, C_QUERY_BOARDS, C_SST_SELECT, C_WIN_OPEN, C_WIN_CLOSE,
    C_TRI, C_LINE, C_POINT, C_CLEAR, C_SWAP, C_TEX_DL, C_TEX_SRC, C_TEX_TABLE,
    C_TEX_COMBINE, C_COLOR_COMBINE, C_ALPHA_COMBINE, C_BLEND, C_CHROMA_MODE,
    C_CHROMA_VAL, C_LFB_LOCK, C_LFB_UNLOCK, C_CONST_COLOR, C_TEX_ADDR, C_TEX_STATE,
    C_MISC, C_GET_STATE, C_SET_STATE
};

static int tmu_ok(uint32_t tmu) { return tmu < GLIDE_TMU_COUNT; }

static void state_defaults(void) {
    memset(&g_gs, 0, sizeof g_gs);
    g_gs.combine_rgb_fn = GR_COMBINE_FUNCTION_LOCAL;
    g_gs.combine_rgb_fac = GR_COMBINE_FACTOR_ONE;
    g_gs.combine_a_fn = GR_COMBINE_FUNCTION_LOCAL;
    g_gs.combine_a_fac = GR_COMBINE_FACTOR_ONE;
    g_gs.tex_rgb_fn = GR_COMBINE_FUNCTION_LOCAL;
    g_gs.tex_rgb_fac = GR_COMBINE_FACTOR_ONE;
    g_gs.tex_a_fn = GR_COMBINE_FUNCTION_LOCAL;
    g_gs.tex_a_fac = GR_COMBINE_FACTOR_ONE;
    g_gs.blend_src_rgb = GR_BLEND_ONE;
    g_gs.blend_dst_rgb = GR_BLEND_ZERO;
    g_gs.blend_src_a = GR_BLEND_ONE;
    g_gs.blend_dst_a = GR_BLEND_ZERO;
    g_gs.depth_func = 3;
    g_gs.depth_mask = 1;
    g_gs.render_buffer = GR_BUFFER_BACKBUFFER;
    for (int i = 0; i < GLIDE_TMU_COUNT; i++) {
        g_gs.clamp_s[i] = 0; g_gs.clamp_t[i] = 0;
        g_gs.filter_min[i] = 0; g_gs.filter_mag[i] = 0;
        g_gs.mip_mode[i] = 0; g_gs.mip_blend[i] = 0;
        g_gs.tex_aspect[i] = 3;
    }
    g_gs.constant_color = 0xffffffffu;
    g_gs.chroma_value = 0x000000ffu;
}

void i76_glide_state_reset(void) {
    glide_flush_batch();
    state_defaults();
    g_inited = 0;
    g_open = 0;
    g_width = GLIDE_W; g_height = GLIDE_H;
    memset(&g_stats, 0, sizeof g_stats);
    memset(g_call_count, 0, sizeof g_call_count);
    g_target_synced[0] = g_target_synced[1] = 0;
    g_has_presented = 0;
}

void i76_glide_stats(i76_glide_stats_t *out) { if (out) *out = g_stats; }

/* ---- Glide exports ------------------------------------------------------- */
static void grGlideInit_fn(void) {
    i76_glide_state_reset();
    g_inited = 1;
    trace_call(C_GLIDE_INIT, "grGlideInit()", "");
    RET0(0);
}

static void grGlideShutdown_fn(void) {
    trace_call(C_MISC, "grGlideShutdown()", "");
    glide_flush_batch();
    g_open = 0; g_inited = 0;
    RET0(0);
}

static void fill_hwconfig(uint32_t va) {
    if (!va) return;
    memset(hle_ptr(va), 0, 0x94);
    MEM32(va + 0x00) = 1;                /* num_sst */
    MEM32(va + 0x04) = 0;                /* GR_SSTTYPE_VOODOO */
    MEM32(va + 0x08) = 4;                /* fbRam MB */
    MEM32(va + 0x0c) = 2;                /* fbiRev */
    MEM32(va + 0x10) = GLIDE_TMU_COUNT;  /* nTexelfx */
    MEM32(va + 0x14) = 0;                /* sliDetect */
    MEM32(va + 0x18) = 1;                /* tmuRev */
    MEM32(va + 0x1c) = GLIDE_TMU_BYTES >> 20;  /* tmuRam MB */
}
static void grSstQueryHardware_fn(void) {
    uint32_t hwc = A32(0);
    fill_hwconfig(hwc);
    trace_call(C_QUERY_HW, "grSstQueryHardware", "(0x%08X)", hwc);
    RV(1, 1);
}
static void grSstQueryBoards_fn(void) {
    uint32_t hwc = A32(0);
    fill_hwconfig(hwc);
    trace_call(C_QUERY_BOARDS, "grSstQueryBoards", "(0x%08X)", hwc);
    RV(1, 1);
}
static void grSstSelect_fn(void) {
    uint32_t board = A32(0);
    trace_call(C_SST_SELECT, "grSstSelect", "(%u)", board);
    RET0(1);
}

static void grSstWinOpen_fn(void) {
    uint32_t hwnd = A32(0), res = A32(1), refresh = A32(2), cformat = A32(3);
    uint32_t origin = A32(4), ncol = A32(5), naux = A32(6);
    glide_flush_batch();
    state_defaults();
    g_open = 0;
    int rw = (int)i76_display_render_w(), rh = (int)i76_display_render_h();
    if (rw < 320 || rw > 2048 || rh < 200 || rh > 2048) { rw = GLIDE_W; rh = GLIDE_H; }
    g_width = rw; g_height = rh;
    g_has_presented = 0;
    g_target_synced[0] = g_target_synced[1] = 0;
    lfb_ensure();
    if (!g_be_valid || g_active_api != g_api_requested || g_be_w != g_width || g_be_h != g_height) {
        char err[256] = { 0 };
        if (init_backend_for(g_api_requested, err, sizeof err) != 0) {
            fprintf(stderr, "[glide] backend init failed: %s\n", err);
            RV(0, 7);
            return;
        }
        g_be_w = g_width; g_be_h = g_height;
        mark_all_textures_dirty();
        if (g_present_px) memset(g_present_px, 0, (size_t)g_width * g_height * 2);
    }
    if (g_be_valid) {
        g_be.clear(&g_be, 0, 0.0f, 0.0f, 0.0f, 1.0f);
        g_be.clear(&g_be, 1, 0.0f, 0.0f, 0.0f, 1.0f);
    }
    g_open = 1;
    trace_call(C_WIN_OPEN, "grSstWinOpen",
               "(hwnd=%08X res=%u refresh=%u cformat=%u origin=%u ncol=%u naux=%u backend=%s)",
               hwnd, res, refresh, cformat, origin, ncol, naux, g_be.name ? g_be.name : "?");
    RV(1, 7);
}
static void grSstWinClose_fn(void) {
    trace_call(C_WIN_CLOSE, "grSstWinClose", "()");
    glide_flush_batch();
    g_open = 0;
    RET0(0);
}
static void grRenderBuffer_fn(void) {
    int32_t v = (int32_t)A32(0);
    NEED_FLUSH_IF_CHANGED(g_gs.render_buffer, v);
    g_gs.render_buffer = v;
    trace_call(C_MISC, "grRenderBuffer", "(%d)", v);
    RET0(1);
}
static void grCullMode_fn(void) {
    int32_t v = (int32_t)A32(0);
    NEED_FLUSH_IF_CHANGED(g_gs.cull_mode, v);
    g_gs.cull_mode = v;
    trace_call(C_MISC, "grCullMode", "(%d)", v);
    RET0(1);
}
static void grDepthBufferMode_fn(void) {
    int32_t v = (int32_t)A32(0);
    NEED_FLUSH_IF_CHANGED(g_gs.depth_mode, v);
    g_gs.depth_mode = v;
    trace_call(C_MISC, "grDepthBufferMode", "(%d)", v);
    RET0(1);
}
static void grDepthBufferFunction_fn(void) {
    int32_t v = (int32_t)A32(0);
    NEED_FLUSH_IF_CHANGED(g_gs.depth_func, v);
    g_gs.depth_func = v;
    trace_call(C_MISC, "grDepthBufferFunction", "(%d)", v);
    RET0(1);
}
static void grDepthMask_fn(void) {
    int32_t v = (int32_t)A32(0);
    NEED_FLUSH_IF_CHANGED(g_gs.depth_mask, v);
    g_gs.depth_mask = v;
    trace_call(C_MISC, "grDepthMask", "(%d)", v);
    RET0(1);
}
static void grBufferClear_fn(void) {
    uint32_t color = A32(0), alpha = A32(1), depth = A32(2);
    trace_call(C_CLEAR, "grBufferClear", "(color=%08X alpha=%08X depth=%08X)", color, alpha, depth);
    glide_flush_batch();
    if (!g_open || !g_be_valid) { RET0(3); }
    float a = ((color >> 24) & 255) / 255.0f;
    float r = ((color >> 16) & 255) / 255.0f;
    float g = ((color >> 8) & 255) / 255.0f;
    float b = (color & 255) / 255.0f;
    if (color == 0) { a = 0.0f; r = g = b = 0.0f; }
    (void)alpha; (void)depth;
    int target = (g_gs.render_buffer == GR_BUFFER_FRONTBUFFER) ? 0 : 1;
    g_be.clear(&g_be, target, r, g, b, a);
    g_target_synced[target] = 0;
    RET0(3);
}
static void grBufferSwap_fn(void) {
    int interval = (int)A32(0);
    glide_flush_batch();
    if (g_open && g_be_valid && g_lfb && g_present_px) {
        int old_back_synced = g_target_synced[1];
        g_be.swap_targets(&g_be);
        g_target_synced[0] = old_back_synced;
        g_target_synced[1] = 0;
        if (!g_target_synced[0]) {
            g_be.read_target(&g_be, 0, (uint16_t *)g_lfb, g_width, g_height);
            g_target_synced[0] = 1;
        }
        memcpy(g_present_px, g_lfb, (size_t)g_width * g_height * 2);
        g_present_seq++;
        g_has_presented = 1;
        g_stats.frames++; g_stats.swaps++;
        if (i76_glide_swap_hook) i76_glide_swap_hook();
        extern void hle_screen_present(void);
        i76_skip_screen_pace = 1;
        hle_screen_present();
        i76_skip_screen_pace = 0;
    }
    trace_call(C_SWAP, "grBufferSwap", "(%d)", interval);
    RV(1, 1);
}
static void grGlideGetState_fn(void) {
    uint32_t va = A32(0);
    if (va) {
        memset(hle_ptr(va), 0, STATE_BLOB_SIZE);
        size_t n = sizeof g_gs < STATE_BLOB_SIZE ? sizeof g_gs : STATE_BLOB_SIZE;
        memcpy(hle_ptr(va), &g_gs, n);
    }
    trace_call(C_GET_STATE, "grGlideGetState", "(0x%08X)", va);
    RET0(1);
}
static void grGlideSetState_fn(void) {
    uint32_t va = A32(0);
    if (va) {
        glide_flush_batch();
        int old_tex_present = g_gs.tex_present;
        memset(&g_gs, 0, sizeof g_gs);
        size_t n = sizeof g_gs < STATE_BLOB_SIZE ? sizeof g_gs : STATE_BLOB_SIZE;
        memcpy(&g_gs, hle_ptr(va), n);
        (void)old_tex_present;
    }
    trace_call(C_SET_STATE, "grGlideSetState", "(0x%08X)", va);
    RET0(1);
}
static void grColorCombine_fn(void) {
    int32_t fn = A32(0), fac = A32(1), loc = A32(2), oth = A32(3), inv = A32(4);
    if (g_gs.combine_rgb_fn != fn || g_gs.combine_rgb_fac != fac || g_gs.combine_rgb_local != loc ||
        g_gs.combine_rgb_other != oth || g_gs.combine_rgb_invert != inv) glide_flush_batch();
    g_gs.combine_rgb_fn = fn; g_gs.combine_rgb_fac = fac; g_gs.combine_rgb_local = loc;
    g_gs.combine_rgb_other = oth; g_gs.combine_rgb_invert = inv;
    trace_call(C_COLOR_COMBINE, "grColorCombine", "(%d,%d,%d,%d,%d)", fn, fac, loc, oth, inv);
    RET0(5);
}
static void grAlphaCombine_fn(void) {
    int32_t fn = A32(0), fac = A32(1), loc = A32(2), oth = A32(3), inv = A32(4);
    if (g_gs.combine_a_fn != fn || g_gs.combine_a_fac != fac || g_gs.combine_a_local != loc ||
        g_gs.combine_a_other != oth || g_gs.combine_a_invert != inv) glide_flush_batch();
    g_gs.combine_a_fn = fn; g_gs.combine_a_fac = fac; g_gs.combine_a_local = loc;
    g_gs.combine_a_other = oth; g_gs.combine_a_invert = inv;
    trace_call(C_ALPHA_COMBINE, "grAlphaCombine", "(%d,%d,%d,%d,%d)", fn, fac, loc, oth, inv);
    RET0(5);
}
static void grAlphaBlendFunction_fn(void) {
    int32_t s = A32(0), d = A32(1), sa = A32(2), da = A32(3);
    if (g_gs.blend_src_rgb != s || g_gs.blend_dst_rgb != d || g_gs.blend_src_a != sa || g_gs.blend_dst_a != da)
        glide_flush_batch();
    g_gs.blend_src_rgb = s; g_gs.blend_dst_rgb = d; g_gs.blend_src_a = sa; g_gs.blend_dst_a = da;
    trace_call(C_BLEND, "grAlphaBlendFunction", "(%d,%d,%d,%d)", s, d, sa, da);
    RET0(4);
}
static void grTexCombine_fn(void) {
    uint32_t tmu = A32(0);
    int32_t fn = A32(1), fac = A32(2), afn = A32(3), afac = A32(4), rinv = A32(5), ainv = A32(6);
    if (tmu_ok(tmu)) {
        if (g_gs.tex_rgb_fn != fn || g_gs.tex_rgb_fac != fac || g_gs.tex_a_fn != afn ||
            g_gs.tex_a_fac != afac || g_gs.tex_rgb_invert != rinv || g_gs.tex_a_invert != ainv)
            glide_flush_batch();
        g_gs.tex_rgb_fn = fn; g_gs.tex_rgb_fac = fac; g_gs.tex_a_fn = afn; g_gs.tex_a_fac = afac;
        g_gs.tex_rgb_invert = rinv; g_gs.tex_a_invert = ainv;
    }
    trace_call(C_TEX_COMBINE, "grTexCombine", "(%u,%d,%d,%d,%d,%d,%d)", tmu, fn, fac, afn, afac, rinv, ainv);
    RET0(7);
}
static void grConstantColorValue_fn(void) {
    uint32_t v = A32(0);
    if (g_gs.constant_color != v) glide_flush_batch();
    g_gs.constant_color = v;
    trace_call(C_CONST_COLOR, "grConstantColorValue", "(%08X)", v);
    RET0(1);
}
static void grChromakeyMode_fn(void) {
    int32_t v = A32(0);
    if (g_gs.chroma_mode != v) glide_flush_batch();
    g_gs.chroma_mode = v;
    trace_call(C_CHROMA_MODE, "grChromakeyMode", "(%d)", v);
    RET0(1);
}
static void grChromakeyValue_fn(void) {
    uint32_t v = A32(0);
    if (g_gs.chroma_value != v) glide_flush_batch();
    g_gs.chroma_value = v;
    trace_call(C_CHROMA_VAL, "grChromakeyValue", "(%04X)", v);
    RET0(1);
}
static void grFogMode_fn(void) {
    int32_t v = A32(0);
    if (g_gs.fog_mode != v) glide_flush_batch();
    g_gs.fog_mode = v;
    trace_call(C_MISC, "grFogMode", "(%d)", v);
    RET0(1);
}
static void grFogColorValue_fn(void) {
    g_gs.fog_color = A32(0);
    trace_call(C_MISC, "grFogColorValue", "(%08X)", g_gs.fog_color);
    RET0(1);
}
static void grTexClampMode_fn(void) {
    uint32_t tmu = A32(0);
    int32_t cs = A32(1), ct = A32(2);
    if (tmu_ok(tmu)) {
        if (g_gs.clamp_s[tmu] != cs || g_gs.clamp_t[tmu] != ct) glide_flush_batch();
        g_gs.clamp_s[tmu] = cs; g_gs.clamp_t[tmu] = ct;
    }
    trace_call(C_TEX_STATE, "grTexClampMode", "(%u,%u,%u)", tmu, cs, ct);
    RET0(3);
}
static void grTexFilterMode_fn(void) {
    uint32_t tmu = A32(0);
    int32_t fmin = A32(1), fmag = A32(2);
    if (tmu_ok(tmu)) {
        if (g_gs.filter_min[tmu] != fmin || g_gs.filter_mag[tmu] != fmag) glide_flush_batch();
        g_gs.filter_min[tmu] = fmin; g_gs.filter_mag[tmu] = fmag;
    }
    trace_call(C_TEX_STATE, "grTexFilterMode", "(%u,%u,%u)", tmu, fmin, fmag);
    RET0(3);
}
static void grTexMipMapMode_fn(void) {
    uint32_t tmu = A32(0);
    if (tmu_ok(tmu)) {
        int32_t mm = A32(1), mb = A32(2);
        if (g_gs.mip_mode[tmu] != mm || g_gs.mip_blend[tmu] != mb) glide_flush_batch();
        g_gs.mip_mode[tmu] = mm; g_gs.mip_blend[tmu] = mb;
    }
    trace_call(C_TEX_STATE, "grTexMipMapMode", "(%u,%u,%u)", tmu, A32(1), A32(2));
    RET0(3);
}
static void grTexMinAddress_fn(void) {
    uint32_t tmu = A32(0);
    trace_call(C_TEX_ADDR, "grTexMinAddress", "(%u)", tmu);
    RV(0, 1);
}
static void grTexMaxAddress_fn(void) {
    uint32_t tmu = A32(0);
    trace_call(C_TEX_ADDR, "grTexMaxAddress", "(%u)", tmu);
    RV(GLIDE_TMU_BYTES - 8u, 1);
}
static uint32_t calc_tex_mem(uint32_t small_lod, uint32_t large_lod, uint32_t aspect, uint32_t format) {
    uint32_t bpp = (format == GR_TEXFMT_RGB_565 || format == GR_TEXFMT_ARGB_1555 ||
                    format == GR_TEXFMT_ARGB_4444 || format == 0x8 || format == 0x9) ? 2u : 1u;
    if (small_lod > 8) small_lod = 8;
    if (large_lod > 8) large_lod = 8;
    uint32_t lo = large_lod < small_lod ? large_lod : small_lod;
    uint32_t hi = large_lod < small_lod ? small_lod : large_lod;
    uint32_t total = 0;
    for (uint32_t lod = lo; lod <= hi; lod++) {
        int w, h;
        lod_dims((int)aspect, (int)lod, &w, &h);
        total += (uint32_t)w * (uint32_t)h * bpp;
    }
    return total;
}
static void grTexCalcMemRequired_fn(void) {
    uint32_t small = A32(0), large = A32(1), aspect = A32(2), format = A32(3);
    uint32_t n = calc_tex_mem(small, large, aspect, format);
    trace_call(C_TEX_ADDR, "grTexCalcMemRequired", "(%u,%u,%u,%u)=%u", small, large, aspect, format, n);
    RV(n, 4);
}
static void grTexDownloadTable_fn(void) {
    uint32_t tmu = A32(0), type = A32(1), data = A32(2);
    g_stats.tex_tables++;
    trace_call(C_TEX_TABLE, "grTexDownloadTable", "(tmu=%u type=%u data=%08X)", tmu, type, data);
    RET0(3);
}

static void convert_tex_rgba(const uint16_t *src, int format, int n, uint8_t *dst, int *has_alpha) {
    int halpha = 0;
    if (format == GR_TEXFMT_RGB_565) {
        for (int i = 0; i < n; i++) {
            uint16_t v = src[i];
            uint32_t r5 = (v >> 11) & 31, g6 = (v >> 5) & 63, b5 = v & 31;
            dst[i * 4 + 0] = (uint8_t)((r5 << 3) | (r5 >> 2));
            dst[i * 4 + 1] = (uint8_t)((g6 << 2) | (g6 >> 4));
            dst[i * 4 + 2] = (uint8_t)((b5 << 3) | (b5 >> 2));
            dst[i * 4 + 3] = 255;
        }
    } else if (format == GR_TEXFMT_ARGB_4444) {
        halpha = 1;
        for (int i = 0; i < n; i++) {
            uint16_t v = src[i];
            uint32_t a = (v >> 12) & 15, r = (v >> 8) & 15, g = (v >> 4) & 15, b = v & 15;
            dst[i * 4 + 0] = (uint8_t)(r * 17);
            dst[i * 4 + 1] = (uint8_t)(g * 17);
            dst[i * 4 + 2] = (uint8_t)(b * 17);
            dst[i * 4 + 3] = (uint8_t)(a * 17);
        }
    } else {                            /* ARGB_1555 and default */
        halpha = 1;
        for (int i = 0; i < n; i++) {
            uint16_t v = src[i];
            uint32_t a = (v >> 15) & 1, r = (v >> 10) & 31, g = (v >> 5) & 31, b = v & 31;
            dst[i * 4 + 0] = (uint8_t)((r << 3) | (r >> 2));
            dst[i * 4 + 1] = (uint8_t)((g << 3) | (g >> 2));
            dst[i * 4 + 2] = (uint8_t)((b << 3) | (b >> 2));
            dst[i * 4 + 3] = a ? 255 : 0;
        }
    }
    *has_alpha = halpha;
}

/* Replace the shipped flat 64x128 teardrop light texture with a soft, high
 * resolution, long-throw headlight pool: two hot lobes at the car that merge
 * into a broad warm beam fading smoothly to black at the far tip and edges.
 * Texture coordinates follow the stock mesh outline (v=0 at the car, v=1 at
 * the far tip); RGB carries the falloff since ARGB_1555 alpha is 1-bit. */
static void make_headlight_texture(int W, int H, uint8_t *dst) {
    for (int y = 0; y < H; y++) {
        double v = (double)y / (double)(H - 1);
        double left, right;
        if (v < 0.005) {
            double t = v / 0.005;
            left = 0.501 + (0.450 - 0.501) * t;
            right = 0.501 + (0.551 - 0.501) * t;
        } else if (v < 0.851) {
            double t = (v - 0.005) / (0.851 - 0.005);
            left = 0.450 + (0.000 - 0.450) * t;
            right = 0.551 + (1.000 - 0.551) * t;
        } else if (v < 0.960) {
            double t = (v - 0.851) / (0.960 - 0.851);
            left = 0.000 + (0.211 - 0.000) * t;
            right = 1.000 + (0.790 - 1.000) * t;
        } else {
            double t = (v - 0.960) / (1.0 - 0.960);
            left = 0.211 + (0.501 - 0.211) * t;
            right = 0.790 + (0.501 - 0.790) * t;
        }
        double mid = 0.5 * (left + right);
        double hw = 0.5 * (right - left);
        if (hw < 1e-5) hw = 1e-5;
        double longi = pow(fmax(0.0, 1.0 - v), 0.72);
        longi *= 0.25 + 0.75 * fmin(1.0, v / 0.025);      /* soft near edge */
        longi *= 0.55 + 0.45 * fmin(1.0, (1.0 - v) / 0.035); /* clean far tip */
        for (int x = 0; x < W; x++) {
            double u = (double)x / (double)(W - 1);
            double s = (u - mid) / hw;                     /* -1..1 across beam */
            double as = fabs(s);
            double edge = 0.0;
            if (as < 1.0) {
                double e = 1.0 - as;
                edge = e * e * (3.0 - 2.0 * e);
                edge = sqrt(edge * edge * edge);            /* edge^1.5 */
            }
            double merge = fmin(1.0, v / 0.7);
            double sep = 0.22 + 0.16 * merge;
            double wid = 0.12 + 0.14 * v;
            double dl = (s - sep) / wid, dr = (s + sep) / wid;
            double lobes = exp(-dl * dl * 0.5) + exp(-dr * dr * 0.5);
            double fill = 0.28 + 0.16 * v + 0.62 * fmin(1.25, lobes);
            double inten = longi * edge * fill * 0.82;
            if (inten < 0) inten = 0;
            if (inten > 1) inten = 1;
            uint8_t *p = dst + ((size_t)y * (size_t)W + (size_t)x) * 4;
            p[0] = (uint8_t)(255.0 * inten + 0.5);
            p[1] = (uint8_t)(242.0 * inten + 0.5);
            p[2] = (uint8_t)(214.0 * inten + 0.5);
            p[3] = 255;
        }
    }
}

static void grTexDownloadMipMap_fn(void) {
    uint32_t tmu = A32(0), addr = A32(1), evenodd = A32(2), info_va = A32(3);
    g_stats.tex_uploads++;
    /* Finish any pending triangles before the cache slot at this address is
     * reused, so in-flight geometry cannot sample the replacement texture. */
    glide_flush_batch();
    const gr_texinfo_t *ti = (const gr_texinfo_t *)hle_ptr(info_va);
    trace_call(C_TEX_DL, "grTexDownloadMipMap", "(tmu=%u addr=%06X eo=%u small=%d large=%d aspect=%d fmt=%d data=%08X)",
               tmu, addr, evenodd, ti ? ti->smallLod : -1, ti ? ti->largeLod : -1,
               ti ? ti->aspectRatio : -1, ti ? ti->format : -1, ti ? ti->data : 0u);
    if (!ti || !tmu_ok(tmu) || !ti->data) { RET0(4); }
    int w, h;
    lod_dims(ti->aspectRatio, ti->largeLod, &w, &h);
    uint32_t key = tex_key_of(tmu, addr);
    int slot = tex_slot(key);
    if (slot < 0) { RET0(4); }
    glide_tex_t *t = &g_tex[slot];
    if (!t->used) { memset(t, 0, sizeof *t); t->used = 1; t->key = key; t->generation = 0; t->uploaded_gen = -1; g_ntex++; }
    t->addr = addr; t->w = w; t->h = h; t->aspect = ti->aspectRatio; t->format = ti->format;
    size_t nbytes = (size_t)w * h * 4;
    uint8_t *nr = (uint8_t *)realloc(t->rgba, nbytes);
    if (!nr) { t->used = 0; RET0(4); }
    t->rgba = nr;
    const void *data = hle_ptr(ti->data);
    int ha = 0;
    if (ti->format == GR_TEXFMT_P_8 || ti->format == GR_TEXFMT_INTENSITY_8) {
        const uint8_t *src8 = (const uint8_t *)data;
        for (int i = 0; i < w * h; i++) {
            uint8_t v = src8[i];
            t->rgba[i * 4 + 0] = v; t->rgba[i * 4 + 1] = v; t->rgba[i * 4 + 2] = v; t->rgba[i * 4 + 3] = 255;
        }
        ha = 0;
    } else {
        convert_tex_rgba((const uint16_t *)data, ti->format, w * h, t->rgba, &ha);
    }
    if (ti->format == GR_TEXFMT_ARGB_1555 && w == 64 && h == 128) {
        const uint8_t *c = t->rgba;
        const uint8_t *ctr = t->rgba + ((size_t)(h / 2) * (size_t)w + (size_t)(w / 2)) * 4;
        const uint8_t *bot = t->rgba + ((size_t)(h - 1) * (size_t)w + (size_t)(w / 2)) * 4;
        int is_light = c[0] < 8 && c[1] < 8 && c[2] < 8 && c[3] == 255 &&
                       ctr[0] >= 185 && ctr[0] <= 193 && ctr[1] >= 210 && ctr[1] <= 218 &&
                       ctr[2] >= 235 && ctr[2] <= 243 && ctr[3] == 255 &&
                       bot[0] >= 235 && bot[1] >= 218 && bot[1] <= 226 &&
                       bot[2] >= 177 && bot[2] <= 185 && bot[3] == 255;
        if (is_light) {
            int nw = 256, nh = 512;
            uint8_t *nr = (uint8_t *)realloc(t->rgba, (size_t)nw * (size_t)nh * 4);
            if (nr) {
                t->rgba = nr;
                make_headlight_texture(nw, nh, nr);
                t->w = nw; t->h = nh; t->has_alpha = 0;
                ha = 0;
                g_light_tex_key = key;
            }
        } else if (key == g_light_tex_key) {
            g_light_tex_key = 0;
        }
    } else if (key == g_light_tex_key) {
        g_light_tex_key = 0;
    }
    t->has_alpha = ha;
    t->generation++;
    t->uploaded_gen = -1;
    RET0(4);
}

static void grTexSource_fn(void) {
    uint32_t tmu = A32(0), addr = A32(1), evenodd = A32(2), info_va = A32(3);
    g_stats.tex_sources++;
    const gr_texinfo_t *ti = (const gr_texinfo_t *)hle_ptr(info_va);
    if (tmu_ok(tmu)) {
        uint32_t naddr = addr;
        int naspect = ti ? ti->aspectRatio : 3;
        if (g_gs.tex_addr[tmu] != naddr || g_gs.tex_aspect[tmu] != naspect || !g_gs.tex_present)
            glide_flush_batch();
        g_gs.tex_addr[tmu] = naddr;
        g_gs.tex_start[tmu] = evenodd;
        g_gs.tex_aspect[tmu] = naspect;
        g_gs.tex_present = 1;
    }
    trace_call(C_TEX_SRC, "grTexSource", "(tmu=%u addr=%06X eo=%u small=%d large=%d aspect=%d fmt=%d)",
               tmu, addr, evenodd, ti ? ti->smallLod : -1, ti ? ti->largeLod : -1,
               ti ? ti->aspectRatio : -1, ti ? ti->format : -1);
    RET0(4);
}

static void grLfbLock_fn(void) {
    uint32_t locktype = A32(0), buffer = A32(1), write_mode = A32(2);
    uint32_t origin = A32(3), pipeline = A32(4), info_va = A32(5);
    g_stats.lfb_locks++;
    lfb_ensure();
    trace_call(C_LFB_LOCK, "grLfbLock", "(type=%u buf=%u wm=%u origin=%u pipeline=%u info=%08X)",
               locktype, buffer, write_mode, origin, pipeline, info_va);
    glide_flush_batch();
    int target = (buffer == GR_BUFFER_FRONTBUFFER) ? 0 : 1;
    if (g_open && g_be_valid && g_lfb) {
        if (!g_target_synced[target]) {
            g_be.read_target(&g_be, target, (uint16_t *)g_lfb, g_width, g_height);
            g_target_synced[target] = 1;
        }
    }
    if (info_va && g_lfb) {
        memset(hle_ptr(info_va), 0, GLIDE_LFB_INFO_SIZE);
        MEM32(info_va + 0) = GLIDE_LFB_INFO_SIZE;
        MEM32(info_va + 4) = g_lfb_va;
        MEM32(info_va + 8) = (uint32_t)g_width * 2u;
        MEM32(info_va + 12) = GR_LFBWRITEMODE_565;
        MEM32(info_va + 16) = GR_ORIGIN_UPPER_LEFT;
        (void)locktype; (void)write_mode; (void)origin; (void)pipeline;
        RV(1, 6);
    }
    RV(0, 6);
}
static void grLfbUnlock_fn(void) {
    uint32_t locktype = A32(0), buffer = A32(1);
    trace_call(C_LFB_UNLOCK, "grLfbUnlock", "(type=%u buf=%u)", locktype, buffer);
    (void)locktype;
    int target = (buffer == GR_BUFFER_FRONTBUFFER) ? 0 : 1;
    if (g_open && g_be_valid && g_lfb) {
        g_be.upload_target(&g_be, target, (const uint16_t *)g_lfb, g_width, g_height);
        g_target_synced[target] = 1;
    }
    RV(1, 2);
}

static void grDrawTriangle_fn(void) {
    uint32_t a = A32(0), b = A32(1), c = A32(2);
    g_stats.tris++;
    if (trace_on() >= 2 || !(g_stats.tris & 0xffffu)) {
        const gr_vertex_t *va = (const gr_vertex_t *)hle_ptr(a);
        trace_call(C_TRI, "grDrawTriangle", "(%08X,%08X,%08X) v=(%.1f,%.1f,%.1f,a=%.0f,oow=%.4f)",
                   a, b, c, va ? va->x : 0.f, va ? va->y : 0.f, va ? va->z : 0.f,
                   va ? va->a : 0.f, va ? va->oow : 0.f);
    } else {
        g_call_count[C_TRI]++;
    }
    const gr_vertex_t *va = (const gr_vertex_t *)hle_ptr(a);
    const gr_vertex_t *vb = (const gr_vertex_t *)hle_ptr(b);
    const gr_vertex_t *vc = (const gr_vertex_t *)hle_ptr(c);
    if (va && vb && vc) batch_add_triangle(va, vb, vc);
    RET0(3);
}
static void grDrawLine_fn(void) {
    uint32_t a = A32(0), b = A32(1);
    g_stats.lines++;
    trace_call(C_LINE, "grDrawLine", "(%08X,%08X)", a, b);
    const gr_vertex_t *va = (const gr_vertex_t *)hle_ptr(a);
    const gr_vertex_t *vb = (const gr_vertex_t *)hle_ptr(b);
    if (va && vb) {
        static gr_vertex_t q[4];
        float dx = vb->x - va->x, dy = vb->y - va->y;
        float len = sqrtf(dx * dx + dy * dy);
        float nx = len > 1e-6f ? -dy / len * 0.5f : 0.5f;
        float ny = len > 1e-6f ? dx / len * 0.5f : 0.0f;
        q[0] = *va; q[1] = *va; q[2] = *vb; q[3] = *vb;
        q[0].x += nx; q[0].y += ny; q[1].x -= nx; q[1].y -= ny;
        q[2].x -= nx; q[2].y -= ny; q[3].x += nx; q[3].y += ny;
        batch_add_triangle(&q[0], &q[1], &q[2]);
        batch_add_triangle(&q[0], &q[2], &q[3]);
    }
    RET0(2);
}
static void grDrawPoint_fn(void) {
    uint32_t a = A32(0);
    g_stats.points++;
    trace_call(C_POINT, "grDrawPoint", "(%08X)", a);
    const gr_vertex_t *va = (const gr_vertex_t *)hle_ptr(a);
    if (va) {
        static gr_vertex_t q[4];
        q[0] = q[1] = q[2] = q[3] = *va;
        q[0].x -= 0.5f; q[0].y -= 0.5f;
        q[1].x += 0.5f; q[1].y -= 0.5f;
        q[2].x += 0.5f; q[2].y += 0.5f;
        q[3].x -= 0.5f; q[3].y += 0.5f;
        batch_add_triangle(&q[0], &q[1], &q[2]);
        batch_add_triangle(&q[0], &q[2], &q[3]);
    }
    RET0(1);
}

void i76_glide_report(void) {
    if (!trace_on() && !getenv("I76_GLIDE_STATS")) return;
    fprintf(stderr, "[glide] stats: frames=%llu swaps=%llu lfb_locks=%llu tris=%llu lines=%llu points=%llu tex_uploads=%llu tex_sources=%llu tex_tables=%llu backend=%s%s\n",
            (unsigned long long)g_stats.frames, (unsigned long long)g_stats.swaps,
            (unsigned long long)g_stats.lfb_locks, (unsigned long long)g_stats.tris,
            (unsigned long long)g_stats.lines, (unsigned long long)g_stats.points,
            (unsigned long long)g_stats.tex_uploads, (unsigned long long)g_stats.tex_sources,
            (unsigned long long)g_stats.tex_tables, g_be.name ? g_be.name : "none",
            g_be_fallback ? " (fallback)" : "");
}

const win32hle_shim i76_glide_shims[] = {
    { "_grBufferSwap@4",             grBufferSwap_fn },
    { "_grGlideGetState@4",          grGlideGetState_fn },
    { "_grGlideSetState@4",          grGlideSetState_fn },
    { "_grTexCalcMemRequired@16",    grTexCalcMemRequired_fn },
    { "_grLfbUnlock@8",              grLfbUnlock_fn },
    { "_grLfbLock@24",               grLfbLock_fn },
    { "_grDrawPoint@4",              grDrawPoint_fn },
    { "_grTexMaxAddress@4",          grTexMaxAddress_fn },
    { "_grDrawTriangle@12",          grDrawTriangle_fn },
    { "_grConstantColorValue@4",     grConstantColorValue_fn },
    { "_grDrawLine@8",               grDrawLine_fn },
    { "_grColorCombine@20",          grColorCombine_fn },
    { "_grGlideInit@0",              grGlideInit_fn },
    { "_grSstWinClose@0",            grSstWinClose_fn },
    { "_grGlideShutdown@0",          grGlideShutdown_fn },
    { "_grSstWinOpen@28",            grSstWinOpen_fn },
    { "_grSstQueryHardware@4",       grSstQueryHardware_fn },
    { "_grSstSelect@4",              grSstSelect_fn },
    { "_grTexFilterMode@12",         grTexFilterMode_fn },
    { "_grRenderBuffer@4",           grRenderBuffer_fn },
    { "_grCullMode@4",               grCullMode_fn },
    { "_grDepthBufferMode@4",        grDepthBufferMode_fn },
    { "_grTexMipMapMode@12",         grTexMipMapMode_fn },
    { "_grTexClampMode@12",          grTexClampMode_fn },
    { "_grBufferClear@12",           grBufferClear_fn },
    { "_grDepthBufferFunction@4",    grDepthBufferFunction_fn },
    { "_grDepthMask@4",              grDepthMask_fn },
    { "_grAlphaCombine@20",          grAlphaCombine_fn },
    { "_grFogMode@4",                grFogMode_fn },
    { "_grFogColorValue@4",          grFogColorValue_fn },
    { "_grTexMinAddress@4",          grTexMinAddress_fn },
    { "_grAlphaBlendFunction@16",    grAlphaBlendFunction_fn },
    { "_grSstQueryBoards@4",         grSstQueryBoards_fn },
    { "_grChromakeyValue@4",         grChromakeyValue_fn },
    { "_grTexDownloadTable@12",      grTexDownloadTable_fn },
    { "_grChromakeyMode@4",          grChromakeyMode_fn },
    { "_grTexDownloadMipMap@16",     grTexDownloadMipMap_fn },
    { "_grTexSource@16",             grTexSource_fn },
    { "_grTexCombine@28",            grTexCombine_fn },
    { NULL, NULL }
};
