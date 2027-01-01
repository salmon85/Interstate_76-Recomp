/*
 * engine.c - frame-rate independence for Interstate '76.
 *
 * The engine was authored around a 20 fps frame: vehicle physics is split
 * into substeps of at most 50 ms (simclock_StepperBegin 0x49cc20), while
 * engine smoothing, AI gains/decisions, stationary hazards, flamers, smoke,
 * radar tones and several per-frame constants all act once per rendered
 * frame with no dt scaling.  This host module ports the fixed-step / 20 Hz
 * parity layer:
 *
 *  - fixed physics step (24 steps/s by default, the mean stock 20 fps step)
 *    with per-vehicle accumulators and render interpolation;
 *  - engine smoothing dt pinned to the stock per-substep value;
 *  - input latch for the one-frame ignition/lights pulses;
 *  - per-frame constants rescaled by dt x 20;
 *  - a 20 Hz grid for per-frame effects and AI decisions;
 *  - AI throttle/steering gains, avoidance horizon, fire decisions, dodge
 *    checks, back-away ring, skid/horn rolls, turret roll, throttle ease,
 *    path-search slices and handbrake hold;
 *  - stationary hazard contact tests, flamer ageing/damage, smoke/trails,
 *    radar pings and dead-weapon clicks;
 *  - detail-distance setup (terrain shape/textures, objects, shadows, roads,
 *    ground clutter and HUD sprite squeeze).
 */
#define _GNU_SOURCE
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "win32hle.h"
#include "i76.h"

#define SIM_DT_ADDR   0x004FE420u
#define SIM_RATE_ADDR 0x004FE424u
#define DT_ADDR       0x004FE428u
#define RATE_ADDR     0x004FE42Cu
#define SIM_TIME_ADDR 0x005A7E70u
#define TIME_ADDR     0x005A7E74u

