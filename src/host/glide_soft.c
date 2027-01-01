/* glide_soft.c - CPU software fallback backend for the Glide shim.
 *
 * Rasterises the small Glide subset ZGLIDE emits (textured/coloured triangles,
 * bilinear or point sampling, chroma/alpha discard, Glide combine states and
 * the two alpha-blend modes used by I76) into RGBA8 targets sized to the
 * selected render mode.
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "glide_backend.h"

typedef struct {
    uint32_t id;
    int w, h, has_alpha, used;
    uint8_t *rgba;
} stex_t;

#define SOFT_TEX_HASH 32768
typedef struct {
    int w, h;
    uint8_t *target[2];
    stex_t *tex;
    int ntex, captex;
    int texmap[SOFT_TEX_HASH];      /* index+1, open addressed */
} soft_priv_t;

static uint32_t tex_hash(uint32_t id) {
    id ^= id >> 16; id *= 0x7feb352du; id ^= id >> 15; id *= 0x846ca68bu; id ^= id >> 16;
    return id & (SOFT_TEX_HASH - 1);
}
static int soft_tex_find(soft_priv_t *p, uint32_t id) {
    uint32_t h = tex_hash(id);
    for (int i = 0; i < SOFT_TEX_HASH; i++) {
        int v = p->texmap[(h + (uint32_t)i) & (SOFT_TEX_HASH - 1)];
        if (!v) return -1;
        if (p->tex[v - 1].id == id && p->tex[v - 1].used) return v - 1;
    }
    return -1;
}
static int soft_tex_slot(soft_priv_t *p, uint32_t id) {
    uint32_t h = tex_hash(id);
    for (int i = 0; i < SOFT_TEX_HASH; i++) {
        int slot = (int)((h + (uint32_t)i) & (SOFT_TEX_HASH - 1));
        int v = p->texmap[slot];
        if (!v || !p->tex[v - 1].used || p->tex[v - 1].id == id) return slot;
    }
    return -1;
}

static int soft_init(glide_backend_t *b, int w, int h, char *err, size_t errlen) {
    soft_priv_t *p = (soft_priv_t *)calloc(1, sizeof *p);
    if (!p) { if (err) snprintf(err, errlen, "software: out of memory"); return -1; }
    p->w = w; p->h = h;
    for (int i = 0; i < 2; i++) {
        p->target[i] = (uint8_t *)calloc((size_t)w * h * 4, 1);
        if (!p->target[i]) {
            if (err) snprintf(err, errlen, "software: out of memory");
            for (int j = 0; j < i; j++) free(p->target[j]);
            free(p);
            return -1;
        }
    }
    b->name = "software";
    b->priv = p;
    return 0;
}
static void soft_shutdown(glide_backend_t *b) {
    soft_priv_t *p = (soft_priv_t *)b->priv;
    if (!p) return;
    for (int i = 0; i < 2; i++) free(p->target[i]);
    for (int i = 0; i < p->ntex; i++) if (p->tex[i].used) free(p->tex[i].rgba);
    free(p->tex);
    free(p);
    b->priv = NULL;
}

static int soft_upload_texture(glide_backend_t *b, uint32_t id, int w, int h, int has_alpha,
                               const uint8_t *rgba) {
    soft_priv_t *p = (soft_priv_t *)b->priv;
    int idx = soft_tex_find(p, id), slot = -1;
    if (idx < 0) {
        slot = soft_tex_slot(p, id);
        if (slot < 0) return 0;
        if (p->ntex >= p->captex) {
            int nc = p->captex ? p->captex * 2 : 64;
            stex_t *nt = (stex_t *)realloc(p->tex, (size_t)nc * sizeof *nt);
            if (!nt) return 0;
            p->tex = nt; p->captex = nc;
        }
        idx = p->ntex++;
        memset(&p->tex[idx], 0, sizeof p->tex[idx]);
        p->tex[idx].id = id;
        p->texmap[slot] = idx + 1;
    }
    stex_t *t = &p->tex[idx];
    if (!t->used || t->w != w || t->h != h) {
        free(t->rgba);
        t->rgba = (uint8_t *)malloc((size_t)w * h * 4);
        if (!t->rgba) { t->used = 0; return 0; }
        t->w = w; t->h = h;
    }
    memcpy(t->rgba, rgba, (size_t)w * h * 4);
    t->has_alpha = has_alpha;
    t->used = 1;
    return 1;
}

