/*
 * smack.c - RAD Smacker video (smackw32.DLL) on a self-contained SMK2/SMK4
 * decoder.
 *
 * I76 plays its cutscenes (INTROF01.SMK at startup, CREDF01.SMK, mission
 * briefings) through the smackw32 API.  This file answers the 15 ordinals the
 * game imports: it parses the .SMK container, decodes the Huffman-coded 4x4
 * block video and palette updates, decodes the packed audio track, and
 * presents frames through the host display (DirectDraw primary).  Audio is
 * mixed by win32hle's DirectSound stream mixer.
 *
 * The game's own movie player (sub_0049A070 / sub_00499D60 / sub_0049A670)
 * drives the API: SmackOpen, SmackBufferOpen, SmackToBuffer, then per frame
 * SmackWait / SmackDoFrame / SmackBufferBlit / SmackNextFrame, with palette
 * updates through SmackBufferNewPalette.  The guest structures the game reads
 * are kept at the offsets its code uses.
 */
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>
#include "win32hle.h"
#include "i76.h"

/* ---- bit reader (LSB-first, as Smacker's tree and audio streams) --------- */
typedef struct {
    const uint8_t *d;
    size_t n;
    size_t bit;
    int err;
} br_t;

static int br_bit(br_t *b) {
    if (b->bit >= b->n * 8) { b->err = 1; return 0; }
    int v = (b->d[b->bit >> 3] >> (b->bit & 7)) & 1;
    b->bit++;
    return v;
}
static uint32_t br_bits(br_t *b, int n) {
    uint32_t v = 0;
    for (int i = 0; i < n; i++) v |= (uint32_t)br_bit(b) << i;
    return v;
}
static uint32_t br_u8(br_t *b)  { return br_bits(b, 8); }
static uint32_t br_u16(br_t *b) { return br_bits(b, 16); }

/* ---- small 8-bit Huffman trees ------------------------------------------- */
typedef struct {
    int child[2];
    uint8_t val;
    uint8_t leaf;
} hnode_t;

typedef struct {
    hnode_t nodes[512];
    int n;
    int root;
} huff8_t;

static int huff8_parse(br_t *br, huff8_t *t, int *idx, int depth) {
    if (*idx >= 512 || depth > 64 || br->err) { br->err = 1; return -1; }
    int me = (*idx)++;
    t->n = *idx;
    if (me == 0) t->root = 0;
    memset(&t->nodes[me], 0, sizeof(t->nodes[me]));
    t->nodes[me].child[0] = t->nodes[me].child[1] = -1;
    if (!br_bit(br)) {
        t->nodes[me].leaf = 1;
        t->nodes[me].val = (uint8_t)br_u8(br);
    } else {
        int l = huff8_parse(br, t, idx, depth + 1);
        int r = huff8_parse(br, t, idx, depth + 1);
        if (l < 0 || r < 0) return -1;
        t->nodes[me].leaf = 0;
        t->nodes[me].child[0] = l;
        t->nodes[me].child[1] = r;
    }
    return me;
}

static int huff8_decode(const huff8_t *t, br_t *br) {
    int n = t->root;
    for (int guard = 0; guard < 64; guard++) {
        if (n < 0 || n >= t->n) return 0;
        if (t->nodes[n].leaf) return t->nodes[n].val;
        n = t->nodes[n].child[br_bit(br) & 1];
    }
    return 0;
}

/* ---- header (big) Huffman trees ------------------------------------------ */
typedef struct {
    int present;
    huff8_t t;
} smalltree_t;

typedef struct {
    uint32_t *v;
    int len;
    int cap;
    int last[3];
} bigtree_t;

static int big_parse(br_t *br, bigtree_t *t, const smalltree_t s[2], const uint16_t esc[3], int limit) {
    if (br->err || t->len >= limit || t->len >= t->cap) { br->err = 1; return -1; }
    if (!br_bit(br)) {
        int i1 = s[0].present ? huff8_decode(&s[0].t, br) : 0;
        int i2 = s[1].present ? huff8_decode(&s[1].t, br) : 0;
        uint32_t val = (uint32_t)i1 | ((uint32_t)i2 << 8);
        for (int k = 0; k < 3; k++) {
            if (val == esc[k]) { t->last[k] = t->len; val = 0; break; }
        }
        t->v[t->len++] = val;
        return 1;
    }
    int pos = t->len;
    t->v[t->len++] = 0;
    int r = big_parse(br, t, s, esc, limit);
    if (r < 0) return -1;
    t->v[pos] = 0x80000000u | (uint32_t)r;
    r++;
    int r2 = big_parse(br, t, s, esc, limit);
    if (r2 < 0) return -1;
    return r + r2;
}

static void bigtree_free(bigtree_t *t) {
    free(t->v);
    t->v = NULL;
    t->len = t->cap = 0;
}

static void bigtree_skipped(bigtree_t *t) {
    memset(t, 0, sizeof *t);
    t->v = (uint32_t *)calloc(2, sizeof(uint32_t));
    t->cap = 2;
    t->len = 2;
    t->last[0] = t->last[1] = t->last[2] = 1;
}

static int parse_header_tree(br_t *br, bigtree_t *t, int size) {
    smalltree_t s[2];
    memset(s, 0, sizeof s);
    memset(t, 0, sizeof *t);
    for (int i = 0; i < 2; i++) {
        if (!br_bit(br)) {
            s[i].present = 0;
        } else {
            s[i].present = 1;
            int idx = 0;
            memset(&s[i].t, 0, sizeof s[i].t);
            if (huff8_parse(br, &s[i].t, &idx, 0) < 0) return -1;
            br_bit(br);                 /* trailing bit */
        }
    }
    uint16_t esc[3];
    esc[0] = (uint16_t)br_u16(br);
    esc[1] = (uint16_t)br_u16(br);
    esc[2] = (uint16_t)br_u16(br);
    int limit = (size + 3) >> 2;
    if (limit < 1) limit = 1;
    t->cap = limit + 8;
    t->v = (uint32_t *)malloc((size_t)t->cap * sizeof(uint32_t));
    if (!t->v) return -1;
    t->len = 0;
    for (int k = 0; k < 3; k++) t->last[k] = -1;
    if (big_parse(br, t, s, esc, limit) < 0) { bigtree_free(t); return -1; }
    br_bit(br);                     /* trailing bit */
    for (int k = 0; k < 3; k++) {
        if (t->last[k] < 0) {
            t->last[k] = t->len;
            if (t->len < t->cap) t->v[t->len] = 0;
            t->len++;
        }
    }
    return br->err ? -1 : 0;
}

