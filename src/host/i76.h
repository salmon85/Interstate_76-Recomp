/* i76.h - what the Interstate '76 host's files share. */
#pragma once
#include <stdint.h>
#include "win32hle.h"
#include "pe_loader.h"
#include "recomp_target.h"

#define I76_MAX_MODULES 8

typedef struct {
    const char *file;        /* its name: I76SHELL.DLL */
    const char *path;        /* where in the game folder */
    pe_image    img;
    int         is_exe;
    int         on_demand;   /* loaded with LoadLibrary (I76SHELL, ZDX5DRAW) */
    int         refs;
    int         state;       /* 0 not attached, 1 attaching, 2 attached */
    int         missing;     /* imports from a module of the game this build has not lifted */
} i76_module;

extern i76_module g_i76_mod[I76_MAX_MODULES];
extern int g_i76_nmod, g_i76_stubs, i76_verbose, i76_headless, i76_frames;

/* loader.c */
int  i76_load(const char *game);
int  i76_attach(i76_module *m);
int  i76_attach_dlls(void);
i76_module *i76_module_named(const char *dll);
i76_module *i76_module_at(uint32_t base);
i76_module *i76_exe(void);
uint32_t i76_export(const char *dll, const char *name);
uint32_t i76_export_of(const i76_module *m, const char *name, uint32_t ordinal);
uint32_t i76_load_library(const char *name);
int  i76_free_library(uint32_t base);
uint32_t i76_data_import(const char *name);      /* msvcrt.c: guest VA of a data import, or 0 */

/* msvcrt.c */
void i76_msvcrt_init(const char *cmdline);
extern const win32hle_shim i76_msvcrt_shims[];
extern const win32hle_shim i76_shims[];
extern const win32hle_shim i76_mci_shims[];
extern const win32hle_shim i76_smack_shims[];

/* mci.c */
void i76_mci_init(const char *game, const char *cue);
/* keys.c: SDL scancode hook installed as hle_screen_key_hook */
int i76_key_hook(int sdl_scancode, int down);

/* temporary debug hook the lifted code can call (I76_DBG=1) */
void i76_dbg(int id, unsigned a, unsigned b, unsigned c);
/* T12->T13 wheel record sync patch call (run_lift.py PATCHES 0x010248BB) */
void i76_sync_wheel_records(void);


/* engine.c: frame-rate parity, fixed physics step, interpolation, AI and detail setup */
void i76_engine_frame_after(void);
int  i76_stepper_begin(uint32_t stepper_va);
void i76_engine_set_far(int on);
float i76_engine_substep_dt(void);
void i76_tick_pre(uint32_t obj);
void i76_tick_post(uint32_t obj);
void i76_render_pre(void);
void i76_render_post(void);
void i76_cam_pre(void);
void i76_cam_post(void);
void i76_poetry_hand_3d(uint32_t camera);
void i76_terrain_hull_fix(uint32_t camera, int ok);
int  i76_cam_swap_in(void);
void i76_cam_swap_out(int sw);
int  i76_tick20(void);
int  i76_tickai(void);
float i76_rate_cloud_u(void);
float i76_rate_cloud_v(void);
float i76_rate_cam(void);
float i76_rate_zoom(void);
float i76_rate_thr_up(void);
float i76_rate_thr_dn(void);
float i76_step20_dt(void);
float i76_smoke_t(void);
int  i76_sound_gate(uint32_t name_va, uint32_t obj_va);
int  i76_radar_gate(void);
int  i76_wmiss_gate(void);
void i76_flame_dmg_ok(int on);
int  i76_flame_dmg_allowed(void);
float i76_ai_gain_rate(void);
float i76_ai_gain_dt(void);
int  i76_aifire_should_call(uint32_t rec);
int  i76_aifire_result(uint32_t rec);
void i76_aifire_store(uint32_t rec, int res);
int  i76_ai_backaway_stamp(void);
void i76_skid_hb_enter(uint32_t e);
void i76_skid_hb_release(uint32_t e);
void i76_ai_ease_pre(uint32_t obj);
void i76_ai_ease_post(uint32_t obj);
void i76_radar_turn_pre(uint32_t esp);
int  i76_hazard_step_begin(void);
void i76_hazard_step_end(void);
int  i76_canister_step_pre(uint32_t proj);
uint32_t i76_terrain_lod_a(uint32_t b);
uint32_t i76_terrain_lod_b(uint32_t b);
uint32_t i76_terrain_tex_mul5(void);
int  i76_terrain_vertex_over(void);
uint32_t i76_clutter_table_start(void);
uint32_t i76_clutter_table_end(void);
uint32_t i76_clutter_pool_size(void);
uint32_t i76_road_pool_size(void);
int  i76_clutter_pool_full(void);
int  i76_road_node_overflow(uint32_t ecx);
void i76_hud_gauge_pre(void);
void i76_hud_gauge_post(void);
void i76_hud_quad_pre(uint32_t cam, uint32_t v, uint32_t n);
void i76_hud_rect_pre(uint32_t esp);
float i76_coll_dt(void);
float i76_coll_accept_dt(void);
void i76_coll_pass_enter(void);
void i76_coll_pass_leave(void);
int i76_coll_dup(void);
void i76_coll_shapes_pre(uint32_t esp);
void i76_coll_shapes_post(int r);
void i76_engine_detail_setup(void);
float i76_hud_inv_k(void);

/* screen size etc. */
extern const char *i76_shot;