static void soft_clear(glide_backend_t *b, int target, float cr, float cg, float cb, float ca) {
    soft_priv_t *p = (soft_priv_t *)b->priv;
    if (target < 0 || target > 1) return;
    uint8_t r = (uint8_t)(cr <= 0 ? 0 : cr >= 1 ? 255 : cr * 255.0f + 0.5f);
    uint8_t g = (uint8_t)(cg <= 0 ? 0 : cg >= 1 ? 255 : cg * 255.0f + 0.5f);
    uint8_t bl = (uint8_t)(cb <= 0 ? 0 : cb >= 1 ? 255 : cb * 255.0f + 0.5f);
    uint8_t a = (uint8_t)(ca <= 0 ? 0 : ca >= 1 ? 255 : ca * 255.0f + 0.5f);
    uint32_t px = (uint32_t)r | ((uint32_t)g << 8) | ((uint32_t)bl << 16) | ((uint32_t)a << 24);
    uint32_t *dst = (uint32_t *)p->target[target];
    size_t n = (size_t)p->w * p->h;
    for (size_t i = 0; i < n; i++) dst[i] = px;
}

static int soft_read_target(glide_backend_t *b, int target, uint16_t *dst, int w, int h) {
    soft_priv_t *p = (soft_priv_t *)b->priv;
    if (target < 0 || target > 1) return 0;
    const uint8_t *src = p->target[target];
    for (int y = 0; y < h; y++) {
        const uint8_t *s = src + (size_t)y * p->w * 4;
        uint16_t *d = dst + (size_t)y * w;
        for (int x = 0; x < w; x++) d[x] = glide_rgb888_to_565(s[x * 4], s[x * 4 + 1], s[x * 4 + 2]);
    }
    return 1;
}
static int soft_upload_target(glide_backend_t *b, int target, const uint16_t *src, int w, int h) {
    soft_priv_t *p = (soft_priv_t *)b->priv;
    if (target < 0 || target > 1) return 0;
    uint8_t *dst = p->target[target];
    for (int y = 0; y < h; y++) {
        const uint16_t *s = src + (size_t)y * w;
        uint8_t *d = dst + (size_t)y * p->w * 4;
        for (int x = 0; x < w; x++) {
            uint8_t r, g, bl;
            glide_565_to_888(s[x], &r, &g, &bl);
            d[x * 4] = r; d[x * 4 + 1] = g; d[x * 4 + 2] = bl; d[x * 4 + 3] = 255;
        }
    }
    return 1;
}
static void soft_swap(glide_backend_t *b) {
    soft_priv_t *p = (soft_priv_t *)b->priv;
    uint8_t *t = p->target[0]; p->target[0] = p->target[1]; p->target[1] = t;
}

/* ---- combine helpers (mirror the GLSL/HLSL shaders) ---------------------- */
static inline float cfac_rgb(int fac, float lr, float lg, float lb, float la,
                             float or_, float og, float ob, float oa, float ta) {
    switch (fac) {
    case 0: return 0.0f;
    case 1: return 1.0f; /* handled per-channel below for LOCAL */
    case 2: return oa;
    case 3: return la;
    case 4: return ta;
    case 5: return 0.0f; /* lod fraction */
    case 8: return 1.0f;
    case 9: return 1.0f;
    case 0x0a: return 1.0f - oa;
    case 0x0b: return 1.0f - la;
    case 0x0c: return 1.0f - ta;
    case 0x0d: return 1.0f;
    default: return 0.0f;
    }
    (void)lr; (void)lg; (void)lb; (void)or_; (void)og; (void)ob;
}

static inline float combine_chan(int fn, int fac, float local, float local_a,
                                 float other, float other_a, float tex_a,
                                 float factor_component, int invert) {
    float f = (fac == 1) ? factor_component : (fac == 9) ? (1.0f - local)
            : cfac_rgb(fac, 0, 0, 0, local_a, 0, 0, 0, other_a, tex_a);
    float r = 0.0f;
    switch (fn) {
    case 0: r = 0.0f; break;
    case 1: r = local; break;
    case 2: r = local_a; break;
    case 3: r = f * other; break;
    case 4: r = f * other + local; break;
    case 5: r = f * other + local_a; break;
    case 6: r = f * (other - local); break;
    case 7: r = f * (other - local) + local; break;
    case 8: r = f * (other - local) + local_a; break;
    case 9: r = f * (-local) + local; break;
    case 0x10: r = f * (-local) + local_a; break;
    default: r = other; break;
    }
    if (invert) r = 1.0f - r;
    if (r < 0.0f) r = 0.0f; else if (r > 1.0f) r = 1.0f;
    return r;
}