static int big_get(br_t *br, bigtree_t *t) {
    int idx = 0;
    for (int guard = 0; guard < 64; guard++) {
        if (idx < 0 || idx >= t->len) return 0;
        uint32_t e = t->v[idx];
        if (!(e & 0x80000000u)) break;
        int b = br_bit(br);
        if (b) idx += (int)(e & 0x7fffffffu);
        idx++;
    }
    if (idx < 0 || idx >= t->len) return 0;
    uint32_t v = t->v[idx];
    int l0 = t->last[0], l1 = t->last[1], l2 = t->last[2];
    if (l0 >= 0 && l1 >= 0 && l2 >= 0 && l0 < t->len && l1 < t->len && l2 < t->len) {
        if (v != t->v[l0]) {
            t->v[l2] = t->v[l1];
            t->v[l1] = t->v[l0];
            t->v[l0] = v;
        }
    }
    return (int)v;
}

/* ---- Smacker constants --------------------------------------------------- */
static const uint8_t smk_pal[64] = {
    0x00, 0x04, 0x08, 0x0C, 0x10, 0x14, 0x18, 0x1C,
    0x20, 0x24, 0x28, 0x2C, 0x30, 0x34, 0x38, 0x3C,
    0x41, 0x45, 0x49, 0x4D, 0x51, 0x55, 0x59, 0x5D,
    0x61, 0x65, 0x69, 0x6D, 0x71, 0x75, 0x79, 0x7D,
    0x82, 0x86, 0x8A, 0x8E, 0x92, 0x96, 0x9A, 0x9E,
    0xA2, 0xA6, 0xAA, 0xAE, 0xB2, 0xB6, 0xBA, 0xBE,
    0xC3, 0xC7, 0xCB, 0xCF, 0xD3, 0xD7, 0xDB, 0xDF,
    0xE3, 0xE7, 0xEB, 0xEF, 0xF3, 0xF7, 0xFB, 0xFF
};

static const int block_runs[64] = {
      1,   2,   3,   4,   5,   6,   7,   8,
      9,  10,  11,  12,  13,  14,  15,  16,
     17,  18,  19,  20,  21,  22,  23,  24,
     25,  26,  27,  28,  29,  30,  31,  32,
     33,  34,  35,  36,  37,  38,  39,  40,
     41,  42,  43,  44,  45,  46,  47,  48,
     49,  50,  51,  52,  53,  54,  55,  56,
     57,  58,  59, 128, 256, 512, 1024, 2048
};

static uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint16_t rd16(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}
static void wr32g(uint8_t *g, uint32_t off, uint32_t v) {
    g[off] = (uint8_t)v; g[off + 1] = (uint8_t)(v >> 8);
    g[off + 2] = (uint8_t)(v >> 16); g[off + 3] = (uint8_t)(v >> 24);
}

/* ---- guest buffers and movie instances ----------------------------------- */
#define MAX_SMACK 4
#define MAX_SBUF  4

typedef struct {
    int in_use;
    uint32_t va;
    uint32_t smk_va;
    uint32_t pixels_va;
    int width, height, pitch;
    uint8_t pal[768];
    int pal_valid;
} sbuf_t;

typedef struct {
    int in_use;
    uint32_t va;                    /* guest HSMACK */
    uint8_t *gp;                    /* guest memory pointer */
    FILE *f;
    char path[1024];
    int is_smk4;
    uint32_t width, height, frames;
    uint32_t cur_frame;
    double period_ms;
    double start_ms;
    double due_ms;
    int palette_dirty;
    uint8_t palette[768];
    uint32_t *fsizes;
    uint8_t *ftypes;
    uint64_t *foffs;
    bigtree_t tree[4];
    uint8_t *fbuf;
    size_t fbuf_cap;
    /* destination set by SmackToBuffer */
    uint32_t dest_va;
    int dest_pitch, dest_h;
    uint32_t hbuf_va;
    /* audio */
    int has_audio, audio_packed, audio_channels, audio_bits, audio_rate;
    int audio_stream;
    int sound_on_off;
    /* presentation palette save/restore */
    uint32_t saved_pal[256];
    int saved_pal_valid;
    /* skip edge detection */
    uint8_t prev_keys[5];
} smack_t;

static smack_t g_smack[MAX_SMACK];
static sbuf_t g_sbuf[MAX_SBUF];

static smack_t *find_smk(uint32_t va) {
    if (!va) return NULL;
    for (int i = 0; i < MAX_SMACK; i++)
        if (g_smack[i].in_use && g_smack[i].va == va) return &g_smack[i];
    return NULL;
}
static sbuf_t *find_buf(uint32_t va) {
    if (!va) return NULL;
    for (int i = 0; i < MAX_SBUF; i++)
        if (g_sbuf[i].in_use && g_sbuf[i].va == va) return &g_sbuf[i];
    return NULL;
}
static sbuf_t *buf_for_smk(smack_t *s) {
    if (!s) return NULL;
    sbuf_t *b = find_buf(s->hbuf_va);
    if (b) return b;
    for (int i = 0; i < MAX_SBUF; i++)
        if (g_sbuf[i].in_use && g_sbuf[i].smk_va == s->va) return &g_sbuf[i];
    if (s->dest_va) {
        for (int i = 0; i < MAX_SBUF; i++)
            if (g_sbuf[i].in_use && g_sbuf[i].pixels_va == s->dest_va) return &g_sbuf[i];
    }
    return NULL;
}