static float fbits(uint32_t u) { float f; memcpy(&f, &u, 4); return f; }
static uint32_t bitsf(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
static float memf(uint32_t va) { return fbits(MEM32(va)); }
static void setf(uint32_t va, float f) { MEM32(va) = bitsf(f); }

static int env_flag(const char *name, int dflt) {
    const char *s = getenv(name);
    if (!s || !*s) return dflt;
    if (s[0] == '0' || s[0] == 'n' || s[0] == 'N' || s[0] == 'f' || s[0] == 'F') return 0;
    return 1;
}
static float env_float(const char *name, float dflt) {
    const char *s = getenv(name);
    if (!s || !*s) return dflt;
    char *e = NULL;
    float v = strtof(s, &e);
    if (e == s || !isfinite(v)) return dflt;
    return v;
}

/* ------------------------------------------------------------------ config */
static int g_init;
static float g_fixed_step = 1.0f / 24.0f;
static float g_ref_rate = 20.0f, g_ref_dt = 0.05f;
static int g_ratefix = 1, g_ai_fixes = 1, g_engine_dt_fix = 1, g_interp = 1;
static int g_ai_roll_hold = 1, g_dodge_hold = 1, g_aifire_cache = 1;
static int g_coll_dedupe;
static int g_coll_window;
static float g_ai_hz = 20.0f;
static int g_smooth = 1;                 /* 0 linear, 1 spline on world cameras, 2 all */

static void engine_init(void) {
    if (g_init) return;
    g_init = 1;
    g_ref_rate = env_float("I76_REF_FPS", 20.0f);
    if (g_ref_rate < 10.0f || g_ref_rate > 60.0f) g_ref_rate = 20.0f;
    g_ref_dt = 1.0f / g_ref_rate;
    const char *s = getenv("I76_FIXED_STEP");
    if (s && *s) {
        float r = strtof(s, NULL);
        if (r <= 0.0f) g_fixed_step = 0.0f;
        else if (r >= 10.0f && r <= 1000.0f) g_fixed_step = 1.0f / r;
    } else {
        g_fixed_step = 1.0f / 24.0f;
    }
    g_ratefix = env_flag("I76_FRAMERATE_FIXES", 1);
    g_ai_fixes = env_flag("I76_AI_FIXES", 1);
    g_engine_dt_fix = env_flag("I76_ENGINE_DT_FIX", 1);
    g_interp = env_flag("I76_RENDER_INTERP", 1) && g_fixed_step > 0.0f;
    g_ai_hz = env_float("I76_AI_GRID_HZ", g_ref_rate);
    if (g_ai_hz < 5.0f || g_ai_hz > 200.0f) g_ai_hz = g_ref_rate;
    g_ai_roll_hold = env_flag("I76_AI_ROLL_HOLD", 1);
    g_dodge_hold = env_flag("I76_AI_DODGE_HOLD", 1);
    g_aifire_cache = env_flag("I76_AI_FIRE_CACHE", 1);
    g_coll_dedupe = env_flag("I76_COLL_DEDUPE", 1);
    g_coll_window = env_flag("I76_COLL_WINDOW", 1);
    g_smooth = (int)env_float("I76_INTERP_SMOOTH", 1.0f);
    if (g_smooth < 0) g_smooth = 0;
    if (g_smooth > 2) g_smooth = 2;
}

/* --------------------------------------------------------------- frame clock */
static uint32_t g_frame;
static int g_tick20 = 1;
static uint32_t g_tick20_n;
static int g_tickai = 1;
static uint32_t g_tickai_n;
static float g_acc20, g_accai, g_grid_acc, g_grid_win = 0.05f;
static float g_cloud_u = 1.0f, g_cloud_v = -1.0f, g_cam_rate = -0.017453292f;
static float g_zoom_rate = -0.01f, g_thr_up = -0.4f, g_thr_dn = 0.5f;
static float g_turn_k = 1.0f, g_turn_g = 1.0f;
static struct timespec g_last_wall;
static int g_have_wall;

static double wall_dt(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    double d = 0.0;
    if (g_have_wall) d = (double)(now.tv_sec - g_last_wall.tv_sec) + (double)(now.tv_nsec - g_last_wall.tv_nsec) / 1e9;
    g_last_wall = now;
    g_have_wall = 1;
    return d;
}

void i76_engine_frame_after(void) {
    engine_init();
    g_frame++;
    /* exact frame dt: simclock's GetTickCount resolution is 1 ms; replace the
     * clamped dt/sim_dt with the real monotonic interval when they match
     * (offline play, not paused) so 120/165 fps do not jitter by a millisecond. */
    double wd = wall_dt();
    if (g_engine_dt_fix && wd >= 0.001 && wd <= 0.2 && MEM32(SIM_DT_ADDR) == MEM32(DT_ADDR)) {
        float dts = (float)wd;
        setf(DT_ADDR, dts);
        setf(SIM_DT_ADDR, dts);
        setf(RATE_ADDR, 1.0f / dts);
        setf(SIM_RATE_ADDR, 1.0f / dts);
    }
    float dt = memf(DT_ADDR);
    if (g_ratefix) {
        float k = dt * g_ref_rate;
        g_cloud_u = 1.0f * k;
        g_cloud_v = -1.0f * k;
        g_cam_rate = -0.017453292f * k;
        g_zoom_rate = -0.01f * k;
        g_thr_up = -0.4f * k;
        g_thr_dn = 0.5f * k;
        g_acc20 += dt;
        g_grid_acc += dt;
        g_tick20 = g_acc20 >= g_ref_dt - 0.001f;
        if (g_tick20) {
            g_acc20 -= g_ref_dt;
            if (g_acc20 > g_ref_dt || g_acc20 < -0.01f) g_acc20 = 0.0f;
            g_tick20_n++;
            g_grid_win = g_grid_acc;
            g_grid_acc = 0.0f;
        }
        if (g_ai_hz == g_ref_rate) {
            g_tickai = g_tick20;
            g_tickai_n = g_tick20_n;
        } else {
            float per = 1.0f / g_ai_hz;
            g_accai += dt;
            g_tickai = g_accai >= per - 0.001f;
            if (g_tickai) {
                g_accai -= per;
                if (g_accai > per || g_accai < -0.01f) g_accai = 0.0f;
                g_tickai_n++;
            }
        }
        g_turn_k = k < 1.0f ? k : 1.0f;
        if (g_turn_k >= 1.0f) {
            g_turn_g = 1.0f;
        } else {
            double x = -1.3862943611198906 * (double)g_turn_k, term = 1.0, e = 1.0;
            for (int j = 1; j <= 12; j++) { term *= x / (double)j; e += term; }
            g_turn_g = (float)((1.0 - e) / 0.75);
        }
    } else {
        g_tick20 = 1;
        g_tickai = 1;
    }
}

int i76_tick20(void) { engine_init(); return g_ratefix ? g_tick20 : 1; }
int i76_tickai(void) { engine_init(); return (g_ratefix && g_ai_fixes) ? g_tickai : 1; }

float i76_rate_cloud_u(void) { engine_init(); return g_cloud_u; }
float i76_rate_cloud_v(void) { engine_init(); return g_cloud_v; }
float i76_rate_cam(void) { engine_init(); return g_cam_rate; }
float i76_rate_zoom(void) { engine_init(); return g_zoom_rate; }
float i76_rate_thr_up(void) { engine_init(); return g_thr_up; }
float i76_rate_thr_dn(void) { engine_init(); return g_thr_dn; }

float i76_step20_dt(void) {
    engine_init();
    float dt = memf(DT_ADDR);
    return dt > g_ref_dt ? dt : g_ref_dt;
}
float i76_smoke_t(void) {
    engine_init();
    float t = g_acc20 - g_ref_dt;
    if (t > 0.0f) t = 0.0f;
    if (t < -g_ref_dt) t = -g_ref_dt;
    return t;
}

/* ----------------------------------------------------------- fixed stepper */
typedef struct { uint32_t stepper; float acc; int n; uint32_t frame; uint32_t steps; } step_t;
static step_t g_step[64];
static uint32_t g_stepframes, g_stepframe_last;
static int g_in_far;

static int step_slot(uint32_t stepper, int add) {
    int slot = -1;
    for (int i = 0; i < 64; i++) {
        if (g_step[i].stepper == stepper) return i;
        if (slot < 0 && !g_step[i].stepper) slot = i;
    }
    if (!add) return -1;
    if (slot < 0) slot = (int)((stepper >> 4) & 63);
    memset(&g_step[slot], 0, sizeof g_step[slot]);
    g_step[slot].stepper = stepper;
    return slot;
}

int i76_stepper_begin(uint32_t stepper_va) {
    engine_init();
    if (g_fixed_step <= 0.0f) return 0;
    float sim_dt = memf(SIM_DT_ADDR);
    int slot = step_slot(stepper_va, 1);
    /* A presentation hitch must not add catch-up time that fires an extra
     * physics step and visibly skips the interpolated car in an in-engine
     * cutscene: an outlier frame advances by the recent normal frame time
     * instead, preserving the interpolation phase.  A sustained change (FPS
     * limit switch) is adopted after a few frames. */
    if (g_fixed_step > 0.0f && sim_dt > 0.0f) {
        static float ema_dt;
        static int hitch_run;
        static uint32_t frame_no = 0xFFFFFFFFu;
        static float frame_dt;
        if (frame_no != g_frame) {
            frame_no = g_frame;
            if (ema_dt <= 0.0f) ema_dt = sim_dt;
            if (sim_dt > 2.5f * ema_dt) {
                if (++hitch_run > 3) { ema_dt = sim_dt; hitch_run = 0; frame_dt = sim_dt; }
                else frame_dt = ema_dt;
            } else {
                hitch_run = 0;
                ema_dt += (sim_dt - ema_dt) * 0.05f;
                frame_dt = sim_dt;
            }
        }
        sim_dt = frame_dt;
    }
    g_step[slot].acc += sim_dt;
    int n = (int)(g_step[slot].acc / g_fixed_step);
    if (n > 20) { n = 20; g_step[slot].acc = 0.0f; }
    else g_step[slot].acc -= (float)n * g_fixed_step;
    g_step[slot].n = n;
    g_step[slot].frame = g_frame;
    g_step[slot].steps += (uint32_t)n;
    if (n > 0 && g_stepframe_last != g_frame) { g_stepframe_last = g_frame; g_stepframes++; }
    setf(stepper_va + 4u, g_fixed_step);
    MEM32(stepper_va + 8u) = (uint32_t)n;
    return 1;
}

void i76_engine_set_far(int on) { engine_init(); g_in_far = on; }

float i76_engine_substep_dt(void) {
    engine_init();
    if (!g_engine_dt_fix) return memf(DT_ADDR);
    if (g_in_far) return memf(DT_ADDR);
    if (g_fixed_step > 0.0f) return g_ref_dt;
    float sim_dt = memf(SIM_DT_ADDR);
    float rate = 1.0f / 0.05f;
    int count = (int)(sim_dt * rate) + 1;
    if (count > 20) count = 20;
    return 2.0f * (sim_dt / (float)count);
}

/* ------------------------------------------------------ render interpolation */
typedef struct { float r[9]; float pad; double p[3]; } xform_t;

typedef struct {
    uint32_t obj;
    xform_t prev2, prev, cur, save, disp;
    float alpha;
    uint32_t stamp;
    int live, player;
} ient_t;
static ient_t g_ie[64];
static uint32_t g_tick_obj;
static xform_t g_tick_start;
static int g_swapped;

static void xf_read(uint32_t obj, xform_t *x) { memcpy(x, (void*)ADDR(obj + 0x18u), sizeof *x); }
static void xf_write(uint32_t obj, const xform_t *x) { memcpy((void*)ADDR(obj + 0x18u), x, sizeof *x); }
static float v3dot(const float *a, const float *b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }
static void v3norm(float *a) {
    float l = sqrtf(v3dot(a, a));
    if (l > 1e-12f) { a[0] /= l; a[1] /= l; a[2] /= l; }
}
static void xf_lerp(xform_t *o, const xform_t *a, const xform_t *b, float t) {
    float *rt = o->r, *up = o->r + 3, *fw = o->r + 6, d;
    for (int i = 0; i < 9; i++) o->r[i] = a->r[i] + (b->r[i] - a->r[i]) * t;
    for (int i = 0; i < 3; i++) o->p[i] = a->p[i] + (b->p[i] - a->p[i]) * (double)t;
    o->pad = b->pad;
    v3norm(fw);
    d = v3dot(up, fw); for (int i = 0; i < 3; i++) up[i] -= d * fw[i];
    v3norm(up);
    d = v3dot(rt, fw); for (int i = 0; i < 3; i++) rt[i] -= d * fw[i];
    d = v3dot(rt, up); for (int i = 0; i < 3; i++) rt[i] -= d * up[i];
    v3norm(rt);
}
static void xf_bspline(xform_t *o, const xform_t *a, const xform_t *b, const xform_t *c, float t) {
    float w0 = 0.5f * (1.0f - t) * (1.0f - t), w1 = 0.5f + t - t * t, w2 = 0.5f * t * t, d;
    float *rt = o->r, *up = o->r + 3, *fw = o->r + 6;
    for (int i = 0; i < 9; i++) o->r[i] = w0 * a->r[i] + w1 * b->r[i] + w2 * c->r[i];
    for (int i = 0; i < 3; i++) o->p[i] = w0 * a->p[i] + w1 * b->p[i] + w2 * c->p[i];
    o->pad = c->pad;
    v3norm(fw);
    d = v3dot(up, fw); for (int i = 0; i < 3; i++) up[i] -= d * fw[i];
    v3norm(up);
    d = v3dot(rt, fw); for (int i = 0; i < 3; i++) rt[i] -= d * fw[i];
    d = v3dot(rt, up); for (int i = 0; i < 3; i++) rt[i] -= d * up[i];
    v3norm(rt);
}
static double xf_dist2(const xform_t *a, const xform_t *b) {
    double x = a->p[0] - b->p[0], y = a->p[1] - b->p[1], z = a->p[2] - b->p[2];
    return x * x + y * y + z * z;
}
static int smooth_now(void) {
    uint32_t mode = MEM32(0x4C2720u);
    if (g_smooth == 2) return 1;
    if (g_smooth == 0) return 0;
    return !(mode == 0x00406AB0u || mode == 0x00407AD0u || mode == 0x00405B90u || mode == 0x004061B0u);
}
static ient_t *ient_update(uint32_t obj, const xform_t *s) {
    int slot = -1;
    for (int i = 0; i < 64; i++) {
        if (g_ie[i].obj == obj) { slot = i; break; }
        if (slot < 0 && (g_ie[i].obj == 0 || g_frame - g_ie[i].stamp > 60)) slot = i;
    }
    if (slot < 0) return NULL;
    ient_t *e = &g_ie[slot];
    if (e->obj == obj && e->stamp == g_frame) return e;
    xform_t now;
    xf_read(obj, &now);
    uint32_t veh = MEM32(obj + 0x70u);
    int st = veh ? step_slot(veh + 0x444u, 0) : -1;
    if (e->obj != obj || st < 0 || g_step[st].frame != g_frame) {
        e->prev2 = e->prev = now;
        e->alpha = 1.0f;
    } else {
        int n = g_step[st].n;
        if (n == 1) { e->prev2 = e->prev; e->prev = *s; }
        else if (n > 1) {
            xf_lerp(&e->prev2, s, &now, (float)(n - 2) / (float)n);
            xf_lerp(&e->prev, s, &now, (float)(n - 1) / (float)n);
        }
        e->alpha = g_step[st].acc / g_fixed_step;
        if (e->alpha < 0.0f) e->alpha = 0.0f;
        else if (e->alpha > 1.0f) e->alpha = 1.0f;
    }
    if (xf_dist2(&e->prev, &now) > 64.0 || xf_dist2(&e->prev2, &now) > 256.0)
        e->prev2 = e->prev = now;
    e->cur = now;
    e->obj = obj;
    e->stamp = g_frame;
    e->player = (MEM8(obj + 0x10u) & 0x10u) != 0;
    return e;
}
static void ient_disp(ient_t *e, xform_t *out) {
    if (smooth_now()) xf_bspline(out, &e->prev2, &e->prev, &e->cur, e->alpha);
    else xf_lerp(out, &e->prev, &e->cur, e->alpha);
}
static void mark_live(void) {
    for (int i = 0; i < 64; i++) g_ie[i].live = 0;
    uint32_t node = MEM32(0x54B204u);
    int guard = 0;
    while (node && guard++ < 8192) {
        uint32_t o = MEM32(node + 8u);
        if (o && MEM16(o + 8u) != 1) {
            for (int i = 0; i < 64; i++)
                if (g_ie[i].obj == o && g_ie[i].stamp == g_frame) g_ie[i].live = 1;
        }
        node = MEM32(node);
    }
}
static int swap_all_in(void) {
    if (!g_interp || g_swapped) return 0;
    mark_live();
    for (int i = 0; i < 64; i++) {
        ient_t *e = &g_ie[i];
        if (!e->live) continue;
        xf_read(e->obj, &e->save);
        ient_disp(e, &e->disp);
        xf_write(e->obj, &e->disp);
    }
    g_swapped = 1;
    return 1;
}
static void swap_all_out(void) {
    if (!g_swapped) return;
    for (int i = 0; i < 64; i++)
        if (g_ie[i].live) xf_write(g_ie[i].obj, &g_ie[i].save);
    g_swapped = 0;
}

void i76_tick_pre(uint32_t obj) {
    engine_init();
    if (!g_interp) return;
    g_tick_obj = obj;
    xf_read(obj, &g_tick_start);
}
void i76_tick_post(uint32_t obj) {
    engine_init();
    if (!g_interp) return;
    ient_update(obj, &g_tick_start);
    g_tick_obj = 0;
}
void i76_render_pre(void) {
    engine_init();
    if (!g_interp) return;
    swap_all_in();
}
void i76_render_post(void) { engine_init(); if (g_interp) swap_all_out(); }
static int g_cam_swapped;
int i76_cam_swap_in(void) {
    engine_init();
    if (!g_interp) return 0;
    return swap_all_in();
}
void i76_cam_swap_out(int sw) { if (sw) swap_all_out(); }
void i76_cam_pre(void) {
    engine_init();
    g_cam_swapped = 0;
    if (!g_interp) return;
    if (g_tick_obj) ient_update(g_tick_obj, &g_tick_start);
    g_cam_swapped = swap_all_in();
}
void i76_cam_post(void) {
    if (g_cam_swapped) { swap_all_out(); g_cam_swapped = 0; }
}

/* -------------------------------------------------------------- sound gates */
static int guest_strieq(uint32_t a, uint32_t b) {
    for (int i = 0; i < 128; i++) {
        int ca = MEM8(a + (uint32_t)i), cb = MEM8(b + (uint32_t)i);
        if (ca >= 'A' && ca <= 'Z') ca += 32;
        if (cb >= 'A' && cb <= 'Z') cb += 32;
        if (ca != cb) return 0;
        if (!ca) return 1;
    }
    return 1;
}
int i76_sound_gate(uint32_t name_va, uint32_t obj_va) {
    engine_init();
    if (!g_ratefix || g_tick20) return 1;
    uint32_t mgr = MEM32(0x524564u);
    if (!mgr) return 0;
    for (uint32_t e = MEM32(mgr + 0x1Cu); e; e = MEM32(e)) {
        if (MEM32(e + 0x5Cu) == obj_va && MEM32(e + 0x3Cu) == 2u &&
            guest_strieq(e + 4u, name_va))
            return 1;
    }
    return 0;
}
int i76_radar_gate(void) { engine_init(); return !g_ratefix || g_tick20; }
int i76_wmiss_gate(void) { engine_init(); return !g_ratefix || g_tick20; }

/* ------------------------------------------------------------------ flamers */
static int g_flame_dmg_ok;
void i76_flame_dmg_ok(int on) { g_flame_dmg_ok = on; }
int i76_flame_dmg_allowed(void) { return g_flame_dmg_ok; }

/* --------------------------------------------------------------- AI parity */
static int g_stockclk;
static double g_ai_tick = 0.015625, g_ai_frame;
static double ai_stock_frame_dt(double j, double F) {
    double d = g_ai_tick * (floor(j * F / g_ai_tick + 1e-9) - floor((j - 1.0) * F / g_ai_tick + 1e-9));
    return d < 0.001 ? 0.001 : d > 0.2 ? 0.2 : d;
}
static float ai_stock_dt_used(void) {
    double S = (double)g_fixed_step, t = (double)memf(SIM_TIME_ADDR), F = g_ai_frame > 0.0 ? g_ai_frame : S;
    double j = floor(t / F + 1e-3);
    return (float)(S * ai_stock_frame_dt(j, F) / ai_stock_frame_dt(j + 1.0, F));
}
float i76_ai_gain_rate(void) {
    engine_init();
    if (!g_ratefix) return memf(SIM_RATE_ADDR);
    return g_stockclk == 1 ? 1.0f / ai_stock_dt_used() : g_ref_rate;
}
float i76_ai_gain_dt(void) {
    engine_init();
    if (!g_ratefix) return memf(SIM_DT_ADDR);
    return g_stockclk ? ai_stock_dt_used() : g_ref_dt;
}

typedef struct { uint32_t key; uint32_t tick; int res; } aifire_t;
static aifire_t g_aifire[1024];
static aifire_t *aifire_find(uint32_t rec) {
    unsigned i = (unsigned)((rec >> 2) & 1023u);
    for (unsigned n = 0; n < 1024; n++, i = (i + 1) & 1023u) {
        if (g_aifire[i].key == rec) return &g_aifire[i];
        if (!g_aifire[i].key) return NULL;
    }
    return NULL;
}
int i76_aifire_should_call(uint32_t rec) {
    engine_init();
    if (!g_aifire_cache || !g_ai_fixes) return 1;
    if (!g_tickai) return 0;
    aifire_t *e = aifire_find(rec);
    if (e && e->tick == g_tickai_n) return 0;
    return 1;
}
int i76_aifire_result(uint32_t rec) {
    engine_init();
    if (!g_aifire_cache || !g_ai_fixes) return 0;
    aifire_t *e = aifire_find(rec);
    return (e && e->tick == g_tickai_n) ? e->res : 0;
}
void i76_aifire_store(uint32_t rec, int res) {
    engine_init();
    if (!g_aifire_cache || !g_ai_fixes) return;
    unsigned i = (unsigned)((rec >> 2) & 1023u);
    for (unsigned n = 0; n < 1024; n++, i = (i + 1) & 1023u) {
        if (g_aifire[i].key == rec || !g_aifire[i].key) {
            g_aifire[i].key = rec; g_aifire[i].tick = g_tickai_n; g_aifire[i].res = res;
            return;
        }
    }
}

int i76_ai_backaway_stamp(void) {
    engine_init();
    float t = memf(SIM_TIME_ADDR);
    return (int)lroundf(t * 20.0f);
}

/* AI handbrake turn held until one fixed step has seen it. */
static struct { uint32_t e; uint32_t stamp; float t; } g_skid_hb[64];
static uint32_t vehicle_steps(uint32_t e) {
    int k = step_slot(e + 0x444u, 0);
    return k < 0 ? g_stepframes : g_step[k].steps;
}
void i76_skid_hb_enter(uint32_t e) {
    engine_init();
    MEM32(e + 0xF0u) = 1u;
    int fr = -1;
    for (int k = 0; k < 64; k++) {
        if (g_skid_hb[k].e == e) { fr = k; break; }
        if (fr < 0 && !g_skid_hb[k].e) fr = k;
    }
    if (fr < 0) fr = (int)((e >> 4) & 63u);
    g_skid_hb[fr].e = e;
    g_skid_hb[fr].stamp = vehicle_steps(e);
    g_skid_hb[fr].t = memf(TIME_ADDR);
}
void i76_skid_hb_release(uint32_t e) {
    engine_init();
    int k;
    for (k = 0; k < 64; k++) if (g_skid_hb[k].e == e) break;
    if (k < 64) {
        if (g_skid_hb[k].stamp == vehicle_steps(e) && g_fixed_step > 0.0f &&
            memf(TIME_ADDR) - g_skid_hb[k].t < 0.2f)
            return;
        g_skid_hb[k].e = 0;
    }
    MEM32(e + 0xF0u) = 0u;
}

/* AI throttle ease per second, not per pass. */
typedef struct { uint32_t obj; float before, s; } ease_t;
static ease_t g_ease[64];
static double pow01(double b, double x) {
    double r = 1.0, f = b;
    for (int k = 0; k < 24; k++) { f = sqrt(f); x *= 2.0; if (x >= 1.0) { r *= f; x -= 1.0; } }
    return r;
}
void i76_ai_ease_pre(uint32_t obj) {
    engine_init();
    uint32_t e = obj ? MEM32(obj + 0x70u) : 0;
    float before = 0.0f, s = 0.0f;
    if (e) {
        before = memf(e + 0xE4u);
        uint32_t ai = MEM32(e + 0x108u);
        if (ai) s = memf(ai + 0xA81Cu);
    }
    int slot = -1;
    for (int i = 0; i < 64; i++) {
        if (g_ease[i].obj == obj) { slot = i; break; }
        if (slot < 0 && !g_ease[i].obj) slot = i;
    }
    if (slot < 0) slot = (int)((obj >> 4) & 63u);
    g_ease[slot].obj = obj; g_ease[slot].before = before; g_ease[slot].s = s;
}
void i76_ai_ease_post(uint32_t obj) {
    engine_init();
    uint32_t e = obj ? MEM32(obj + 0x70u) : 0;
    int slot = -1;
    for (int i = 0; i < 64; i++) if (g_ease[i].obj == obj) { slot = i; break; }
    if (!e || slot < 0) return;
    float s = g_ease[slot].s, dt = memf(DT_ADDR), T = 1.0f / g_ai_hz;
    if (s > 0.0f && s < 1.0f && dt > 0.0f && dt < T) {
        double se = 1.0 - pow01(1.0 - (double)s, (double)dt / (double)T);
        float after = memf(e + 0xE4u);
        setf(e + 0xE4u, g_ease[slot].before + (after - g_ease[slot].before) * (float)(se / (double)s));
    }
}

/* Radar missile turn scaled by dt x 20 (clamped or proportional form). */
void i76_radar_turn_pre(uint32_t esp) {
    engine_init();
    if (!g_ratefix) return;
    float a = fbits(MEM32(esp + 4u));
    float aa = a < 0.0f ? -a : a;
    int clamped = aa == memf(0x004BEC2Cu) || aa == memf(0x004BEC34u) || aa == memf(0x004BEC38u);
    MEM32(esp + 4u) = bitsf(a * (clamped ? g_turn_k : g_turn_g));
}

/* --------------------------------------------------------------- hazards */
static float g_haz_d0, g_haz_r0;
int i76_hazard_step_begin(void) {
    engine_init();
    g_haz_d0 = memf(SIM_DT_ADDR);
    g_haz_r0 = memf(SIM_RATE_ADDR);
    if (!g_ratefix) return 1;
    if (!g_tick20) return 0;
    float w = g_grid_win;
    if (w < g_haz_d0) w = g_haz_d0;
    if (w > 0.2f) w = 0.2f;
    setf(SIM_DT_ADDR, w);
    setf(SIM_RATE_ADDR, 1.0f / w);
    return 1;
}
void i76_hazard_step_end(void) {
    engine_init();
    if (!g_ratefix) return;
    setf(SIM_DT_ADDR, g_haz_d0);
    setf(SIM_RATE_ADDR, g_haz_r0);
}
int i76_canister_step_pre(uint32_t proj) {
    engine_init();
    uint32_t pd = MEM32(proj + 0x70u);
    if (!pd || MEM32(pd + 0x48u) == 0) return 1;   /* still flying: dt-driven */
    if (!i76_hazard_step_begin()) return 0;
    return 2;
}


/* --------------------------------------------------------- collision timing */
static int g_in_coll_pass;

static int g_coll_dup;
static float g_coll_sim_dt(void) { return memf(SIM_DT_ADDR); }
float i76_coll_dt(void) {
    engine_init();
    float d = g_coll_sim_dt();
    if (!g_coll_window) return d;
    return (g_fixed_step > d) ? g_fixed_step : d;
}
float i76_coll_accept_dt(void) {
    engine_init();
    float d = g_coll_sim_dt();
    if (!g_coll_window || !g_in_coll_pass || g_fixed_step <= 0.0f) return d;
    return (g_fixed_step > d) ? g_fixed_step : d;
}
void i76_coll_pass_enter(void) { g_in_coll_pass = 1; }
void i76_coll_pass_leave(void) { g_in_coll_pass = 0; g_coll_dup = 0; }
int i76_coll_dup(void) { return g_coll_dup; }

typedef struct { uint32_t a, b; uint32_t frame; double pa[3], pb[3]; } collpair_t;
static collpair_t g_collpair[64];
static uint32_t g_shapes_ra, g_shapes_rb;
void i76_coll_shapes_pre(uint32_t esp) {
    engine_init();
    g_shapes_ra = MEM32(esp);
    g_shapes_rb = MEM32(esp + 4u);
}
static int coll_body_unmoved(uint32_t obj, const double *snap) {
    if (!obj) return 0;
    if (MEM32(obj + 0x6Cu) == 1u) {
        uint32_t ent = MEM32(obj + 0x70u);
        if (!ent) return 0;
        int s = step_slot(ent + 0x444u, 0);
        return s >= 0 && g_step[s].frame == g_frame - 1u && g_step[s].n == 0;
    }
    return memcmp((void*)ADDR(obj + 0x40u), snap, 24) == 0;
}
void i76_coll_shapes_post(int r) {
    engine_init();
    g_coll_dup = 0;
    if (!r || !g_coll_dedupe || g_fixed_step <= 0.0f) return;
    uint32_t a = g_shapes_ra ? MEM32(g_shapes_ra) : 0;
    uint32_t b = g_shapes_rb ? MEM32(g_shapes_rb) : 0;
    if (!a || !b) return;
    if (a > b) { uint32_t t = a; a = b; b = t; }
    int slot = 0, found = 0;
    uint32_t oldest = 0xFFFFFFFFu;
    for (int i = 0; i < 64; i++) {
        if (g_collpair[i].a == a && g_collpair[i].b == b) { slot = i; found = 1; break; }
        if (g_collpair[i].frame < oldest) { oldest = g_collpair[i].frame; slot = i; }
    }
    if (found && g_collpair[slot].frame == g_frame - 1u &&
        coll_body_unmoved(a, g_collpair[slot].pa) &&
        coll_body_unmoved(b, g_collpair[slot].pb))
        g_coll_dup = 1;
    g_collpair[slot].a = a; g_collpair[slot].b = b; g_collpair[slot].frame = g_frame;
    memcpy(g_collpair[slot].pa, (void*)ADDR(a + 0x40u), 24);
    memcpy(g_collpair[slot].pb, (void*)ADDR(b + 0x40u), 24);
}

/* ------------------------------------------------------- visual detail setup */
static float g_terrain_lod = 8.0f, g_terrain_tex = 8.0f;
static uint32_t g_vertex_limit = 28000u;
static uint32_t g_clutter_table = 0, g_clutter_end = 0, g_clutter_pool = 0x5A550u * 8u;
static uint32_t g_road_pool = 0x1F400u;
static float g_hud_inv_k = 1.0f;
static int g_hud_side_anchor;

static uint32_t g_terrain_lod_a_bits(uint32_t stock_bits) {
    float v = fbits(stock_bits) * g_terrain_lod;
    return bitsf(v);
}
static uint32_t g_terrain_lod_b_bits(uint32_t stock_bits) {
    float v = fbits(stock_bits) / g_terrain_lod;
    return bitsf(v);
}
uint32_t i76_terrain_lod_a(uint32_t b) { engine_init(); return g_terrain_lod_a_bits(b); }
uint32_t i76_terrain_lod_b(uint32_t b) { engine_init(); return g_terrain_lod_b_bits(b); }
uint32_t i76_terrain_tex_mul5(void) {
    engine_init();
    long v = lround(5.0 * (double)g_terrain_tex);
    if (v < 1) v = 1;
    return (uint32_t)v;
}
int i76_terrain_vertex_over(void) {
    engine_init();
    return MEM32(0x6442ECu) > g_vertex_limit;
}
uint32_t i76_clutter_table_start(void) { return g_clutter_table ? g_clutter_table + 4u : 0x004F7194u; }
uint32_t i76_clutter_table_end(void) { return g_clutter_end ? g_clutter_end : 0x004F71DCu; }
uint32_t i76_clutter_pool_size(void) { return g_clutter_pool; }
uint32_t i76_road_pool_size(void) { return g_road_pool; }
int i76_clutter_pool_full(void) {
    uint32_t used = MEM32(0x6543C0u) - MEM32(0x654398u);
    return used > g_clutter_pool - 0x5A550u;
}
int i76_road_node_overflow(uint32_t ecx) {
    if (ecx > 0xC000u - 12u) return 1;
    uint32_t off = MEM32(0x6543B8u) - MEM32(0x6543BCu);
    return off > g_road_pool - 16u;
}

/* HUD sprite squeeze in widescreen: the 2D HUD quads were authored for 4:3
 * and are drawn into the wider frame, then stretched by the presenter. */
extern float i76_hud_inv_k(void);
extern float i76_hud_aspect(void);
void i76_hud_gauge_pre(void) { g_hud_side_anchor = 1; }
void i76_hud_gauge_post(void) { g_hud_side_anchor = 0; }
void i76_hud_rect_pre(uint32_t esp) {
    engine_init();
    float inv = i76_hud_inv_k();
    if (inv >= 0.999f) return;
    uint32_t dest = MEM32(esp);
    int32_t x0 = (int32_t)MEM32(esp + 8u), x1 = (int32_t)MEM32(esp + 16u);
    int32_t lo = x0 < x1 ? x0 : x1, hi = x0 > x1 ? x0 : x1;
    float a = 0.5f * ((float)lo + (float)hi);
    if (g_hud_side_anchor) {
        float w = dest ? (float)((int)MEM32(dest + 0x24u) - (int)MEM32(dest + 0x1Cu) + 1) : 640.0f;
        float c = a;
        a = (c < w / 3.0f) ? 0.0f : (c > 2.0f * w / 3.0f) ? w : 0.5f * w;
    }
    MEM32(esp + 8u) = (uint32_t)(int32_t)lroundf(a + ((float)x0 - a) * inv);
    MEM32(esp + 16u) = (uint32_t)(int32_t)lroundf(a + ((float)x1 - a) * inv);
}
void i76_hud_quad_pre(uint32_t cam, uint32_t v, uint32_t n) {
    engine_init();
    if (n != 4u || !v) return;
    float inv = i76_hud_inv_k();
    if (inv >= 0.999f) return;
    float xmin = fbits(MEM32(v)), xmax = xmin;
    for (int i = 1; i < 4; i++) {
        float x = fbits(MEM32(v + (uint32_t)i * 24u));
        if (x < xmin) xmin = x;
        if (x > xmax) xmax = x;
    }
    float a = 0.5f * (xmin + xmax);
    if (g_hud_side_anchor) {
        uint32_t scr = MEM32(cam + 0x3Cu);
        float w = scr ? (float)((int)MEM32(scr + 0x24u) - (int)MEM32(scr + 0x1Cu) + 1) : 640.0f;
        float c = a;
        a = (c < w / 3.0f) ? 0.0f : (c > 2.0f * w / 3.0f) ? w : 0.5f * w;
    }
    for (int i = 0; i < 4; i++) {
        uint32_t p = v + (uint32_t)i * 24u;
        float x = fbits(MEM32(p));
        MEM32(p) = bitsf(a + (x - a) * inv);
    }
}

/* Called from i76_display_setup: apply the detail-distance preset defaults
 * (overridable with the reference environment variable names). */
void i76_engine_detail_setup(void) {
    engine_init();
    /* terrain shape detail (quadtree split distance / height-error threshold) */
    g_terrain_lod = env_float("I76_TERRAIN_LOD", 8.0f);
    if (g_terrain_lod < 1.0f || g_terrain_lod > 256.0f) g_terrain_lod = 8.0f;
    g_terrain_tex = env_float("I76_TERRAIN_TEX", 8.0f);
    if (g_terrain_tex < 1.0f || g_terrain_tex > 32.0f) g_terrain_tex = 8.0f;
    float obj = env_float("I76_OBJECT_LOD", 8.0f);
    if (obj < 1.0f || obj > 16.0f) obj = 8.0f;
    setf(0x004BDF94u, 1.0f / obj);
    float sh = env_float("I76_SHADOW_DIST", 4.0f);
    if (sh < 1.0f || sh > 16.0f) sh = 4.0f;
    setf(0x004BDFA0u, 50.0f * sh);
    float rt = env_float("I76_ROAD_TEX", 8.0f);
    if (rt < 1.0f || rt > 16.0f) rt = 8.0f;
    setf(0x004BE7BCu, 60.0f * rt);
    float rd = env_float("I76_ROAD_DIST", 1500.0f);
    if (rd < 450.0f || rd > 3000.0f) rd = 1500.0f;
    setf(0x004BE7B8u, rd);
    g_road_pool = 0x1F400u * (rd > 450.0f ? 16u : 1u);
    int vlim = (int)env_float("I76_TERRAIN_VLIMIT", 28000.0f);
    if (vlim < 1000 || vlim > 32000) vlim = 28000;
    g_vertex_limit = (uint32_t)vlim;

    /* ground clutter: build a wider offset table, scale the rise limit and
     * enlarge the record pool so far bushes cannot overflow it. */
    float cd = env_float("I76_CLUTTER_DIST", 300.0f);
    if (cd < 120.0f || cd > 2500.0f) cd = 300.0f;
    setf(0x004BE0D0u, cd);
    double rise = 5.0 * (double)cd / 120.0;
    float rise_env = env_float("I76_CLUTTER_RISE", -1.0f);
    if (rise_env >= 0.0f && rise_env <= 100.0f) rise = rise_env;
    memcpy((void*)ADDR(0x004BE0C8u), &rise, sizeof rise);
    int R = (int)ceil(cd / 100.0);
    if (R < 1) R = 1;
    if (R > 12) R = 12;                   /* 25x25 cells = 2.4 km span cap */
    int n = (2 * R + 1) * (2 * R + 1);
    uint32_t tbl = hle_va(hle_alloc((uint32_t)(4 + n * 8)));
    typedef struct { int i, j; } cell_t;
    cell_t cells[25 * 25];
    int nc = 0;
    for (int i = -R; i <= R; i++)
        for (int j = -R; j <= R; j++) {
            if (i * i + j * j > (R + 1) * (R + 1)) continue;
            cells[nc].i = i; cells[nc].j = j; nc++;
        }
    /* nearest first (simple insertion sort) */
    for (int a = 1; a < nc; a++) {
        cell_t key = cells[a];
        int dk = key.i * key.i + key.j * key.j, b = a - 1;
        while (b >= 0 && cells[b].i * cells[b].i + cells[b].j * cells[b].j > dk) {
            cells[b + 1] = cells[b]; b--;
        }
        cells[b + 1] = key;
    }
    for (int k = 0; k < nc; k++) {
        float dx = 100.0f * (float)cells[k].i, dz = 100.0f * (float)cells[k].j;
        MEM32(tbl + (uint32_t)k * 8u) = bitsf(dx);
        MEM32(tbl + (uint32_t)k * 8u + 4u) = bitsf(dz);
    }
    g_clutter_table = tbl;
    g_clutter_end = tbl + 4u + (uint32_t)nc * 8u;
    g_clutter_pool = 0x5A550u * (cd > 1200.0f ? 32u : cd > 600.0f ? 16u : 8u);

    float k = 0.75f * i76_hud_aspect();
    if (env_flag("I76_HUD_SQUEEZE", 1) && k > 1.0f) g_hud_inv_k = 1.0f / k;
    else g_hud_inv_k = 1.0f;
    fprintf(stderr, "[detail] terrain lod x%.1f tex x%.1f object x%.1f shadow %.0f m road tex %.0f m road %.0f m clutter %.0f m (%d cells) pool %u KB\n",
            g_terrain_lod, g_terrain_tex, obj, 50.0f * sh, 60.0f * rt, rd, cd, nc, g_clutter_pool >> 10);
}
float i76_hud_inv_k(void) {
    engine_init();
    if (!g_hud_inv_k) {
        float k = 0.75f * i76_hud_aspect();
        g_hud_inv_k = (env_flag("I76_HUD_SQUEEZE", 1) && k > 1.0f) ? 1.0f / k : 1.0f;
    }
    return g_hud_inv_k;
}

/* The CB "poetry" animation (zcbh3101/3102 hand with radio) is part of the
 * 2D instrument overlay, which stock draws only in the 2D dash view (F1
 * again).  Draw the same bottom-centred sprite over the 3D cockpit while
 * the player's CB line is active, so pressing C lifts the hand there too. */
void i76_poetry_hand_3d(uint32_t camera) {
    engine_init();
    if (!camera) return;
    if (!MEM8(0x654B88u)) return;        /* 2D dash overlay draws it itself */
    if (MEM32(0x54AC68u)) return;        /* GOSTPIT overlay path draws it */
    if (!MEM32(0x4C2724u) || MEM32(0x4C2728u) != 0u) return;
    if (!MEM32(0x54A2E4u)) return;       /* animation not active */
    uint32_t disp = MEM32(camera + 0x3Cu);
    if (!disp) return;
    uint32_t rect = disp + 0x1Cu;
    int W = (int)MEM32(rect + 8u) - (int)MEM32(rect) + 1;
    int H = (int)MEM32(rect + 12u) - (int)MEM32(rect + 4u) + 1;
    if (W <= 0 || H <= 0) return;
    int iw = (int)MEM32(0x54ABF8u);
    int ih = (int)((int32_t)(MEM32(0x54ABFCu) << 3) >> 3);
    if (iw <= 0 || ih <= 0 || iw > W || ih > H) return;
    uint32_t x = (uint32_t)((W >> 1) - (iw >> 1));
    uint32_t y = (uint32_t)(H - ih);
    uint32_t a[7] = { camera, 0x0054ABF8u, x, y, 0u, 0u, 5u };
    hle_call_guest(0x0045B450u, 7, a);
}

/* ------------------------------------------------------------------ terrain
 * The terrain setup (0x4929B0) builds the view's ground footprint as the
 * convex hull of five points in sample space: the eye and the four far-plane
 * corners (or their projection onto y = 0 when all are at/below it).  The
 * stock angle-sorted gift wrap (0x492DA1..0x492F38) drops a hull vertex on
 * near-degenerate point sets -- common with the B weapon zoom's narrow FOV,
 * where all four far corners cluster along one ray -- and the resulting hull
 * misses the ground around the car.  The quadtree then culls every near node
 * and the terrain disappears for a frame, showing the blue sky/background.
 * Rebuild the same five points with a monotone chain in doubles and write the
 * planes in the exe's format (normals facing the centroid). */
static double hull_cross(const double *o, const double *a, const double *b) {
    return (a[0] - o[0]) * (b[1] - o[1]) - (a[1] - o[1]) * (b[0] - o[0]);
}
static double memd(uint32_t va) {
    double v; memcpy(&v, (void*)ADDR(va), 8); return v;
}
static void setd(uint32_t va, double v) {
    memcpy((void*)ADDR(va), &v, 8);
}
void i76_terrain_hull_fix(uint32_t camera, int ok) {
    engine_init();
    if (!camera || !ok) return;
    if (!env_flag("I76_TERRAIN_HULL_FIX", 1)) return;
    double s = (double)memf(0x6442C4u);
    double P[5][2], H[12][2];
    double ex = memd(camera + 0x160u), ey = memd(camera + 0x168u), ez = memd(camera + 0x170u);
    int i, j, n = 0, k = 0, t, below = 1;
    for (i = 0; i < 4; i++)
        if (memd(camera + 0x178u + 0x18u * (uint32_t)i + 8u) > 0.0) below = 0;
    P[n][0] = s * ex; P[n][1] = s * ez; n++;
    for (i = 0; i < 4; i++) {
        uint32_t c = camera + 0x178u + 0x18u * (uint32_t)i;
        double cx = memd(c), cy = memd(c + 8u), cz = memd(c + 16u);
        if (below) {
            double dn = ey - cy;
            if (dn == 0.0) return;
            double f = cy / dn;
            cx = cx + f * (cx - ex);
            cz = cz + f * (cz - ez);
        }
        P[n][0] = s * cx; P[n][1] = s * cz; n++;
    }
    for (i = 0; i < n; i++)
        if (!isfinite(P[i][0]) || !isfinite(P[i][1]) ||
            P[i][0] > 1e7 || P[i][0] < -1e7 || P[i][1] > 1e7 || P[i][1] < -1e7)
            return;
    for (i = 1; i < n; i++) {                   /* sort by x, then z */
        double a = P[i][0], b = P[i][1];
        for (j = i - 1; j >= 0 && (P[j][0] > a || (P[j][0] == a && P[j][1] > b)); j--) {
            P[j + 1][0] = P[j][0]; P[j + 1][1] = P[j][1];
        }
        P[j + 1][0] = a; P[j + 1][1] = b;
    }
    for (i = 0; i < n; i++) {                   /* Andrew's monotone chain */
        while (k >= 2 && hull_cross(H[k - 2], H[k - 1], P[i]) <= 1e-9) k--;
        H[k][0] = P[i][0]; H[k][1] = P[i][1]; k++;
    }
    for (i = n - 2, t = k + 1; i >= 0; i--) {
        while (k >= t && hull_cross(H[k - 2], H[k - 1], P[i]) <= 1e-9) k--;
        H[k][0] = P[i][0]; H[k][1] = P[i][1]; k++;
    }
    k--;
    if (k < 3 || k > 5) return;
    double gx = 0.0, gz = 0.0;
    for (i = 0; i < k; i++) { gx += H[i][0]; gz += H[i][1]; }
    gx /= k; gz /= k;
    for (i = 0; i < k; i++) {
        const double *a = H[i], *b = H[(i + 1) % k];
        double nx = -(b[1] - a[1]), nz = b[0] - a[0], len = sqrt(nx * nx + nz * nz), d;
        if (len <= 0.0) return;
        nx /= len; nz /= len;
        d = -(nx * a[0] + nz * a[1]);
        if (nx * gx + nz * gz + d < 0.0) { nx = -nx; nz = -nz; d = -d; }
        uint32_t q = 0x644308u + 0x18u * (uint32_t)i;
        setf(q, (float)nx); setf(q + 4u, 0.0f); setf(q + 8u, (float)nz); setd(q + 0x10u, d);
    }
    MEM32(0x6442F0u) = (uint32_t)k;
}