static inline float blend_factor(int factor, float src, float dst, int is_src) {
    switch (factor) {
    case 0: return 0.0f;
    case 1: return src;              /* GL_SRC_ALPHA */
    case 2: return is_src ? dst : src; /* DST_COLOR / SRC_COLOR */
    case 3: return dst;              /* DST_ALPHA */
    case 4: return 1.0f;
    case 5: return 1.0f - src;
    case 6: return is_src ? (1.0f - dst) : (1.0f - src);
    case 7: return 1.0f - dst;
    case 0x0f: return src < 1.0f - dst ? src : 1.0f - dst; /* saturate */
    default: return 0.0f;
    }
}

static inline void sample_tex(const stex_t *t, float u, float v, int linear, int clamp_s, int clamp_t,
                              float *r, float *g, float *b, float *a) {
    if (!t || !t->rgba) { *r = *g = *b = *a = 1.0f; return; }
    if (clamp_s) { if (u < 0) u = 0; else if (u > 1) u = 1; }
    else { u = u - floorf(u); }
    if (clamp_t) { if (v < 0) v = 0; else if (v > 1) v = 1; }
    else { v = v - floorf(v); }
    int w = t->w, h = t->h;
    float x = u * (float)w - (linear ? 0.5f : 0.0f);
    float y = v * (float)h - (linear ? 0.5f : 0.0f);
    if (!linear) {
        int ix = (int)floorf(u * (float)w);
        int iy = (int)floorf(v * (float)h);
        if (clamp_s) { if (ix < 0) ix = 0; else if (ix >= w) ix = w - 1; }
        else ix = ((ix % w) + w) % w;
        if (clamp_t) { if (iy < 0) iy = 0; else if (iy >= h) iy = h - 1; }
        else iy = ((iy % h) + h) % h;
        const uint8_t *p = t->rgba + ((size_t)iy * w + ix) * 4;
        *r = p[0] * (1.0f / 255.0f); *g = p[1] * (1.0f / 255.0f);
        *b = p[2] * (1.0f / 255.0f); *a = p[3] * (1.0f / 255.0f);
        return;
    }
    float fx = floorf(x), fy = floorf(y);
    float tx = x - fx, ty = y - fy;
    int x0 = (int)fx, y0 = (int)fy, x1 = x0 + 1, y1 = y0 + 1;
    if (clamp_s) {
        if (x0 < 0) x0 = 0; else if (x0 >= w) x0 = w - 1;
        if (x1 < 0) x1 = 0; else if (x1 >= w) x1 = w - 1;
    } else {
        x0 = ((x0 % w) + w) % w; x1 = ((x1 % w) + w) % w;
    }
    if (clamp_t) {
        if (y0 < 0) y0 = 0; else if (y0 >= h) y0 = h - 1;
        if (y1 < 0) y1 = 0; else if (y1 >= h) y1 = h - 1;
    } else {
        y0 = ((y0 % h) + h) % h; y1 = ((y1 % h) + h) % h;
    }
    const uint8_t *p00 = t->rgba + ((size_t)y0 * w + x0) * 4;
    const uint8_t *p10 = t->rgba + ((size_t)y0 * w + x1) * 4;
    const uint8_t *p01 = t->rgba + ((size_t)y1 * w + x0) * 4;
    const uint8_t *p11 = t->rgba + ((size_t)y1 * w + x1) * 4;
    float w00 = (1 - tx) * (1 - ty), w10 = tx * (1 - ty), w01 = (1 - tx) * ty, w11 = tx * ty;
    *r = (p00[0] * w00 + p10[0] * w10 + p01[0] * w01 + p11[0] * w11) * (1.0f / 255.0f);
    *g = (p00[1] * w00 + p10[1] * w10 + p01[1] * w01 + p11[1] * w11) * (1.0f / 255.0f);
    *b = (p00[2] * w00 + p10[2] * w10 + p01[2] * w01 + p11[2] * w11) * (1.0f / 255.0f);
    *a = (p00[3] * w00 + p10[3] * w10 + p01[3] * w01 + p11[3] * w11) * (1.0f / 255.0f);
}