/* ---- palette update ------------------------------------------------------ */
static void palette_update(uint8_t *pal, const uint8_t *data, size_t len) {
    uint8_t old[768];
    memcpy(old, pal, 768);
    int sz = 0;
    size_t p = 0;
    while (sz < 256 && p < len) {
        uint8_t t = data[p++];
        if (t & 0x80) {
            sz += (t & 0x7F) + 1;
        } else if (t & 0x40) {
            if (p >= len) break;
            int off = (int)data[p++] * 3;
            int j = (t & 0x3F) + 1;
            while (j-- > 0 && sz < 256) {
                if (off + 2 < 768) {
                    pal[sz * 3 + 0] = old[off + 0];
                    pal[sz * 3 + 1] = old[off + 1];
                    pal[sz * 3 + 2] = old[off + 2];
                }
                sz++;
                off += 3;
            }
        } else {
            if (p + 1 >= len) break;
            int r = smk_pal[t & 0x3F];
            int g = smk_pal[data[p++] & 0x3F];
            int b = smk_pal[data[p++] & 0x3F];
            if (sz < 256) {
                pal[sz * 3 + 0] = (uint8_t)r;
                pal[sz * 3 + 1] = (uint8_t)g;
                pal[sz * 3 + 2] = (uint8_t)b;
            }
            sz++;
        }
    }
}

/* ---- packed Smacker audio ------------------------------------------------ */
static void audio_decode(smack_t *s, const uint8_t *data, size_t len) {
    if (!s->has_audio || !s->audio_packed || len < 5) return;
    uint32_t unp = rd32(data);
    if (unp == 0 || unp > (1u << 24)) return;
    br_t br = { data + 4, len - 4, 0, 0 };
    if (!br_bit(&br)) return;                     /* no audio data in this chunk */
    int stereo = br_bit(&br);
    int bits = br_bit(&br);
    int channels = stereo + 1;
    int bps = bits + 1;
    if (channels != s->audio_channels) return;
    if (bps != (s->audio_bits == 16 ? 2 : 1)) return;
    huff8_t trees[4];
    memset(trees, 0, sizeof trees);
    int ntrees = 1 << (bits + stereo);
    for (int i = 0; i < ntrees; i++) {
        br_bit(&br);                              /* tree present */
        int idx = 0;
        memset(&trees[i], 0, sizeof trees[i]);
        if (huff8_parse(&br, &trees[i], &idx, 0) < 0) return;
        br_bit(&br);                              /* trailing bit */
    }
    int samples = (int)(unp / (uint32_t)(channels * bps));
    if (samples <= 0) return;
    int16_t *pcm = (int16_t *)malloc((size_t)samples * (size_t)channels * sizeof(int16_t));
    if (!pcm) return;
    uint32_t pred[2] = { 0, 0 };
    int out = 0;
    if (bits) {
        for (int i = stereo; i >= 0; i--) {
            uint16_t v = (uint16_t)br_u16(&br);
            pred[i] = (uint16_t)((v >> 8) | (v << 8));
        }
        for (int i = 0; i <= stereo; i++) pcm[out++] = (int16_t)pred[i];
        int total = samples * channels;
        for (int i = channels; i < total; i++) {
            int idx = 2 * (i & stereo);
            int lo = trees[idx].n ? huff8_decode(&trees[idx], &br) : 0;
            int hi = trees[idx + 1].n ? huff8_decode(&trees[idx + 1], &br) : 0;
            pred[i & stereo] += (uint32_t)(lo | (hi << 8));
            pcm[out++] = (int16_t)pred[i & stereo];
        }
    } else {
        for (int i = stereo; i >= 0; i--) pred[i] = br_u8(&br);
        for (int i = 0; i <= stereo; i++)
            pcm[out++] = (int16_t)(((int)pred[i] - 128) << 8);
        int total = samples * channels;
        for (int i = channels; i < total; i++) {
            int idx = i & stereo;
            int v = trees[idx].n ? huff8_decode(&trees[idx], &br) : 0;
            pred[idx] = (pred[idx] + (uint32_t)v) & 0xFFu;
            pcm[out++] = (int16_t)(((int)pred[idx] - 128) << 8);
        }
    }
    if (s->audio_stream >= 0 && s->sound_on_off)
        hle_audio_stream_push(s->audio_stream, pcm, samples);
    free(pcm);
}

