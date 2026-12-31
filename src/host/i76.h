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
void i76_msvcrt_init(void);
extern const win32hle_shim i76_msvcrt_shims[];
extern const win32hle_shim i76_shims[];
extern const win32hle_shim i76_mci_shims[];
extern const win32hle_shim i76_smack_shims[];

/* mci.c */
void i76_mci_init(const char *cue);
/* keys.c: SDL scancode hook installed as hle_screen_key_hook */
int i76_key_hook(int sdl_scancode, int down);

/* temporary debug hook the lifted code can call (I76_DBG=1) */
void i76_dbg(int id, unsigned a, unsigned b, unsigned c);
/* T12->T13 wheel record sync patch call (run_lift.py PATCHES 0x010248BB) */
void i76_sync_wheel_records(void);

/* screen size etc. */
extern const char *i76_shot;