static void soft_draw_triangles(glide_backend_t *b, const glide_batch_state_t *st,
                                const glide_vertex_t *v, int ntris) {
    soft_priv_t *p = (soft_priv_t *)b->priv;
    int target = st->target == 0 ? 0 : 1;
    uint8_t *dst = p->target[target];
    const int W = p->w, H = p->h;
    const stex_t *tex = st->has_texture ? (soft_tex_find(p, st->tex_id) >= 0 ? &p->tex[soft_tex_find(p, st->tex_id)] : NULL) : NULL;

    for (int ti = 0; ti < ntris; ti++) {
        const glide_vertex_t *a = &v[ti * 3 + 0], *bb = &v[ti * 3 + 1], *c = &v[ti * 3 + 2];
        float area = (bb->x - a->x) * (c->y - a->y) - (bb->y - a->y) * (c->x - a->x);
        if (!isfinite(area) || fabsf(area) < 1e-9f) continue;
        const glide_vertex_t *t0 = a, *t1 = bb, *t2 = c;
        if (area < 0) { const glide_vertex_t *sw = t1; t1 = t2; t2 = sw; area = -area; }
        float minxf = t0->x < t1->x ? t0->x : t1->x;
        if (t2->x < minxf) minxf = t2->x;
        float maxxf = t0->x > t1->x ? t0->x : t1->x;
        if (t2->x > maxxf) maxxf = t2->x;
        float minyf = t0->y < t1->y ? t0->y : t1->y;
        if (t2->y < minyf) minyf = t2->y;
        float maxyf = t0->y > t1->y ? t0->y : t1->y;
        if (t2->y > maxyf) maxyf = t2->y;
        int x0 = (int)floorf(minxf), x1 = (int)ceilf(maxxf);
        int y0 = (int)floorf(minyf), y1 = (int)ceilf(maxyf);
        if (x0 < 0) x0 = 0;
        if (y0 < 0) y0 = 0;
        if (x1 > W) x1 = W;
        if (y1 > H) y1 = H;
        if (x0 >= x1 || y0 >= y1) continue;
        float inv_area = 1.0f / area;
        /* edge setup: e0 opposite t0 (t1->t2), e1 opposite t1 (t2->t0), e2 opposite t2 (t0->t1) */
        float dx0 = t2->x - t1->x, dy0 = t2->y - t1->y;
        float dx1 = t0->x - t2->x, dy1 = t0->y - t2->y;
        float dx2 = t1->x - t0->x, dy2 = t1->y - t0->y;

        float r0 = t0->r, g0 = t0->g, b0 = t0->b, a0 = t0->a;
        float r1 = t1->r, g1 = t1->g, b1 = t1->b, a1 = t1->a;
        float r2 = t2->r, g2 = t2->g, b2 = t2->b, a2 = t2->a;
        float s0 = t0->sow, tq0 = t0->tow, o0 = t0->oow;
        float s1 = t1->sow, tq1 = t1->tow, o1 = t1->oow;
        float s2 = t2->sow, tq2 = t2->tow, o2 = t2->oow;

        for (int y = y0; y < y1; y++) {
            float py = y + 0.5f;
            for (int x = x0; x < x1; x++) {
                float px = x + 0.5f;
                float e0 = dx0 * (py - t1->y) - dy0 * (px - t1->x);
                if (e0 < 0) continue;
                float e1 = dx1 * (py - t2->y) - dy1 * (px - t2->x);
                if (e1 < 0) continue;
                float e2 = dx2 * (py - t0->y) - dy2 * (px - t0->x);
                if (e2 < 0) continue;
                float bw0 = e0 * inv_area, bw1 = e1 * inv_area, bw2 = 1.0f - bw0 - bw1;

                float vr = r0 * bw0 + r1 * bw1 + r2 * bw2;
                float vg = g0 * bw0 + g1 * bw1 + g2 * bw2;
                float vb = b0 * bw0 + b1 * bw1 + b2 * bw2;
                float va = a0 * bw0 + a1 * bw1 + a2 * bw2;

                float tr, tg, tb, ta;
                if (st->has_texture && tex) {
                    float isow = s0 * bw0 + s1 * bw1 + s2 * bw2;
                    float itow = tq0 * bw0 + tq1 * bw1 + tq2 * bw2;
                    float ioow = o0 * bw0 + o1 * bw1 + o2 * bw2;
                    if (fabsf(ioow) < 1e-9f) ioow = 1.0f;
                    float u = (isow / ioow) * st->u_scale;
                    float vv = (itow / ioow) * st->v_scale;
                    sample_tex(tex, u, vv, st->filter_linear, st->clamp_s, st->clamp_t, &tr, &tg, &tb, &ta);
                    if (st->chroma_enable) {
                        if (st->tex_has_alpha) {
                            if (ta < 0.5f) continue;
                        } else {
                            if (fabsf(tr - st->chroma_r) < 0.02f && fabsf(tg - st->chroma_g) < 0.02f &&
                                fabsf(tb - st->chroma_b) < 0.02f) continue;
                        }
                    }
                } else {
                    tr = tg = tb = ta = 1.0f;
                }

                /* Glide colour combine: LOCAL/OTHER selection for RGB and alpha. */
                float lr = st->combine_rgb_local == 0 ? vr : st->combine_rgb_local == 1 ? st->const_r : 0.0f;
                float lg = st->combine_rgb_local == 0 ? vg : st->combine_rgb_local == 1 ? st->const_g : 0.0f;
                float lb = st->combine_rgb_local == 0 ? vb : st->combine_rgb_local == 1 ? st->const_b : 0.0f;
                float orr = st->combine_rgb_other == 0 ? vr : st->combine_rgb_other == 1 ? tr : st->const_r;
                float og = st->combine_rgb_other == 0 ? vg : st->combine_rgb_other == 1 ? tg : st->const_g;
                float ob = st->combine_rgb_other == 0 ? vb : st->combine_rgb_other == 1 ? tb : st->const_b;
                float la = st->combine_a_local == 0 ? va : st->combine_a_local == 1 ? st->const_a : 0.0f;
                float oa = st->combine_a_other == 0 ? va : st->combine_a_other == 1 ? ta : st->const_a;
                float lrgb_a = st->combine_rgb_local == 0 ? va : st->combine_a_local == 1 ? st->const_a : 0.0f;
                float orgb_a = st->combine_rgb_other == 0 ? va : st->combine_rgb_other == 1 ? ta : st->const_a;

                float cr = combine_chan(st->combine_rgb_fn, st->combine_rgb_fac, lr, lrgb_a, orr, orgb_a, ta, lr, st->combine_rgb_invert);
                float cg = combine_chan(st->combine_rgb_fn, st->combine_rgb_fac, lg, lrgb_a, og, orgb_a, ta, lg, st->combine_rgb_invert);
                float cb = combine_chan(st->combine_rgb_fn, st->combine_rgb_fac, lb, lrgb_a, ob, orgb_a, ta, lb, st->combine_rgb_invert);
                float ca = combine_chan(st->combine_a_fn, st->combine_a_fac, la, la, oa, oa, ta, la, st->combine_a_invert);

                uint8_t *dp = dst + ((size_t)y * W + x) * 4;
                float dr = dp[0] * (1.0f / 255.0f), dg = dp[1] * (1.0f / 255.0f);
                float db = dp[2] * (1.0f / 255.0f), da = dp[3] * (1.0f / 255.0f);
                float fsr = blend_factor(st->blend_src_rgb, ca, dr, 1);
                float fsg = blend_factor(st->blend_src_rgb, ca, dg, 1);
                float fsb = blend_factor(st->blend_src_rgb, ca, db, 1);
                float fdr = blend_factor(st->blend_dst_rgb, ca, dr, 0);
                float fdg = blend_factor(st->blend_dst_rgb, ca, dg, 0);
                float fdb = blend_factor(st->blend_dst_rgb, ca, db, 0);
                float nr = cr * fsr + dr * fdr;
                float ng = cg * fsg + dg * fdg;
                float nb = cb * fsb + db * fdb;
                float fsa = blend_factor(st->blend_src_a, ca, da, 1);
                float fda = blend_factor(st->blend_dst_a, ca, da, 0);
                float na = ca * fsa + da * fda;
                if (nr < 0) nr = 0; else if (nr > 1) nr = 1;
                if (ng < 0) ng = 0; else if (ng > 1) ng = 1;
                if (nb < 0) nb = 0; else if (nb > 1) nb = 1;
                if (na < 0) na = 0; else if (na > 1) na = 1;
                dp[0] = (uint8_t)(nr * 255.0f + 0.5f);
                dp[1] = (uint8_t)(ng * 255.0f + 0.5f);
                dp[2] = (uint8_t)(nb * 255.0f + 0.5f);
                dp[3] = (uint8_t)(na * 255.0f + 0.5f);
            }
        }
    }
}

int glide_backend_soft_init(glide_backend_t *b, int w, int h, char *err, size_t errlen) {
    memset(b, 0, sizeof *b);
    if (soft_init(b, w, h, err, errlen) != 0) return -1;
    b->shutdown = soft_shutdown;
    b->upload_texture = soft_upload_texture;
    b->draw_triangles = soft_draw_triangles;
    b->clear = soft_clear;
    b->read_target = soft_read_target;
    b->upload_target = soft_upload_target;
    b->swap_targets = soft_swap;
    return 0;
}