/* ---- video frame decode -------------------------------------------------- */
static void video_decode(smack_t *s, const uint8_t *data, size_t len, uint8_t *dst, int pitch) {
    br_t br = { data, len, 0, 0 };
    for (int t = 0; t < 4; t++)
        for (int k = 0; k < 3; k++)
            if (s->tree[t].last[k] >= 0 && s->tree[t].last[k] < s->tree[t].len)
                s->tree[t].v[s->tree[t].last[k]] = 0;
    int bw = (int)(s->width >> 2), bh = (int)(s->height >> 2);
    int blocks = bw * bh;
    if (bw <= 0 || bh <= 0) return;
    int blk = 0;
    while (blk < blocks && !br.err) {
        int type = big_get(&br, &s->tree[3]);
        int run = block_runs[(type >> 2) & 0x3F];
        int mode = type & 3;
        if (mode == 0) {                           /* MONO */
            while (run-- > 0 && blk < blocks) {
                int clr = big_get(&br, &s->tree[1]);
                int map = big_get(&br, &s->tree[0]);
                int hi = (clr >> 8) & 0xFF, lo = clr & 0xFF;
                int x = (blk % bw) * 4, y = (blk / bw) * 4;
                for (int row = 0; row < 4; row++) {
                    int bits = (map >> (4 * row)) & 0xF;
                    uint8_t *o = dst + (size_t)(y + row) * (size_t)pitch + (size_t)x;
                    o[0] = (bits & 1) ? (uint8_t)hi : (uint8_t)lo;
                    o[1] = (bits & 2) ? (uint8_t)hi : (uint8_t)lo;
                    o[2] = (bits & 4) ? (uint8_t)hi : (uint8_t)lo;
                    o[3] = (bits & 8) ? (uint8_t)hi : (uint8_t)lo;
                }
                blk++;
            }
        } else if (mode == 1) {                    /* FULL */
            int fmode = 0;
            if (s->is_smk4) {
                if (br_bit(&br)) fmode = 1;
                else if (br_bit(&br)) fmode = 2;
            }
            while (run-- > 0 && blk < blocks) {
                int x = (blk % bw) * 4, y = (blk / bw) * 4;
                if (fmode == 0) {
                    for (int row = 0; row < 4; row++) {
                        int pix1 = big_get(&br, &s->tree[2]);
                        int pix2 = big_get(&br, &s->tree[2]);
                        uint8_t *o = dst + (size_t)(y + row) * (size_t)pitch + (size_t)x;
                        o[0] = (uint8_t)(pix2 & 0xFF);
                        o[1] = (uint8_t)((pix2 >> 8) & 0xFF);
                        o[2] = (uint8_t)(pix1 & 0xFF);
                        o[3] = (uint8_t)((pix1 >> 8) & 0xFF);
                    }
                } else if (fmode == 1) {
                    int p = big_get(&br, &s->tree[2]);
                    uint8_t lo = (uint8_t)(p & 0xFF), hi = (uint8_t)((p >> 8) & 0xFF);
                    for (int row = 0; row < 2; row++) {
                        uint8_t *o = dst + (size_t)(y + row) * (size_t)pitch + (size_t)x;
                        o[0] = o[1] = lo; o[2] = o[3] = hi;
                    }
                    p = big_get(&br, &s->tree[2]);
                    lo = (uint8_t)(p & 0xFF); hi = (uint8_t)((p >> 8) & 0xFF);
                    for (int row = 2; row < 4; row++) {
                        uint8_t *o = dst + (size_t)(y + row) * (size_t)pitch + (size_t)x;
                        o[0] = o[1] = lo; o[2] = o[3] = hi;
                    }
                } else {
                    for (int row = 0; row < 2; row++) {
                        int pix2 = big_get(&br, &s->tree[2]);
                        int pix1 = big_get(&br, &s->tree[2]);
                        uint8_t *o = dst + (size_t)(y + row * 2) * (size_t)pitch + (size_t)x;
                        o[0] = (uint8_t)(pix1 & 0xFF); o[1] = (uint8_t)((pix1 >> 8) & 0xFF);
                        o[2] = (uint8_t)(pix2 & 0xFF); o[3] = (uint8_t)((pix2 >> 8) & 0xFF);
                        o = dst + (size_t)(y + row * 2 + 1) * (size_t)pitch + (size_t)x;
                        o[0] = (uint8_t)(pix1 & 0xFF); o[1] = (uint8_t)((pix1 >> 8) & 0xFF);
                        o[2] = (uint8_t)(pix2 & 0xFF); o[3] = (uint8_t)((pix2 >> 8) & 0xFF);
                    }
                }
                blk++;
            }
        } else if (mode == 2) {                    /* SKIP */
            blk += run;
        } else {                                   /* FILL */
            int col = (type >> 8) & 0xFF;
            while (run-- > 0 && blk < blocks) {
                int x = (blk % bw) * 4, y = (blk / bw) * 4;
                for (int row = 0; row < 4; row++) {
                    uint8_t *o = dst + (size_t)(y + row) * (size_t)pitch + (size_t)x;
                    o[0] = o[1] = o[2] = o[3] = (uint8_t)col;
                }
                blk++;
            }
        }
    }
}

/* ---- presentation -------------------------------------------------------- */
static void blit_to_screen(smack_t *s, sbuf_t *b) {
    const uint8_t *px = NULL;
    const uint32_t *palp = NULL;
    int w = 0, h = 0, pitch = 0, bpp = 0;
    unsigned seq = 0;
    int dd = hle_dd_frame(&px, &w, &h, &pitch, &bpp, &palp, &seq);
    if (!dd) {
        if (!hle_gdi_window_frame(&px, &w, &h, &pitch, &bpp, &seq)) return;
        palp = NULL;
    }
    if (!px || !b || !b->pixels_va || !s->width || !s->height) return;
    const uint8_t *src = (const uint8_t *)hle_ptr(b->pixels_va);
    if (!src) return;
    const uint8_t *pal = b->pal_valid ? b->pal : s->palette;
    int sw = (int)s->width, sh = (int)s->height;
    int spitch = b->pitch > 0 ? b->pitch : sw;

    int rw = w, rh = (int)((long long)w * sh / sw);
    if (rh > h) { rh = h; rw = (int)((long long)h * sw / sh); }
    if (rw < 1) rw = 1;
    if (rh < 1) rh = 1;
    int dx = (w - rw) / 2, dy = (h - rh) / 2;

    if (bpp == 8) {
        if (palp && dd) {
            if (!s->saved_pal_valid) {
                memcpy(s->saved_pal, palp, sizeof s->saved_pal);
                s->saved_pal_valid = 1;
            }
            uint32_t *pp = (uint32_t *)palp;
            for (int i = 0; i < 256; i++) {
                uint32_t r = pal[i * 3 + 0], g = pal[i * 3 + 1], bl = pal[i * 3 + 2];
                pp[i] = r | (g << 8) | (bl << 16);
            }
        }
        if (dx || dy || rw != w || rh != h) {
            for (int y = 0; y < h; y++) memset((uint8_t *)px + (size_t)y * (size_t)pitch, 0, (size_t)w);
        }
        for (int y = 0; y < rh; y++) {
            int sy = (int)((long long)y * sh / rh);
            const uint8_t *srow = src + (size_t)sy * (size_t)spitch;
            uint8_t *drow = (uint8_t *)px + (size_t)(dy + y) * (size_t)pitch + (size_t)dx;
            if (rw == sw) memcpy(drow, srow, (size_t)sw);
            else for (int x = 0; x < rw; x++) drow[x] = srow[(int)((long long)x * sw / rw)];
        }
    } else if (bpp == 16) {
        uint16_t c16[256];
        for (int i = 0; i < 256; i++) {
            uint32_t r = pal[i * 3 + 0], g = pal[i * 3 + 1], bl = pal[i * 3 + 2];
            c16[i] = (uint16_t)(((r >> 3) << 11) | ((g >> 2) << 5) | (bl >> 3));
        }
        for (int y = 0; y < h; y++) memset((uint8_t *)px + (size_t)y * (size_t)pitch, 0, (size_t)w * 2u);
        for (int y = 0; y < rh; y++) {
            int sy = (int)((long long)y * sh / rh);
            const uint8_t *srow = src + (size_t)sy * (size_t)spitch;
            uint16_t *drow = (uint16_t *)((uint8_t *)px + (size_t)(dy + y) * (size_t)pitch) + dx;
            for (int x = 0; x < rw; x++)
                drow[x] = c16[srow[(int)((long long)x * sw / rw)]];
        }
    } else {
        uint32_t c32[256];
        for (int i = 0; i < 256; i++) {
            uint32_t r = pal[i * 3 + 0], g = pal[i * 3 + 1], bl = pal[i * 3 + 2];
            c32[i] = r | (g << 8) | (bl << 16);
        }
        for (int y = 0; y < h; y++) memset((uint8_t *)px + (size_t)y * (size_t)pitch, 0, (size_t)w * 4u);
        for (int y = 0; y < rh; y++) {
            int sy = (int)((long long)y * sh / rh);
            const uint8_t *srow = src + (size_t)sy * (size_t)spitch;
            uint32_t *drow = (uint32_t *)((uint8_t *)px + (size_t)(dy + y) * (size_t)pitch) + dx;
            for (int x = 0; x < rw; x++)
                drow[x] = c32[srow[(int)((long long)x * sw / rw)]];
        }
    }
    if (dd) hle_dd_touch();
    else hle_gdi_window_touched();
}

/* ---- movie state helpers ------------------------------------------------- */
static int movie_poll_skip(smack_t *s) {
    static const uint32_t keys[5] = { 0x1B, 0x0D, 0x20, 0x01, 0x02 };
    uint8_t now[5];
    int hit = 0;
    for (int i = 0; i < 5; i++) {
        now[i] = hle_input_vk(keys[i]);
        if ((now[i] & 0x80) && !(s->prev_keys[i] & 0x80)) hit = 1;
    }
    memcpy(s->prev_keys, now, sizeof now);
    return hit;
}

static void restore_primary_palette(smack_t *s) {
    if (!s->saved_pal_valid) return;
    const uint8_t *px; const uint32_t *pal; int w, h, pitch, bpp; unsigned seq;
    if (hle_dd_frame(&px, &w, &h, &pitch, &bpp, &pal, &seq) && pal) {
        memcpy((void *)pal, s->saved_pal, sizeof s->saved_pal);
        hle_dd_touch();
    }
    s->saved_pal_valid = 0;
}

/* ---- smackw32 API shims -------------------------------------------------- */
static void s_SmackOpen(void) {                         /* (name, flags, extra) */
    const char *name = ASTR(0);
    if (getenv("I76_MOVIE_TRACE"))
        fprintf(stderr, "[smack] SmackOpen name=\"%s\" flags=%X extra=%X\n",
                name ? name : "(null)", A32(1), A32(2));
    if (getenv("I76_SKIP_MOVIES")) {
        if (getenv("I76_MOVIE_TRACE") || getenv("I76_DBG"))
            fprintf(stderr, "[smack] skipping \"%s\" (I76_SKIP_MOVIES)\n", name ? name : "");
        RET(0, 3);
    }
    char path[1024];
    struct stat st;
    int found = 0;
    if (name && *name && hle_host_path(name, path, sizeof path) &&
        stat(path, &st) == 0 && S_ISREG(st.st_mode)) {
        found = 1;
    }
    if (!found) {
        const char *bn = name ? name : "";
        for (const char *p = bn; *p; p++) if (*p == '\\' || *p == '/') bn = p + 1;
        char alt[1024];
        if (*bn) {
            snprintf(alt, sizeof alt, "C:\\cutscene\\%s", bn);
            if (hle_host_path(alt, path, sizeof path) && stat(path, &st) == 0 && S_ISREG(st.st_mode)) {
                found = 1;
            } else {
                snprintf(alt, sizeof alt, "cutscene\\%s", bn);
                if (hle_host_path(alt, path, sizeof path) && stat(path, &st) == 0 && S_ISREG(st.st_mode))
                    found = 1;
            }
        }
        if (!found) {
            if (getenv("I76_MOVIE_TRACE") || getenv("I76_DBG"))
                fprintf(stderr, "[smack] SmackOpen: no movie for \"%s\"\n", name ? name : "");
            RET(0, 3);
        }
    }
    smack_t *s = NULL;
    for (int i = 0; i < MAX_SMACK; i++) if (!g_smack[i].in_use) { s = &g_smack[i]; break; }
    if (!s) { fprintf(stderr, "[smack] no free movie slot\n"); RET(0, 3); }
    memset(s, 0, sizeof *s);
    s->audio_stream = -1;
    s->f = fopen(path, "rb");
    if (!s->f) { fprintf(stderr, "[smack] cannot open \"%s\"\n", path); RET(0, 3); }
    uint8_t hdr[0x68];
    if (fread(hdr, 1, sizeof hdr, s->f) != sizeof hdr ||
        (memcmp(hdr, "SMK2", 4) != 0 && memcmp(hdr, "SMK4", 4) != 0)) {
        fprintf(stderr, "[smack] \"%s\" is not an SMK2/SMK4 movie\n", path);
        fclose(s->f);
        s->f = NULL;
        RET(0, 3);
    }
    s->is_smk4 = memcmp(hdr, "SMK4", 4) == 0;
    s->width = rd32(hdr + 0x04);
    s->height = rd32(hdr + 0x08);
    s->frames = rd32(hdr + 0x0C);
    int32_t rate = (int32_t)rd32(hdr + 0x10);
    uint32_t flags = rd32(hdr + 0x14);
    if (flags & 1u) s->frames++;
    if (!s->width || !s->height || !s->frames || s->width > 4096 || s->height > 4096 ||
        s->frames > 1000000u) {
        fprintf(stderr, "[smack] \"%s\" has an invalid header\n", path);
        fclose(s->f); s->f = NULL;
        RET(0, 3);
    }
    double period_ticks = rate < 0 ? (double)(-rate) : (double)rate * 100.0;
    if (period_ticks <= 0.0) period_ticks = 6666.0;
    s->period_ms = period_ticks / 100.0;        /* 100000 ticks/s -> /1000? 6666 -> 66.66 ms */
    /* period_ticks is in 1/100000 s: ms = ticks / 100. */
    /* audio stream descriptors at 0x48 (7 entries of 3-byte rate + 1-byte flags) */
    for (int i = 0; i < 7 && !s->has_audio; i++) {
        const uint8_t *a = hdr + 0x48 + i * 4;
        uint32_t arate = (uint32_t)a[0] | ((uint32_t)a[1] << 8) | ((uint32_t)a[2] << 16);
        uint8_t aflag = a[3];
        if (!arate) continue;
        int packed = (aflag & 0x80) != 0;
        int stereo = (aflag & 0x10) != 0;
        int bits16 = (aflag & 0x20) != 0;
        s->audio_rate = (int)arate;
        s->audio_channels = stereo ? 2 : 1;
        s->audio_bits = bits16 ? 16 : 8;
        s->audio_packed = packed;
        s->has_audio = 1;
    }
    uint32_t treesize = rd32(hdr + 0x34);
    uint32_t tsize[4] = { rd32(hdr + 0x38), rd32(hdr + 0x3C), rd32(hdr + 0x40), rd32(hdr + 0x44) };
    uint64_t tables = 0x68ull + (uint64_t)s->frames * 4ull + (uint64_t)s->frames;
    if (treesize > (256u << 20)) {
        fprintf(stderr, "[smack] \"%s\" trees too large\n", path);
        fclose(s->f); s->f = NULL;
        RET(0, 3);
    }
    s->fsizes = (uint32_t *)malloc((size_t)s->frames * sizeof(uint32_t));
    s->ftypes = (uint8_t *)malloc((size_t)s->frames);
    s->foffs = (uint64_t *)malloc(((size_t)s->frames + 1u) * sizeof(uint64_t));
    uint8_t *trees = (uint8_t *)malloc(treesize ? treesize : 1u);
    if (!s->fsizes || !s->ftypes || !s->foffs || !trees) {
        fprintf(stderr, "[smack] out of memory\n");
        free(s->fsizes); free(s->ftypes); free(s->foffs); free(trees);
        fclose(s->f); s->f = NULL;
        memset(s, 0, sizeof *s);
        RET(0, 3);
    }
    if (fseek(s->f, 0x68, SEEK_SET) != 0 ||
        fread(s->fsizes, 4, s->frames, s->f) != s->frames ||
        fread(s->ftypes, 1, s->frames, s->f) != s->frames ||
        fseek(s->f, (long)tables, SEEK_SET) != 0 ||
        (treesize && fread(trees, 1, treesize, s->f) != treesize)) {
        fprintf(stderr, "[smack] \"%s\" is truncated\n", path);
        free(s->fsizes); free(s->ftypes); free(s->foffs); free(trees);
        fclose(s->f); s->f = NULL;
        memset(s, 0, sizeof *s);
        RET(0, 3);
    }
    br_t tr = { trees, treesize, 0, 0 };
    int tree_ok = 1;
    for (int i = 0; i < 4; i++) {
        if (!br_bit(&tr)) {
            bigtree_skipped(&s->tree[i]);
        } else if (parse_header_tree(&tr, &s->tree[i], (int)tsize[i]) < 0) {
            tree_ok = 0;
            break;
        }
    }
    free(trees);
    if (!tree_ok) {
        fprintf(stderr, "[smack] \"%s\": bad Huffman trees\n", path);
        for (int i = 0; i < 4; i++) bigtree_free(&s->tree[i]);
        free(s->fsizes); free(s->ftypes); free(s->foffs);
        fclose(s->f); s->f = NULL;
        memset(s, 0, sizeof *s);
        RET(0, 3);
    }
    uint64_t off = tables + treesize;
    for (uint32_t i = 0; i < s->frames; i++) {
        s->foffs[i] = off;
        off += (uint64_t)(s->fsizes[i] & ~3u);
    }
    s->foffs[s->frames] = off;
    s->cur_frame = 0;
    s->palette_dirty = 0;
    memset(s->palette, 0, sizeof s->palette);
    s->gp = (uint8_t *)hle_alloc(0x400);
    if (!s->gp) {
        for (int i = 0; i < 4; i++) bigtree_free(&s->tree[i]);
        free(s->fsizes); free(s->ftypes); free(s->foffs);
        fclose(s->f); s->f = NULL;
        memset(s, 0, sizeof *s);
        RET(0, 3);
    }
    memset(s->gp, 0, 0x400);
    s->va = hle_va(s->gp);
    wr32g(s->gp, 0x04, s->width);
    wr32g(s->gp, 0x08, s->height);
    wr32g(s->gp, 0x0C, s->frames);
    wr32g(s->gp, 0x68, 0);
    wr32g(s->gp, 0x374, 0);
    s->gp[0x380] = 0; s->gp[0x381] = 0;
    s->gp[0x382] = 0; s->gp[0x383] = 0;
    wr32g(s->gp, 0x380, 0);
    wr32g(s->gp, 0x384, 0);
    s->gp[0x388] = (uint8_t)(s->width & 0xFF); s->gp[0x389] = (uint8_t)((s->width >> 8) & 0xFF);
    s->gp[0x38C] = (uint8_t)(s->height & 0xFF); s->gp[0x38D] = (uint8_t)((s->height >> 8) & 0xFF);
    s->start_ms = (double)hle_ticks_ms();
    s->due_ms = s->start_ms;
    static const uint32_t keys[5] = { 0x1B, 0x0D, 0x20, 0x01, 0x02 };
    for (int i = 0; i < 5; i++) s->prev_keys[i] = hle_input_vk(keys[i]);
    if (s->has_audio && s->audio_packed) {
        s->audio_stream = hle_audio_stream_open(s->audio_rate, s->audio_channels);
        s->sound_on_off = 1;
    }
    s->in_use = 1;
    snprintf(s->path, sizeof s->path, "%s", path);
    if (getenv("I76_MOVIE_TRACE") || getenv("I76_DBG"))
        fprintf(stderr, "[smack] open \"%s\" %ux%u %u frames %.2f fps audio %s %dHz %dch %dbit\n",
                path, s->width, s->height, s->frames, 1000.0 / s->period_ms,
                s->has_audio ? (s->audio_packed ? "packed" : "pcm") : "none",
                s->audio_rate, s->audio_channels, s->audio_bits);
    RET(s->va, 3);
}

static void s_SmackClose(void) {                        /* (smk) */
    smack_t *s = find_smk(A32(0));
    if (!s) RET(1, 1);
    if (s->audio_stream >= 0) hle_audio_stream_close(s->audio_stream);
    restore_primary_palette(s);
    for (int i = 0; i < 4; i++) bigtree_free(&s->tree[i]);
    free(s->fsizes); free(s->ftypes); free(s->foffs); free(s->fbuf);
    if (s->f) fclose(s->f);
    if (s->gp) hle_free(s->gp);
    if (getenv("I76_MOVIE_TRACE") || getenv("I76_DBG"))
        fprintf(stderr, "[smack] close \"%s\"\n", s->path);
    memset(s, 0, sizeof *s);
    RET(1, 1);
}

static void s_SmackBufferOpen(void) {                    /* (hdc, type, w, h, outw, outh) */
    sbuf_t *b = NULL;
    for (int i = 0; i < MAX_SBUF; i++) if (!g_sbuf[i].in_use) { b = &g_sbuf[i]; break; }
    if (!b) RET(0, 6);
    memset(b, 0, sizeof *b);
    /* The game loads the HSMACK dimensions with `mov cx`/`mov dx` and pushes
     * the full registers, so the upper 16 bits of width/height can carry
     * stale register values (seen on a mission retry: 0x10030280 x
     * 0x005D01E0 for a 640x480 movie).  Only the low 16 bits are valid. */
    int w = (int)(A32(2) & 0xFFFFu), h = (int)(A32(3) & 0xFFFFu);
    if (w <= 0 || h <= 0 || w > 4096 || h > 4096) { RET(0, 6); }
    int pitch = (w + 3) & ~3;
    uint8_t *gp = (uint8_t *)hle_alloc(0x480);
    uint8_t *px = (uint8_t *)hle_alloc((uint32_t)pitch * (uint32_t)h);
    if (!gp || !px) { if (gp) hle_free(gp); if (px) hle_free(px); RET(0, 6); }
    memset(gp, 0, 0x480);
    memset(px, 0, (size_t)pitch * (size_t)h);
    b->in_use = 1;
    b->va = hle_va(gp);
    b->pixels_va = hle_va(px);
    b->width = w; b->height = h; b->pitch = pitch;
    gp[0] = 0;
    wr32g(gp, 0x10, (uint32_t)w);
    wr32g(gp, 0x14, (uint32_t)h);
    wr32g(gp, 0x18, (uint32_t)pitch);
    wr32g(gp, 0x2C, 256);
    wr32g(gp, 0x30, 256);
    wr32g(gp, 0x43C, 0);
    wr32g(gp, 0x448, b->pixels_va);
    RET(b->va, 6);
}

static void s_SmackBufferClose(void) {                  /* (buf) */
    sbuf_t *b = find_buf(A32(0));
    if (!b) RET(1, 1);
    for (int i = 0; i < MAX_SMACK; i++)
        if (g_smack[i].in_use && g_smack[i].hbuf_va == b->va) g_smack[i].hbuf_va = 0;
    hle_free(hle_ptr(b->pixels_va));
    hle_free(hle_ptr(b->va));
    memset(b, 0, sizeof *b);
    RET(1, 1);
}

static void s_SmackToBuffer(void) {                      /* (smk, x, y, pitch, h, dest, flags) */
    smack_t *s = find_smk(A32(0));
    if (!s) RET(0, 7);
    s->dest_pitch = (int)A32(3);
    s->dest_h = (int)A32(4);
    s->dest_va = A32(5);
    for (int i = 0; i < MAX_SBUF; i++) {
        if (g_sbuf[i].in_use && g_sbuf[i].pixels_va == s->dest_va) {
            g_sbuf[i].smk_va = s->va;
            s->hbuf_va = g_sbuf[i].va;
            break;
        }
    }
    RET((uint32_t)(s->dest_pitch > 0 ? s->dest_pitch : 0), 7);
}

static void s_SmackToBufferRect(void) {                  /* (smk, flag) */
    RET(0, 2);
}

static void s_SmackDoFrame(void) {                       /* (smk) */
    smack_t *s = find_smk(A32(0));
    if (!s) RETV(1);
    if (s->cur_frame >= s->frames) RETV(1);
    sbuf_t *b = buf_for_smk(s);
    uint8_t *dst = s->dest_va ? (uint8_t *)hle_ptr(s->dest_va)
                              : (b ? (uint8_t *)hle_ptr(b->pixels_va) : NULL);
    int dpitch = s->dest_pitch > 0 ? s->dest_pitch : (b ? b->pitch : (int)s->width);
    if (!dst) RETV(1);
    uint32_t cur = s->cur_frame;
    uint32_t fsize = s->fsizes[cur] & ~3u;
    if (s->fbuf_cap < fsize + 16u) {
        uint8_t *nb = (uint8_t *)realloc(s->fbuf, (size_t)fsize + 16u);
        if (!nb) RETV(1);
        s->fbuf = nb;
        s->fbuf_cap = (size_t)fsize + 16u;
    }
    if (fseek(s->f, (long)s->foffs[cur], SEEK_SET) != 0 ||
        (fsize && fread(s->fbuf, 1, fsize, s->f) != fsize)) {
        fprintf(stderr, "[smack] read failed at frame %u of \"%s\"\n", cur, s->path);
        RETV(1);
    }
    const uint8_t *data = s->fbuf;
    uint32_t p = 0;
    uint8_t ftype = s->ftypes[cur];
    int pal_changed = 0;
    if (ftype & 1u) {                            /* palette chunk */
        if (p < fsize) {
            uint32_t psz = (uint32_t)data[p] * 4u;
            if (psz > fsize - p) psz = fsize - p;
            if (psz > 1) palette_update(s->palette, data + p + 1, psz - 1);
            p += psz;
            pal_changed = 1;
        }
    }
    /* audio chunks for tracks whose flag bit is set (bit i+1 for track i) */
    for (int i = 0; i < 7; i++) {
        if (ftype & (1u << (i + 1))) {
            if (p + 4 > fsize) { p = fsize; break; }
            uint32_t asz = rd32(data + p);
            if (asz < 4 || asz > fsize - p) { p = fsize; break; }
            if (i == 0) audio_decode(s, data + p + 4, asz - 4);
            p += asz;
        }
    }
    if (p < fsize) {
        video_decode(s, data + p, fsize - p, dst, dpitch);
    }
    /* publish palette changes to the guest movie handle and the buffer */
    if (pal_changed) {
        memcpy(s->gp + 0x6C, s->palette, 768);
        if (b) {
            memcpy(b->pal, s->palette, 768);
            b->pal_valid = 1;
        }
    }
    s->palette_dirty = pal_changed;
    wr32g(s->gp, 0x68, pal_changed ? 1u : 0u);
    wr32g(s->gp, 0x374, cur);
    if (getenv("I76_MOVIE_TRACE"))
        fprintf(stderr, "[smack] doframe %u at %.0fms\n", cur, (double)hle_ticks_ms() - s->start_ms);
    RETV(1);
}

static void s_SmackNextFrame(void) {                     /* (smk) */
    smack_t *s = find_smk(A32(0));
    if (!s) RETV(1);
    if (s->cur_frame + 1u < s->frames) s->cur_frame++;
    wr32g(s->gp, 0x374, s->cur_frame);
    double now = (double)hle_ticks_ms();
    s->due_ms = s->start_ms + (double)s->cur_frame * s->period_ms;
    if (s->due_ms < now - 500.0) {
        s->start_ms = now - (double)s->cur_frame * s->period_ms;
        s->due_ms = now;
    }
    RETV(1);
}

static void s_SmackWait(void) {                          /* (smk) */
    smack_t *s = find_smk(A32(0));
    if (!s) RET(0, 1);
    double now = (double)hle_ticks_ms();
    if (movie_poll_skip(s)) {
        if (s->cur_frame + 1u < s->frames) {
            s->cur_frame = s->frames - 1u;
            wr32g(s->gp, 0x374, s->cur_frame);
            s->start_ms = now - (double)s->cur_frame * s->period_ms;
            s->due_ms = now;
            if (getenv("I76_MOVIE_TRACE") || getenv("I76_DBG"))
                fprintf(stderr, "[smack] skipped to frame %u\n", s->cur_frame);
        }
    }
    if (now + 0.01 < s->due_ms) {
        hle_block_begin();
        struct timespec ts = { 0, 1000000L };
        nanosleep(&ts, NULL);
        hle_block_end();
        RET(1, 1);
    }
    RET(0, 1);
}

static void s_SmackBufferNewPalette(void) {              /* (buf, pal, flags) */
    sbuf_t *b = find_buf(A32(0));
    const uint8_t *pal = (const uint8_t *)APTR(1);
    if (b && pal) {
        memcpy(b->pal, pal, 768);
        b->pal_valid = 1;
    }
    RET(1, 3);
}

static void s_SmackBufferSetPalette(void) {              /* (buf) */
    RET(1, 1);
}

static void s_SmackBufferBlit(void) {                    /* (buf, hdc, x, y, l, t, r, b) */
    sbuf_t *b = find_buf(A32(0));
    smack_t *s = NULL;
    if (b && b->smk_va) s = find_smk(b->smk_va);
    if (!s) {
        for (int i = 0; i < MAX_SMACK; i++)
            if (g_smack[i].in_use && (g_smack[i].hbuf_va == A32(0) || g_smack[i].dest_va == (b ? b->pixels_va : 0)))
                s = &g_smack[i];
    }
    if (!s) {
        for (int i = 0; i < MAX_SMACK; i++)
            if (g_smack[i].in_use) { s = &g_smack[i]; break; }
    }
    if (b && s) blit_to_screen(s, b);
    RET(1, 8);
}

static void s_SmackColorRemap(void) {                    /* (smk, pal, n, x) */
    RET(0, 4);
}

static void s_SmackSoundUseDirectSound(void) {           /* (hwnd) */
    RET(1, 1);
}

static void s_SmackSoundOnOff(void) {                    /* (smk, on) */
    smack_t *s = find_smk(A32(0));
    if (s) s->sound_on_off = A32(1) ? 1 : 0;
    RET(1, 2);
}

const win32hle_shim i76_smack_shims[] = {
    { "smackw32.dll#2",  s_SmackBufferOpen },        /* SmackBufferOpen@24 */
    { "smackw32.dll#3",  s_SmackBufferBlit },        /* SmackBufferBlit@32 */
    { "smackw32.dll#5",  s_SmackBufferNewPalette },  /* SmackBufferNewPalette@12 */
    { "smackw32.dll#6",  s_SmackBufferClose },       /* SmackBufferClose@4 */
    { "smackw32.dll#7",  s_SmackBufferSetPalette },  /* SmackBufferSetPalette@4 */
    { "smackw32.dll#14", s_SmackOpen },              /* SmackOpen@12 */
    { "smackw32.dll#17", s_SmackSoundOnOff },        /* SmackSoundOnOff@8 */
    { "smackw32.dll#18", s_SmackClose },             /* SmackClose@4 */
    { "smackw32.dll#19", s_SmackDoFrame },           /* SmackDoFrame@4 */
    { "smackw32.dll#21", s_SmackNextFrame },         /* SmackNextFrame@4 */
    { "smackw32.dll#23", s_SmackToBuffer },          /* SmackToBuffer@28 */
    { "smackw32.dll#25", s_SmackColorRemap },        /* SmackColorRemap@16 */
    { "smackw32.dll#28", s_SmackToBufferRect },      /* SmackToBufferRect@8 */
    { "smackw32.dll#32", s_SmackWait },              /* SmackWait@4 */
    { "smackw32.dll#38", s_SmackSoundUseDirectSound },/* SmackSoundUseDirectSound@4 */
    { NULL, NULL }
};
