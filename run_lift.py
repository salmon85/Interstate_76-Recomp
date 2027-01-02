#!/usr/bin/env python3
"""Interstate '76 lift driver: every module's catalog -> one folder of C.

Drives pcrecomp's shared `tools/lift/generate.py` + `lift32`, in the shape of
cncr-recomp's run_lift.py, over the modules of tools/gen/modules.py:
I76.EXE (Nitro Pack 1998 build), I76SHELL.DLL, STRLKUP.DLL and ZDX5DRAW.DLL,
each DLL rebased to a base of its own. Every function is lifted at its own
base, so its name (`sub_<va>`) is unique across modules, and they share one
dispatch table: a call through an import slot is `RECOMP_ICALL(MEM32(slot))`,
so once the host binds a slot to another module's export, the call finds that
module's lifted function.

    python3 run_lift.py --work work/analysis --out src/recomp/gen
    python3 run_lift.py --work work/analysis --out src/recomp/gen --modules game
"""
import argparse
import filecmp
import hashlib
import json
import os
import re
import shutil
import struct
import sys
import time

_HERE = os.path.dirname(os.path.abspath(__file__))


def _pcrecomp():
    if os.environ.get('PCRECOMP'):
        return os.environ['PCRECOMP']
    d = os.path.join(_HERE, 'pcrecomp')
    if os.path.isdir(os.path.join(d, 'tools', 'lift')):
        return d
    sys.exit('no pcrecomp: set PCRECOMP or put the toolkit in ./pcrecomp')


_TOOLS = os.path.join(_pcrecomp(), 'tools')
sys.path.insert(0, os.path.join(_TOOLS, 'lift'))
sys.path.insert(0, os.path.join(_TOOLS, 'pe'))
sys.path.insert(0, os.path.join(_TOOLS, 'cpp'))
sys.path.insert(0, os.path.join(_HERE, 'tools', 'gen'))

import pefile                                              # noqa: E402
from capstone import Cs, CS_ARCH_X86, CS_MODE_32          # noqa: E402
import eh32                                                # noqa: E402
from generate import (EXTENT_REACH, find_splits, true_extent,  # noqa: E402
                      linear_disassemble_function, lift_function_linear, write_chunk)
from lift32 import Lifter                                  # noqa: E402
from modules import MODULES, ON_DEMAND                     # noqa: E402
from pe_analyze import analyze_pe, build_iat_map           # noqa: E402

TITLE = "Interstate '76"

# Exports whose body is the host's: module -> {export name: C function}.
HOOK_EXPORTS = {}

# Functions whose body is the host's: module -> {address: C function}.
HOOK_FUNCTIONS = {}

# Functions per .c file, and no file over this many bytes of C.
CHUNK = {}
MAX_FILE_BYTES = 8 << 20

BIG_FUNCTION_LINES = {}
BIG_FUNCTION_LINES_DEFAULT = 10000
HOT_FUNCTIONS = {}

# Remaster patches: C emitted after one instruction, by module (va -> C).
# These are the bring-up trace hooks (host i76_dbg(), silent unless
# I76_DBG=1) so a re-lift keeps them: proc1 = VCF parse callback 0x01001800,
# proc2 = add shell vehicle 0x0102D650, proc3 = 0x01007310, proc4 = 0x01001A90
# (commit working vehicles -> block), proc5 = 0x010147A0, proc6 = 0x010145F0
# (session screen 1), proc7 = C00F screen proc 0x01003E70.
_DBG = '{ extern void i76_dbg(int, unsigned, unsigned, unsigned); i76_dbg(%d, MEM32(0x10581DC), MEM32(0x10CC4F8), 0); }'
PATCHES = {
    'game': {
        0x0040E97A: '{ extern void i76_dbg(int, unsigned, unsigned, unsigned); i76_dbg(11, ecx, MEM32(0x5DCEA0), 0); }',
        0x004024DE: '{ extern void i76_dbg(int, unsigned, unsigned, unsigned); i76_dbg(37, eax, MEM32(0x5DCEA0), MEM32(0x541030)); }',
        0x0047123C: '{ extern void i76_dbg(int, unsigned, unsigned, unsigned); i76_dbg(38, eax, MEM32(0x5DCEA0), 0); }',
        0x0045318C: '{ extern void i76_dbg(int, unsigned, unsigned, unsigned); i76_dbg(40, MEM32(0x540FFC), MEM32(0x5A7E74), MEM32(0x541030)); }',
        0x004531A8: '{ extern void i76_dbg(int, unsigned, unsigned, unsigned); i76_dbg(41, MEM32(0x540FFC), MEM32(0x5A7E74), 0); }',
        0x0045323D: '{ extern void i76_dbg(int, unsigned, unsigned, unsigned); i76_dbg(42, MEM32(0x541004), MEM32(0x5A7E74), 0); }',
        0x0049C920: '{ extern void i76_dbg(int, unsigned, unsigned, unsigned); i76_dbg(43, MEM32(0x5A7E10), MEM32(0x5A7E74), MEM32(0x4FE428)); }',
        0x0049CA10: '{ extern void i76_dbg(int, unsigned, unsigned, unsigned); i76_dbg(44, MEM32(0x4FE428), MEM32(0x5A7E10), 0); }',
        0x00451191: '{ extern void i76_dbg(int, unsigned, unsigned, unsigned); i76_dbg(48, eax, edx, ebp); }',
        0x004512CA: '{ extern void i76_dbg(int, unsigned, unsigned, unsigned); i76_dbg(51, MEM32(esp + 0x14), MEM32(esp + 0x18), 0); }',
        0x004512F1: '{ extern void i76_dbg(int, unsigned, unsigned, unsigned); extern void i76_dbg_str(int, const char *); i76_dbg(49, eax, 0, 0); i76_dbg_str(49, (const char *)ADDR(esp + 0x10)); }',
        0x00451341: '{ extern void i76_dbg(int, unsigned, unsigned, unsigned); i76_dbg(50, eax, 0, 0); }',
        0x00454153: '{ extern void i76_dbg(int, unsigned, unsigned, unsigned); i76_dbg(52, eax, MEM16(0x541060), 0); }',
        0x00454C54: '{ extern void i76_dbg(int, unsigned, unsigned, unsigned); i76_dbg(53, eax, MEM16(0x541028), 0); }',
        0x0045614A: '{ extern void i76_dbg(int, unsigned, unsigned, unsigned); i76_dbg(54, eax, MEM16(0x541064), MEM16(0x541028)); }',
        0x0045611D: '{ extern void i76_dbg(int, unsigned, unsigned, unsigned); i76_dbg(56, eax, ecx, MEM32(0x5DD370)); }',
        0x00417A13: '{ extern void i76_dbg(int, unsigned, unsigned, unsigned); i76_dbg(57, MEM32(esp + 0x14), MEM32(esp + 0x10), MEM32(esp + 0x18)); }',
        0x0040F44F: '{ extern void i76_dbg(int, unsigned, unsigned, unsigned); i76_dbg(60, eax, edi, esi); }',
        0x0040F45B: '{ extern void i76_dbg(int, unsigned, unsigned, unsigned); i76_dbg(63, MEM32(ecx), MEM32(ecx + 4), ecx); }',
        0x0040F752: '{ extern void i76_dbg(int, unsigned, unsigned, unsigned); i76_dbg(64, MEM32(ecx), MEM32(ecx + 4), ecx); }',
        0x0040F730: '{ extern void i76_dbg(int, unsigned, unsigned, unsigned); i76_dbg(61, eax, edi, esi); }',
        0x0040F719: '{ extern void i76_dbg(int, unsigned, unsigned, unsigned); i76_dbg(62, MEM32(esi), edi, esi); }',
        0x0040F445: '{ extern void i76_dbg(int, unsigned, unsigned, unsigned); i76_dbg(58, MEM32(esp + 4), MEM32(MEM32(esp + 4)), edi); }',
        0x0040F726: '{ extern void i76_dbg(int, unsigned, unsigned, unsigned); i76_dbg(59, MEM32(esp + 4), MEM32(MEM32(esp + 4)), edi); }',
        0x00417B60: '{ extern void i76_dbg(int, unsigned, unsigned, unsigned); i76_dbg(55, MEM32(esp + 8), MEM32(esp + 0xC), MEM32(esp + 0x10)); }',
        0x0044B1C4: '{ extern void i76_dbg(int, unsigned, unsigned, unsigned); extern void i76_dbg_str(int, const char *); i76_dbg(70, MEM32(esp + 0x18), MEM32(esp + 0x10), MEM32(esp + 0x24)); i76_dbg_str(70, (const char *)ADDR(MEM32(esp + 0x14))); }',
        0x0044B258: '{ extern void i76_dbg(int, unsigned, unsigned, unsigned); extern void i76_dbg_str(int, const char *); i76_dbg(71, MEM32(esp + 0x18), MEM32(esp + 0x10), MEM32(esp + 0x28)); i76_dbg_str(71, (const char *)ADDR(MEM32(esp + 0x14))); }',
        0x0044A58C: '{ extern void i76_dbg(int, unsigned, unsigned, unsigned); extern void i76_dbg_str(int, const char *); i76_dbg(72, esi, MEM32(esi + 0x14), MEM32(esi + 0x20)); i76_dbg_str(72, (const char *)ADDR(esi)); }',
        0x0044DB09: '{ extern void i76_dbg(int, unsigned, unsigned, unsigned); i76_dbg(73, eax, edi, esi); }',
        0x0044DB85: '{ extern void i76_dbg(int, unsigned, unsigned, unsigned); i76_dbg(74, eax, ecx, edx); }',
        # Widescreen Hor+: widen the fixed 90-degree view pushes (and the
        # hood view's 120 degrees) for the current render aspect.
        0x00405A00: '{ extern uint32_t i76_fov_bits(uint32_t); MEM32(esp) = i76_fov_bits(0x3FC90FDAu); }',
        0x004069E3: '{ extern uint32_t i76_fov_bits(uint32_t); MEM32(esp) = i76_fov_bits(0x3FC90FDAu); }',
        0x00406EB8: '{ extern uint32_t i76_fov_bits(uint32_t); MEM32(esp) = i76_fov_bits(0x3FC90FDAu); }',
        0x00406FAF: '{ extern uint32_t i76_fov_bits(uint32_t); MEM32(esp) = i76_fov_bits(0x3FC90FDAu); }',
        0x004070D5: '{ extern uint32_t i76_fov_bits(uint32_t); MEM32(esp) = i76_fov_bits(0x3FC90FDAu); }',
        0x004079F6: '{ extern uint32_t i76_fov_bits(uint32_t); MEM32(esp) = i76_fov_bits(0x3FC90FDAu); }',
        0x00407F46: '{ extern uint32_t i76_fov_bits(uint32_t); MEM32(esp) = i76_fov_bits(0x3FC90FDAu); }',
        0x004080CB: '{ extern uint32_t i76_fov_bits(uint32_t); MEM32(esp) = i76_fov_bits(0x3FC90FDAu); }',
        0x004083F6: '{ extern uint32_t i76_fov_bits(uint32_t); MEM32(esp) = i76_fov_bits(0x3FC90FDAu); }',
        0x00408546: '{ extern uint32_t i76_fov_bits(uint32_t); MEM32(esp) = i76_fov_bits(0x3FC90FDAu); }',
        0x00408696: '{ extern uint32_t i76_fov_bits(uint32_t); MEM32(esp) = i76_fov_bits(0x3FC90FDAu); }',
        0x00408816: '{ extern uint32_t i76_fov_bits(uint32_t); MEM32(esp) = i76_fov_bits(0x3FC90FDAu); }',
        0x004089A0: '{ extern uint32_t i76_fov_bits(uint32_t); MEM32(esp) = i76_fov_bits(0x3FC90FDAu); }',
        0x00408BF0: '{ extern uint32_t i76_fov_bits(uint32_t); MEM32(esp) = i76_fov_bits(0x3FC90FDAu); }',
        0x004090D0: '{ extern uint32_t i76_fov_bits(uint32_t); MEM32(esp) = i76_fov_bits(0x3FC90FDAu); }',
        0x00409316: '{ extern uint32_t i76_fov_bits(uint32_t); MEM32(esp) = i76_fov_bits(0x3FC90FDAu); }',
        0x004094E7: '{ extern uint32_t i76_fov_bits(uint32_t); MEM32(esp) = i76_fov_bits(0x3FC90FDAu); }',
        0x004075A6: '{ extern uint32_t i76_fov_bits(uint32_t); MEM32(esp) = i76_fov_bits(0x40060A92u); }',
        # Rear-view mirror far clip is set in REPLACE (2500 m).
        # Terrain visibility: extend the Far visibility far clip beyond 600 m.
        0x004059DE: '{ extern uint32_t i76_extend_far_clip(uint32_t); eax = i76_extend_far_clip(eax); }',
        # Graphic Detail custom rows (Fullscreen=3, Advanced/Back=9, API=1, FPS=2)
        # delegate to the host from the patched Clouds row handler.
        0x00496210: '{ if (MEM32(esp + 0x4)) { unsigned _id = MEM32(MEM32(esp + 0x4) + 0xC); if (_id == 1 || _id == 2 || _id == 3 || _id == 9) { extern int i76_exe_row(unsigned, unsigned); eax = (uint32_t)i76_exe_row(MEM32(esp + 0x4), MEM32(esp + 0x8)); RECOMP_FLAGS_OUT(); esp += 4; { RECOMP_REGS_OUT(); return; } } } }',
        # Graphic Detail form open: reset to page 1 and back up our settings.
        0x0049574A: '{ extern void i76_exe_form_open(unsigned); i76_exe_form_open(ebx); }',
        # Done / Cancel button hooks for API/FPS/fullscreen backup semantics.
        0x004979A0: '{ if (eax == 4) { extern void i76_exe_done(void); i76_exe_done(); } }',
        0x00497A30: '{ if (eax == 4 || eax == 5 || eax == 9) { extern void i76_exe_cancel(void); i76_exe_cancel(); } }',
        # Extend the shared hlight headlight beam footprint forward (T03 night).
        0x0049065E: '{ extern void i76_hlight_stretch(unsigned); i76_hlight_stretch(esi); }',
        # Validate/sync the fullscreen/API/FPS flags after I76PLYR.DEF is loaded.
        0x0049726F: '{ extern void i76_display_on_config_load(void); i76_display_on_config_load(); }',
        # --- frame-rate independence / 20 Hz physics & AI parity ---
        0x004039B8: '{ i76_engine_frame_after(); }',
        0x00490B1E: '{ i76_terrain_hull_fix(esi, (int)eax); }',
        0x00401F01: '{ i76_poetry_hand_3d(esi); }',
        0x004021C8: '{ i76_poetry_hand_3d(esi); }',
        0x0046384C: '{ i76_engine_set_far(1); }',
        0x0046384E: '{ i76_engine_set_far(0); }',
        0x00463800: '{ i76_tick_pre(MEM32(esp + 8u)); }',
        0x00463948: '{ i76_tick_post(esi); }',
    },
    'shell': {
        0x010248BB: '{ extern void i76_sync_wheel_records(void); i76_sync_wheel_records(); }',
        # Persist fullscreen/API/FPS in I76PLYR.DEF bytes 0x56/0x57/0x5D/0x5E/0x5F.
        0x01017004: '{ MEM8(0x10477B6) = MEM8(esp + 0x6E); MEM8(0x10477B7) = MEM8(esp + 0x6F); MEM8(0x10477BD) = MEM8(esp + 0x75); MEM8(0x10477BE) = MEM8(esp + 0x76); MEM8(0x10477BF) = MEM8(esp + 0x77); { extern void i76_cfg_shell_loaded(void); i76_cfg_shell_loaded(); } }',
        0x010170B4: '{ MEM8(esp + 0x66) = MEM8(0x10477B6); MEM8(esp + 0x67) = MEM8(0x10477B7); MEM8(esp + 0x6D) = MEM8(0x10477BD); MEM8(esp + 0x6E) = MEM8(0x10477BE); MEM8(esp + 0x6F) = MEM8(0x10477BF); }',
        # Graphic Detail form open: back up fullscreen; Cancel restores it.
        0x01011FE1: '{ MEM8(0x10477B9) = MEM8(0x10477B6); }',
        0x01012E31: '{ MEM8(0x10477B6) = MEM8(0x10477B9); { extern void i76_shell_cancel(void); i76_shell_cancel(); } }',
        0x01012E6E: '{ extern void i76_shell_done(void); i76_shell_done(); }',
        0x01012E9F: '{ extern void i76_shell_reset(void); i76_shell_reset(); }',
        # Route the menu widget chain through the host copy with the new rows.
        0x01012CC5: '{ extern uint32_t i76_shell_menu_build(void); MEM32(esp) = i76_shell_menu_build(); }',
        0x01012DE9: '{ extern uint32_t i76_shell_menu_chain(void); MEM32(esp) = i76_shell_menu_chain(); }',
        0x01012E0F: '{ extern uint32_t i76_shell_menu_chain(void); MEM32(esp) = i76_shell_menu_chain(); }',
        0x01012F17: '{ extern uint32_t i76_shell_menu_chain(void); MEM32(esp) = i76_shell_menu_chain(); }',
        # Custom value-widget click (API/FPS cycle, page switch).
        0x01011F70: '{ extern int i76_shell_widget_click(unsigned); if (i76_shell_widget_click(eax)) { RECOMP_FLAGS_OUT(); esp += 4; { RECOMP_REGS_OUT(); return; } } }',
        0x01001800: _DBG % 1,
        0x0102D650: _DBG % 2,
        0x01007310: _DBG % 3,
        0x01001A90: _DBG % 4,
        0x010147A0: _DBG % 5,
        0x010145F0: _DBG % 6,
        0x01003E70: _DBG % 7,
        0x01011710: '{ extern void i76_dbg(int, unsigned, unsigned, unsigned); i76_dbg(8, MEM32(0x1056C2C), MEM32(0x10D2164), 0); }',
        0x01011B2D: '{ extern void i76_dbg(int, unsigned, unsigned, unsigned); i76_dbg(9, MEM32(0x1056C2C), MEM32(0x10D2164), MEM32(0x5DCEA0)); }',
        0x0101079C: '{ extern void i76_dbg(int, unsigned, unsigned, unsigned); i76_dbg(10, 0, 0, 0); }',
        0x0101E4ED: '{ extern void i76_dbg(int, unsigned, unsigned, unsigned); i76_dbg(12, MEM32(esp + 0x7C), MEM32(0x5DCEA0), 0); }',
        0x0101EAF0: '{ extern void i76_dbg(int, unsigned, unsigned, unsigned); i76_dbg(13, MEM32(esp + 0x7C), MEM32(0x5DCEA0), 0); }',
        0x0101EB52: '{ extern void i76_dbg(int, unsigned, unsigned, unsigned); i76_dbg(14, MEM32(esp + 0x7C), MEM32(0x5DCEA0), 0); extern int i76_env_int(const char *, int); extern void i76_seed_request(void); { int _f = i76_env_int("I76_FORCE_F20", -1); if (_f >= 0) { eax = (uint32_t)_f; MEM32(0x5DCEA0) = (uint32_t)_f; i76_seed_request(); } } }',
        0x01028644: '{ extern void i76_dbg(int, unsigned, unsigned, unsigned); i76_dbg(15, MEM32(0x10C5AD8), MEM32(0x10C5AD8) + 0x20, MEM32(MEM32(0x10C5AD8) + 0x20)); }',
        0x01028662: '{ extern void i76_dbg(int, unsigned, unsigned, unsigned); i76_dbg(16, eax, MEM32(0x5DCEA0), 0); }',
        0x01028679: '{ extern void i76_dbg(int, unsigned, unsigned, unsigned); i76_dbg(17, ebp, ebx, 0); }',
        0x01027F20: '{ extern void i76_dbg(int, unsigned, unsigned, unsigned); i76_dbg(18, MEM32(0x10D2164), MEM32(0x10D219C), MEM32(0x10D2194)); }',
        0x010284C3: '{ extern void i76_dbg(int, unsigned, unsigned, unsigned); i76_dbg(19, MEM32(0x10D216C), MEM32(0x10D219C), ebp); }',
        0x01004345: '{ extern void i76_dbg(int, unsigned, unsigned, unsigned); i76_dbg(20, eax, MEM32(esp + 0xA0), MEM32(0x10D2194)); }',
        0x01004351: '{ extern void i76_dbg(int, unsigned, unsigned, unsigned); i76_dbg(21, MEM32(esp + 0xA0), MEM32(0x10D2194), 0); }',
        0x01025A50: '{ extern void i76_dbg(int, unsigned, unsigned, unsigned); i76_dbg(22, MEM32(0x10D2194), MEM32(0x10D219C), 0); }',
        0x0101E0E9: '{ extern void i76_dbg(int, unsigned, unsigned, unsigned); i76_dbg(30, MEM32(0x10D217C), MEM32(0x1058198), 0); }',
        0x0101E101: '{ extern void i76_dbg(int, unsigned, unsigned, unsigned); i76_dbg(31, eax, 0, 0); }',
        0x0101E10D: '{ extern void i76_dbg(int, unsigned, unsigned, unsigned); i76_dbg(32, eax, 0, 0); }',
        0x0101E122: '{ extern void i76_dbg(int, unsigned, unsigned, unsigned); i76_dbg(33, 1, 0, 0); }',
        0x0101E139: '{ extern void i76_dbg(int, unsigned, unsigned, unsigned); i76_dbg(34, 1, 0, 0); }',
        0x0101EAE7: '{ extern void i76_dbg(int, unsigned, unsigned, unsigned); i76_dbg(35, MEM32(0x5DCEA0), MEM32(0x10D2174), MEM32(esp + 0x7C)); }',
        0x01026084: '{ extern void i76_dbg(int, unsigned, unsigned, unsigned); i76_dbg(36, MEM32(0x10D3A54), MEM32(0x10D217C), 0); }',
    },
}



# Lines replaced outright (by instruction VA) instead of patched after the
# instruction. Used for call sites whose target is wrapped/gated or whose
# x86 instruction is replaced by a host-driven equivalent.
_SND = ('{ if (i76_sound_gate(MEM32(esp), MEM32(esp + 4u))) { RECOMP_CALL(sub_00423230); } else { eax = 0; } }')
_RADAR = ('{ if (i76_radar_gate()) { RECOMP_CALL(sub_004250F0); } else { eax = 0; } }')
_HAZIMP = ('{ if (i76_tick20()) { RECOMP_CALL(sub_004A7190); } }')
_AIFIRE = ('{ uint32_t _rec = MEM32(esp + 0x18u); '
           'if (i76_aifire_should_call(_rec)) { RECOMP_CALL(sub_00418200); i76_aifire_store(_rec, (int)eax); } '
           'else { eax = (uint32_t)i76_aifire_result(_rec); } }')
_AIEASE = ('{ uint32_t _o = MEM32(esp); i76_ai_ease_pre(_o); RECOMP_CALL(sub_00410170); i76_ai_ease_post(_o); }')
_SMOKE = r'''{ if (i76_tick20()) { RECOMP_CALL(sub_004414A0); }
  else if (MEM32(0x52BA34u)) {
    uint32_t _cam = MEM32(esp); float _t = i76_smoke_t();
    for (uint32_t _p = MEM32(0x52BA30u); _p; _p = MEM32(_p + 0x40u)) {
      if ((int32_t)MEM32(_p + 4u) >= 20) continue;
      double _sv[3];
      for (int _k = 0; _k < 3; _k++) {
        memcpy(&_sv[_k], (uint8_t*)ADDR(_p + 0x28u) + _k * 8, 8);
        float _v; memcpy(&_v, (uint8_t*)ADDR(_p + 0x10u) + _k * 4, 4);
        double _d = _sv[_k] + (double)(_v * _t);
        memcpy((uint8_t*)ADDR(_p + 0x28u) + _k * 8, &_d, 8);
      }
      PUSH32(esp, _p); PUSH32(esp, _cam); RECOMP_CALL(sub_00441930); esp += 8;
      for (int _k = 0; _k < 3; _k++) memcpy((uint8_t*)ADDR(_p + 0x28u) + _k * 8, &_sv[_k], 8);
    }
  } }'''
_TRAILS = r'''{ if (i76_tick20()) { RECOMP_CALL(sub_00442BA0); }
  else {
    uint32_t _head = MEM32(0x52BAE8u); float _saved[256]; int _n = 0;
    if (_head) {
      float _now = *(float*)ADDR(0x5A7E74u), _lim = _now + 2.0f; _lim += _lim * 1e-6f;
      uint32_t _r = _head;
      do { float _e = *(float*)ADDR(_r + 0xCu);
        if (_n < 256) { _saved[_n++] = _e; if (_e >= _now && _e < _lim) *(float*)ADDR(_r + 0xCu) = _lim; }
        _r = MEM32(_r);
      } while (_r && _r != _head);
    }
    RECOMP_CALL(sub_00442BA0);
    if (_n) { int _i = 0; uint32_t _r = _head;
      do { if (_i < _n) *(float*)ADDR(_r + 0xCu) = _saved[_i++]; _r = MEM32(_r); }
      while (_r && _r != _head && _i < _n);
    }
  } }'''
_HAZSTEP = ('{ if (i76_hazard_step_begin()) { RECOMP_CALL(sub_%s); i76_hazard_step_end(); } else { eax = 1; } }')
_CANISTER = ('{ int _m = i76_canister_step_pre(MEM32(esp)); '
             'if (_m) { RECOMP_CALL(sub_004AC800); if (_m == 2) i76_hazard_step_end(); } else { eax = 1; } }')
_HUDQUAD = ('{ i76_hud_quad_pre(MEM32(esp), MEM32(esp + 4u), MEM32(esp + 8u)); RECOMP_CALL(sub_004260D0); }')
_HUDGAUGE = ('{ i76_hud_gauge_pre(); RECOMP_CALL(sub_0045B450); i76_hud_gauge_post(); }')
_STEP_FIXED = ('{ if (i76_stepper_begin(MEM32(esp + 4u))) { RECOMP_FLAGS_OUT(); esp += 4; { RECOMP_REGS_OUT(); return; } } '
               'fp_push(*(float*)&MEM32(0x4FE420)); }')
_CAM = ('{ i76_cam_pre(); RECOMP_ICALL(MEM32(0x4C2720)); i76_cam_post(); }')
_REND = ('{ i76_render_pre(); RECOMP_CALL(sub_00401C90); i76_render_post(); }')
def _SCAM(sub):
    # Script/cutscene camera actions compute the view from object poses; run
    # them on the interpolated (drawn) poses so cutscene cameras stay smooth.
    return ('{ int _sw = i76_cam_swap_in(); RECOMP_CALL(sub_%s); '
            '{ uint32_t _r = eax; i76_cam_swap_out(_sw); eax = _r; } }' % sub)
REPLACE = {
    'game': {
        0x0049CC20: _STEP_FIXED,
        0x00403E16: _CAM,
        0x00403868: _CAM,
        0x0046391F: _CAM,
        0x00403E69: _REND,
        0x00413118: _SCAM('0049D5F0'),
        0x0041319A: _SCAM('0049D4A0'),
        0x004131F1: _SCAM('0049D740'),
        0x00413266: _SCAM('0049D740'),
        0x004132AC: _SCAM('0049DAC0'),
        0x00413327: _SCAM('0049DDA0'),
        0x004A405E: _SND, 0x004A40AD: _SND, 0x0043D54D: _SND, 0x0043D590: _SND,
        0x0043D5EC: _SND, 0x0043D62B: _SND,
        0x004605EE: _RADAR, 0x004608F1: _RADAR,
        0x004A5A0E: ('{ if (i76_wmiss_gate()) { RECOMP_CALL(sub_004250F0); } else { eax = 0; } }'),
        0x00401CEC: ('{ if (i76_tick20()) { RECOMP_CALL(sub_00443E90); } }'),
        0x00401FCC: ('{ if (i76_tick20()) { RECOMP_CALL(sub_00443E90); } }'),
        0x00401E23: ('{ i76_flame_dmg_ok(i76_tick20()); RECOMP_CALL(sub_00443FC0); i76_flame_dmg_ok(0); }'),
        0x004020E8: ('{ i76_flame_dmg_ok(i76_tick20()); RECOMP_CALL(sub_00443FC0); i76_flame_dmg_ok(0); }'),
        0x004357C3: ('{ if (i76_flame_dmg_allowed()) { RECOMP_CALL(sub_004A8240); } }'),
        0x0044471D: ('{ if (i76_flame_dmg_allowed()) { RECOMP_CALL(sub_0049EAD0); } }'),
        0x00401E50: _SMOKE, 0x0040211A: _SMOKE,
        0x00401E35: _TRAILS, 0x004020FF: _TRAILS,
        0x004A44CA: ('{ if (i76_tick20() || MEM32(esp + 0xCu)) { RECOMP_CALL(sub_004A4E40); } }'),
        0x00414F75: _AIFIRE, 0x00462BFB: _AIFIRE, 0x00462C3E: _AIFIRE,
        0x0041B698: ('{ if (i76_tickai()) { RECOMP_CALL(sub_0041ABF0); } else { eax = 0; } }'),
        0x0041D286: ('eax = (uint32_t)i76_ai_backaway_stamp();'),
        0x00462C0F: ('{ if (i76_tickai()) { RECOMP_ICALL(MEM32(0x4BC20C)); } else { eax = 0; } }'),
        0x0041F5D4: ('{ if (i76_tickai()) { RECOMP_ICALL(MEM32(0x4BC20C)); } else { eax = 1; } }'),
        0x0041DACC: ('{ if (i76_tickai()) { RECOMP_ICALL(MEM32(0x4BC20C)); } else { eax = 1; } }'),
        0x00420DD0: ('{ uint32_t _ai = MEM32(esp); if (!i76_tickai() && _ai && MEM32(_ai + 0x84u) == 1u) { eax = 1; } '
                     'else { RECOMP_CALL(sub_0040F1E0); } }'),
        0x0041F7B7: ('i76_skid_hb_enter(edx);'),
        0x0041F839: ('i76_skid_hb_release(ecx);'),
        0x0041C733: _AIEASE, 0x0041DBFE: _AIEASE, 0x0041DCAC: _AIEASE, 0x0041DE96: _AIEASE,
        0x0041DF44: _AIEASE, 0x0041E9E8: _AIEASE, 0x0041EA79: _AIEASE, 0x0041F847: _AIEASE,
        0x004AACA0: ('{ i76_radar_turn_pre(esp); RECOMP_CALL(sub_00494460); }'),
        0x004AB400: ('{ i76_radar_turn_pre(esp); RECOMP_CALL(sub_00494460); }'),
        0x004AA27F: _HAZIMP, 0x004AA559: _HAZIMP,
        0x004A08EC: _HAZSTEP % '004AA150', 0x004A0900: _HAZSTEP % '004AA2D0', 0x004A0914: _HAZSTEP % '004AA450',
        0x004A0856: _CANISTER,
        0x0045B8A0: ('{ i76_hud_quad_pre(MEM32(esp), MEM32(esp + 4u), MEM32(esp + 8u)); RECOMP_CALL(sub_00471FD0); }'),
        0x0045B517: ('{ i76_hud_rect_pre(esp); RECOMP_CALL(sub_0047A220); }'),
        0x0045B87A: _HUDQUAD,
        0x0045C0D1: _HUDGAUGE,
        0x0045C634: ('{ if (i76_clutter_pool_full()) { eax = 1; } else { RECOMP_CALL(sub_00472C10); } }'),
        0x004904CD: ('{ if (i76_road_node_overflow(ecx)) goto L_00490578; eax = MEM32(0x654388u); }'),
        0x0048F9B5: ('PUSH32(esp, i76_clutter_pool_size());'),
        0x0048F9D6: ('PUSH32(esp, i76_road_pool_size());'),
        0x0049308A: ('MEM32(0x4FAD24u) = i76_terrain_lod_b(0x3B2AAAABu);'),
        0x00493094: ('MEM32(0x4FAD20u) = i76_terrain_lod_a(0x41800000u);'),
        0x004930A5: ('MEM32(0x4FAD20u) = i76_terrain_lod_a(0x42200000u);'),
        0x004930AF: ('MEM32(0x4FAD24u) = i76_terrain_lod_b(0x3AE353F8u);'),
        0x004930BB: ('MEM32(0x4FAD20u) = i76_terrain_lod_a(0x40CCCCCDu);'),
        0x004930C5: ('MEM32(0x4FAD24u) = i76_terrain_lod_b(0x3B800000u);'),
        0x00492458: ('eax = eax * i76_terrain_tex_mul5();'),
        0x0046A333: 'fp_push((double)i76_engine_substep_dt());',
        0x00443FCA: 'fp_push((double)i76_step20_dt());',
        0x004414B9: 'fp_push((double)i76_step20_dt());',
        0x0040FA15: 'fp_push((double)i76_ai_gain_rate());',
        0x0040FA8D: 'fp_push((double)i76_ai_gain_rate());',
        0x0040FED9: 'fp_push((double)i76_ai_gain_dt());',
        0x0043A562: 'fp_push((double)i76_ai_gain_dt());',
        0x0041B58F: 'fp_push((double)i76_ai_gain_rate());',
        0x0041B5AB: 'fp_push((double)i76_ai_gain_rate());',
        0x0041A54E: 'fp_push((double)i76_ai_gain_dt());',
        0x0041A047: 'fp_push((double)i76_ai_gain_dt());',
        0x004349DA: 'fp_push((double)i76_coll_dt());',
        0x00434C70: 'fp_push((double)i76_coll_dt());',
        0x0043F9E1: 'fp_push((double)i76_coll_dt());',
        0x0043E1C8: 'fp_push((double)i76_coll_accept_dt());',
        0x0043EC6A: 'fp_push((double)i76_coll_accept_dt());',
        0x00403A12: '{ i76_coll_pass_enter(); RECOMP_CALL(sub_004349C0); i76_coll_pass_leave(); }',
        0x00434CCF: '{ i76_coll_shapes_pre(esp); RECOMP_CALL(sub_0043F510); i76_coll_shapes_post((int)eax); }',
        0x00434CF1: '{ i76_coll_shapes_pre(esp); RECOMP_CALL(sub_0043F510); i76_coll_shapes_post((int)eax); }',
        0x00434D7E: '{ if (!i76_coll_dup()) { RECOMP_CALL(sub_004231F0); } else { eax = 0; } }',
        0x00434EBC: '{ if (!i76_coll_dup()) { RECOMP_CALL(sub_004231F0); } else { eax = 0; } }',
        0x004644BC: '{ if (!i76_coll_dup()) { RECOMP_CALL(sub_004A7C80); } else { eax = 1; } }',
        0x0046F8D4: '{ if (!i76_coll_dup()) { RECOMP_CALL(sub_004A7C80); } else { eax = 1; } }',
        0x0044553C: 'PUSH32(esp, 0x451C4000u);',
    },
}

def apply_replacements(body, repl):
    for va, c in repl.items():
        tag = '/* 0x%08X:' % va
        k = body.find(tag)
        if k == -1:
            continue
        ls = body.rfind('\n', 0, k) + 1
        le = body.find('\n', k)
        if le == -1:
            le = len(body)
        line = body[ls:le]
        if tag not in line:
            continue
        body = body[:ls] + '    ' + c + '\n' + body[le + 1:]
    return body

def apply_patches(body, patches):
    for va, c in patches.items():
        tag = '/* 0x%08X:' % va
        k = body.find(tag)
        if k != -1:
            e = body.index('\n', k)
            body = body[:e + 1] + '    ' + c + '\n' + body[e + 1:]
    return body


_CW_MEM = re.compile(r'(?<![A-Za-z0-9_])_fpu_cw = (MEM16\([^;\n]+\));')
_CW_INIT = re.compile(r'(?<![A-Za-z0-9_])_fpu_cw = 0x037F;')


def sync_x87_rounding(body):
    """Route guest control-word writes through the host recomp_fldcw().

    The lifter emits plain `_fpu_cw = ...` stores for fldcw/finit/fldenv; on a
    host that runs the lifted double arithmetic natively, the x87 RC field
    must also set the host fenv rounding mode (the clipper switches to
    floor/ceil for span snapping).  Declared in generated recomp_funcs.h and
    implemented in src/host/fpu.c.
    """
    body = _CW_MEM.sub(r'recomp_fldcw(\1);', body)
    body = _CW_INIT.sub('recomp_fldcw(0x037F);', body)
    return body


def i76_fixups(body):
    """I76: let the mode enumeration callback accept widescreen/high modes."""
    if 'RECOMP_ENTER(0x01C01BE0u)' in body:
        # ZGLIDE Render command 5/6 (lights) draws a constant-white untextured
        # polygon in the shipped plugin.  Bind the light material texture and
        # draw it through the textured emitter with additive SRC_ALPHA/ONE
        # blending, matching the software renderer's light pass.
        body = body.replace(
            '    /* cmp MEM32(0x1C2421C), 3 */ /* 0x01C01DE6: cmp dword ptr [0x1c2421c], 3 */\n'
            '    _flag_a = (uint32_t)(MEM32(0x1C2421C)); _flag_b = (uint32_t)(3);',
            '    /* I76 light pass: always apply textured light state */\n'
            '    _flag_a = (uint32_t)(MEM32(0x1C2421C)); _flag_b = (uint32_t)(0x33);')
        body = body.replace(
            '    MEM32(0x1C2421C) = 3; /* 0x01C01DF9: mov dword ptr [0x1c2421c], 3 */',
            '    MEM32(0x1C2421C) = 0x33; /* 0x01C01DF9: I76 light pass state */')
        body = body.replace(
            'L_01C01DF1:\n'
            '    PUSH32(esp, 2); /* 0x01C01DF1: push 2 */\n'
            'L_01C01DF3:\n'
            '    PUSH32(esp, 1); /* 0x01C01DF3: push 1 */\n'
            'L_01C01DF5:\n'
            '    PUSH32(esp, 0); /* 0x01C01DF5: push 0 */\n'
            'L_01C01DF7:\n'
            '    PUSH32(esp, 1); /* 0x01C01DF7: push 1 */',
            'L_01C01DF1:\n'
            '    PUSH32(esp, 1); /* 0x01C01DF1: push 1 */\n'
            'L_01C01DF3:\n'
            '    PUSH32(esp, 0); /* 0x01C01DF3: push 0 */\n'
            'L_01C01DF5:\n'
            '    PUSH32(esp, 1); /* 0x01C01DF5: push 1 */\n'
            'L_01C01DF7:\n'
            '    PUSH32(esp, 3); /* 0x01C01DF7: push 3 */')
        body = body.replace(
            'L_01C01E19:\n'
            '    PUSH32(esp, 2); /* 0x01C01E19: push 2 */\n'
            'L_01C01E1B:\n'
            '    PUSH32(esp, 1); /* 0x01C01E1B: push 1 */\n'
            'L_01C01E1D:\n'
            '    PUSH32(esp, 8); /* 0x01C01E1D: push 8 */\n'
            'L_01C01E1F:\n'
            '    PUSH32(esp, 3); /* 0x01C01E1F: push 3 */',
            'L_01C01E19:\n'
            '    PUSH32(esp, 1); /* 0x01C01E19: push 1 */\n'
            'L_01C01E1B:\n'
            '    PUSH32(esp, 0); /* 0x01C01E1B: push 0 */\n'
            'L_01C01E1D:\n'
            '    PUSH32(esp, 3); /* 0x01C01E1D: push 3 */\n'
            'L_01C01E1F:\n'
            '    PUSH32(esp, 3); /* 0x01C01E1F: push 3 */')
        body = body.replace(
            'L_01C01E31:\n'
            '    PUSH32(esp, 2); /* 0x01C01E31: push 2 */',
            'L_01C01E31:\n'
            '    PUSH32(esp, 1); /* 0x01C01E31: push 1 */')
        body = body.replace(
            '    if (recomp_cond_cf(_flag_k, _flag_a, _flag_b, CC_NE, _cf)) goto L_01C01FE3; /* 0x01C01E56: jne 0x1c01fe3 */\n'
            'L_01C01E5C:',
            '    if (TEST_Z(_flag_a, _flag_b)) goto L_01C01E5C; /* 0x01C01E56: I76 textured light */\n'
            '    PUSH32(esp, 1); /* textured mode */\n'
            '    ecx = MEM32(esp + 0x20); /* desc */\n'
            '    PUSH32(esp, ecx);\n'
            '    PUSH32(esp, eax);\n'
            '    PUSH32(esp, 0x01C1E300u);\n'
            '    RECOMP_CALL(sub_01C02720);\n'
            '    RECOMP_FLAGS_IN();\n'
            '    _flag_a = (uint32_t)(esp); _flag_b = (uint32_t)(0x10u);\n'
            '    _cf = (uint32_t)((uint32_t)(_flag_a + _flag_b) < (uint32_t)_flag_a);\n'
            '    esp = esp + 0x10u;\n'
            '    _flag_k = FK_ADD;\n'
            '    goto L_01C01FF6;\n'
            'L_01C01E5C:')
    if 'RECOMP_ENTER(0x01C01DDFu)' in body:
        # Same command 5/6 light handler when lifted as its own entry point.
        body = body.replace(
            '    /* cmp MEM32(0x1C2421C), 3 */ /* 0x01C01DE6: cmp dword ptr [0x1c2421c], 3 */\n'
            '    _flag_a = (uint32_t)(MEM32(0x1C2421C)); _flag_b = (uint32_t)(3);',
            '    /* I76 light pass: always apply textured light state */\n'
            '    _flag_a = (uint32_t)(MEM32(0x1C2421C)); _flag_b = (uint32_t)(0x33);')
        body = body.replace(
            '    MEM32(0x1C2421C) = 3; /* 0x01C01DF9: mov dword ptr [0x1c2421c], 3 */',
            '    MEM32(0x1C2421C) = 0x33; /* 0x01C01DF9: I76 light pass state */')
        body = body.replace(
            '    PUSH32(esp, 2); /* 0x01C01DF1: push 2 */\n'
            '    PUSH32(esp, 1); /* 0x01C01DF3: push 1 */\n'
            '    PUSH32(esp, 0); /* 0x01C01DF5: push 0 */\n'
            '    PUSH32(esp, 1); /* 0x01C01DF7: push 1 */',
            '    PUSH32(esp, 1); /* 0x01C01DF1: push 1 */\n'
            '    PUSH32(esp, 0); /* 0x01C01DF3: push 0 */\n'
            '    PUSH32(esp, 1); /* 0x01C01DF5: push 1 */\n'
            '    PUSH32(esp, 3); /* 0x01C01DF7: push 3 */')
        body = body.replace(
            '    PUSH32(esp, 2); /* 0x01C01E19: push 2 */\n'
            '    PUSH32(esp, 1); /* 0x01C01E1B: push 1 */\n'
            '    PUSH32(esp, 8); /* 0x01C01E1D: push 8 */\n'
            '    PUSH32(esp, 3); /* 0x01C01E1F: push 3 */',
            '    PUSH32(esp, 1); /* 0x01C01E19: push 1 */\n'
            '    PUSH32(esp, 0); /* 0x01C01E1B: push 0 */\n'
            '    PUSH32(esp, 3); /* 0x01C01E1D: push 3 */\n'
            '    PUSH32(esp, 3); /* 0x01C01E1F: push 3 */')
        body = body.replace(
            '    PUSH32(esp, 2); /* 0x01C01E31: push 2 */',
            '    PUSH32(esp, 1); /* 0x01C01E31: push 1 */')
        body = body.replace(
            '    if (TEST_NZ(_flag_a, _flag_b)) goto L_01C01FE3; /* 0x01C01E56: jne 0x1c01fe3 */\n'
            'L_01C01E5C:',
            '    if (TEST_Z(_flag_a, _flag_b)) goto L_01C01E5C; /* 0x01C01E56: I76 textured light */\n'
            '    PUSH32(esp, 1); /* textured mode */\n'
            '    ecx = MEM32(esp + 0x20); /* desc */\n'
            '    PUSH32(esp, ecx);\n'
            '    PUSH32(esp, eax);\n'
            '    PUSH32(esp, 0x01C1E300u);\n'
            '    RECOMP_CALL(sub_01C02720);\n'
            '    RECOMP_FLAGS_IN();\n'
            '    _flag_a = (uint32_t)(esp); _flag_b = (uint32_t)(0x10u);\n'
            '    _cf = (uint32_t)((uint32_t)(_flag_a + _flag_b) < (uint32_t)_flag_a);\n'
            '    esp = esp + 0x10u;\n'
            '    _flag_k = FK_ADD;\n'
            '    _flag_a = (uint32_t)(0); _flag_b = (uint32_t)(0);\n'
            '    eax = 0;\n'
            '    _cf = 0;\n'
            '    _flag_k = FK_TEST;\n'
            '    edi = POP32_VAL(esp);\n'
            '    esi = POP32_VAL(esp);\n'
            '    RECOMP_FLAGS_OUT(); esp += 4; { RECOMP_REGS_OUT(); return; }\n'
            'L_01C01E5C:')
    if 'RECOMP_ENTER(0x01C02B40u)' in body:
        # Tall aspect-ratio textures (1x2): ZGLIDE derived the LOD from width
        # only, uploading a 64x128 palette light cone with a 32x64 LOD.
        body = body.replace(
            'L_01C02B63:\n'
            '    esi = MEM32(esp + 0x1C); /* 0x01C02B63: mov esi, dword ptr [esp + 0x1c] */',
            'L_01C02B63:\n'
            '    { int _bx = 8; while (_bx >= 0) { if (edi & (1u << _bx)) break; _bx--; } if (_bx > ecx) ecx = _bx; }\n'
            '    esi = MEM32(esp + 0x1C); /* 0x01C02B63: mov esi, dword ptr [esp + 0x1c] */')
        # The Voodoo 1 "no texture across 2 MB" rule rewinds the texture heap
        # to hardcoded 0x200000 once an allocation passes the current
        # ([0x1C23D88] << 20)-byte boundary (2 MB, then 4 MB, ...), which on
        # a larger TMU leaves resident textures behind and makes ZGLIDE
        # thrash its texture cache (each flush skips frame swaps).
        # Skip the check unconditionally (jne +0x26 -> jmp +0x26).
        body = body.replace(
            'L_01C02C9A:\n'
            '    if (recomp_cond_cf(_flag_k, _flag_a, _flag_b, CC_NE, _cf)) goto L_01C02CC2; /* 0x01C02C9A: jne 0x1c02cc2 */',
            'L_01C02C9A:\n'
            '    goto L_01C02CC2; /* I76: skip hardcoded 2 MB texture heap rewind */')
    if 'RECOMP_ENTER(0x00433DF0u)' in body:
        # Glide renderer init: size the device/render context from the selected
        # widescreen/display mode instead of the stock 640x480, and keep every
        # resolution entry selectable in the shell options.
        body = body.replace(
            '    ebp = 0x1E0u; /* 0x00433E0E: mov ebp, 0x1e0 */',
            '    ebp = i76_display_render_h(); /* Glide render height */')
        body = body.replace(
            '    eax = 0x280u; /* 0x00433E16: mov eax, 0x280 */',
            '    eax = i76_display_render_w(); /* Glide render width */')
        body = body.replace(
            '_flag_b = (uint32_t)(0xE00001E0u);',
            '_flag_b = (uint32_t)(0xE0000000u);')
        body = body.replace(
            '    ecx = ecx & 0xE00001E0u; /* 0x00433E1B: and ecx, 0xe00001e0 */',
            '    ecx = ecx & 0xE0000000u; /* keep high flags */')
        body = body.replace(
            '    MEM32(eax) = 0; /* 0x00433F80: mov dword ptr [eax], 0 */',
            '    MEM32(eax) = 1; /* Glide: every resolution entry available */')
    if 'RECOMP_ENTER(0x00434100u)' in body:
        body = body.replace(
            '    edx = 0x1E0u; /* 0x0043410A: mov edx, 0x1e0 */',
            '    edx = i76_display_render_h(); /* Glide render height */')
        body = body.replace(
            '    esi = 0x280u; /* 0x0043411E: mov esi, 0x280 */',
            '    esi = i76_display_render_w(); /* Glide render width */')
        body = body.replace(
            '    MEM32(esp + 0x7C) = 0x27Fu; /* 0x00434188: mov dword ptr [esp + 0x7c], 0x27f */',
            '    MEM32(esp + 0x7C) = i76_display_render_w() - 1u; /* rect right */')
        body = body.replace(
            '    MEM32(esp + 0x80) = 0x1DFu; /* 0x00434190: mov dword ptr [esp + 0x80], 0x1df */',
            '    MEM32(esp + 0x80) = i76_display_render_h() - 1u; /* rect bottom */')
    if 'RECOMP_ENTER(0x00434340u)' in body:
        body = body.replace(
            '    PUSH32(esp, 0x1E0u); /* 0x00434381: push 0x1e0 */',
            '    PUSH32(esp, i76_display_render_h()); /* render height */')
        body = body.replace(
            '    PUSH32(esp, 0x1DFu); /* 0x0043439F: push 0x1df */',
            '    PUSH32(esp, i76_display_render_h() - 1u); /* rect bottom */')
        body = body.replace(
            '    PUSH32(esp, 0x27Fu); /* 0x004343A4: push 0x27f */',
            '    PUSH32(esp, i76_display_render_w() - 1u); /* rect right */')
    if 'RECOMP_ENTER(0x004621E0u)' in body:
        # The zoom (binocular) mask is drawn into the active 16bpp render
        # surface.  Build it at the render size, not the display size: in
        # widescreen modes the render surface is smaller than the display
        # (e.g. 1824x1024 vs 1920x1080), and display-sized mask spans drawn
        # into the render-sized LFB shear each row into the glitched top band.
        body = body.replace(
            '    ebx = MEM32(RECOMP_INDEX(eax) + 0x4F9E14); /* 0x0046226D: mov ebx, dword ptr [eax + 0x4f9e14] */\n'
            '    ebp = MEM32(RECOMP_INDEX(eax) + 0x4F9E18); /* 0x00462273: mov ebp, dword ptr [eax + 0x4f9e18] */',
            '    ebx = i76_display_render_w(); /* I76: mask width = render width */\n'
            '    ebp = i76_display_render_h(); /* I76: mask height = render height */')
        body = body.replace(
            '    MEM32(esp + 0x10) = eax; /* 0x0046228D: mov dword ptr [esp + 0x10], eax */',
            '    MEM32(esp + 0x10) = i76_zoom_mask_rle(eax); /* I76: scale mask to render size */')
    if 'RECOMP_ENTER(0x0042CD90u)' in body:
        # Frame border strips were positioned at the stock 640x480 edges; move
        # them to the selected render size so widescreen modes have no seam.
        body = body.replace('0x43EF8000u', 'i76_display_render_hm1_bits()')
        body = body.replace('0x43F00000u', 'i76_display_render_h_bits()')
        body = body.replace('0x441FC000u', 'i76_display_render_wm1_bits()')
        body = body.replace('0x44200000u', 'i76_display_render_w_bits()')
    # Our replacement modes 1..7 are all high-resolution (>=640x480), but the
    # stock game treats resolution indices 6/7 as the 320x200 UI ("3" forms,
    # base6x74/base6x7 fonts, zbk_320/zbks_320 maps and compressed rows).
    # Route modes 6/7 through the large 640x480 UI path everywhere.
    _em = re.search(r'RECOMP_ENTER\((0x[0-9A-Fa-f]+)u\)', body)
    _entry = int(_em.group(1), 16) if _em else 0
    _font_entries = {0x00402B30, 0x004031F5, 0x0040320B, 0x00404E00}
    _ui_entries = {0x00459910, 0x0045E2B0, 0x0045E820, 0x004679A0,
                   0x004953E0, 0x00496870, 0x00496AB0, 0x004972D0,
                   0x004973CA, 0x004A45C0}
    if _entry in _font_entries:
        # mode==6 / mode==7 select tiny fonts; make those branches unreachable
        body = body.replace(
            '    /* cmp LO8(eax), 6 */',
            '    /* cmp LO8(eax), 8 */')
        body = body.replace(
            '_flag_a = (uint32_t)(LO8(eax)) << 24; _flag_b = (uint32_t)(6) << 24;',
            '_flag_a = (uint32_t)(LO8(eax)) << 24; _flag_b = (uint32_t)(8) << 24;')
        body = body.replace(
            '_flag_a = (uint32_t)(LO8(eax)) << 24; _flag_b = (uint32_t)(7) << 24;',
            '_flag_a = (uint32_t)(LO8(eax)) << 24; _flag_b = (uint32_t)(9) << 24;')
    if _entry in _ui_entries:
        body = re.sub(
            r'(/\* cmp LO8\((eax|edx|ebx)\), )6( \*/[^\n]*\n    _flag_a = \(uint32_t\)\(LO8\(\2\)\) << 24; _flag_b = \(uint32_t\)\()6(\) << 24;)',
            lambda m: m.group(1) + '8' + m.group(3) + '8' + m.group(4), body)
        body = body.replace(
            '_flag_a = (uint32_t)(MEM8(0x654B80)) << 24; _flag_b = (uint32_t)(6) << 24;',
            '_flag_a = (uint32_t)(MEM8(0x654B80)) << 24; _flag_b = (uint32_t)(8) << 24;')
    if 'RECOMP_ENTER(0x00475180u)' in body:
        # The display init unconditionally disables mode index 6 (480x360);
        # keep it selectable for the replacement 1280x720 mode.
        body = body.replace('    MEM32(0x4F9EB0) = 0; /* 0x00475312: mov dword ptr [0x4f9eb0], 0 */',
                            '    /* I76: keep resolution index 6 selectable (1280x720) */')
    if 'RECOMP_ENTER(0x00475350u)' in body:
        body = body.replace('_flag_b = (uint32_t)(0x400u);', '_flag_b = (uint32_t)(0x1000u);')
        body = body.replace('_flag_b = (uint32_t)(0x300u);', '_flag_b = (uint32_t)(0x1000u);')
        # match the display size only; render size is independent (capped at 2048x1024)
        body = body.replace('_flag_a = (uint32_t)(edi); _flag_b = (uint32_t)(MEM32(eax));',
                            '_flag_a = (uint32_t)(edi); _flag_b = _flag_a;')
        body = body.replace('_flag_a = (uint32_t)(esi); _flag_b = (uint32_t)(MEM32(eax + 0x4));',
                            '_flag_a = (uint32_t)(esi); _flag_b = _flag_a;')
    # --- frame-rate / detail / control parity (global lifted-C replacements) ---
    body = body.replace('MEM32(edi + 0xEC) = ecx; /* 0x0044F4CF',
                        'MEM32(edi + 0xEC) |= ecx; /* 0x0044F4CF')
    body = body.replace('MEM32(edi + 0x100) = edx; /* 0x0044F4DC',
                        'MEM32(edi + 0x100) |= edx; /* 0x0044F4DC')
    body = body.replace('fp_push(*(float*)&MEM32(0x4BC4C4)); /* 0x00405461',
                        'fp_push((double)i76_rate_cloud_u()); /* 0x00405461')
    body = body.replace('fp_push(*(float*)&MEM32(0x4BC500)); /* 0x00405484',
                        'fp_push((double)i76_rate_cloud_v()); /* 0x00405484')
    body = body.replace('_ST(0) *= (double)*(float*)ADDR(0x4BC528);',
                        '_ST(0) *= (double)i76_rate_cam();')
    body = body.replace('_ST(0) *= (double)*(float*)ADDR(0x4BC5AC);',
                        '_ST(0) *= (double)i76_rate_zoom();')
    body = body.replace('_ST(0) *= (double)*(float*)ADDR(0x4BD8F4);',
                        '_ST(0) *= (double)i76_rate_thr_up();')
    body = body.replace('_ST(0) *= (double)*(float*)ADDR(0x4BD8F8);',
                        '_ST(0) *= (double)i76_rate_thr_dn();')
    body = body.replace('eax = 0x004F7194u;', 'eax = i76_clutter_table_start();')
    body = body.replace('_flag_b = (uint32_t)(0x004F71DCu);',
                        '_flag_b = (uint32_t)i76_clutter_table_end();')
    body = body.replace('if (TEST_Z(_flag_a, _flag_b)) goto L_004917B0; /* 0x004912F8',
                        'if (TEST_Z(_flag_a, _flag_b) || i76_terrain_vertex_over()) goto L_004917B0; /* 0x004912F8')
    # The 1500 m far clip and x8 terrain LOD need the renderer's draw-record
    # arena (512 KB) and transformed-vertex buffer (0x1a5e0, split 0xd2f0)
    # enlarged 16x in the same step; otherwise the binocular zoom overflows
    # them and corrupts the terrain leaf list (crash in 0x491a30 / file load).
    body = body.replace('PUSH32(esp, 0x00040000u); /* 0x00402F98:',
                        'PUSH32(esp, 0x00400000u); /* 0x00402F98:')
    body = body.replace('PUSH32(esp, 0x0001A5E0u); /* 0x00402F9D:',
                        'PUSH32(esp, 0x001A5E00u); /* 0x00402F9D:')
    body = body.replace('_flag_b = (uint32_t)(0xD2F0u);\n    _cf = (uint32_t)((uint32_t)(_flag_a + _flag_b) < (uint32_t)_flag_a);\n    eax = eax + 0xD2F0u; /* 0x00402FC5:',
                        '_flag_b = (uint32_t)(0x0D2F00u);\n    _cf = (uint32_t)((uint32_t)(_flag_a + _flag_b) < (uint32_t)_flag_a);\n    eax = eax + 0x0D2F00u; /* 0x00402FC5:')
    body = body.replace('PUSH32(esp, 0x00080000u); /* 0x00402FCA:',
                        'PUSH32(esp, 0x00800000u); /* 0x00402FCA:')
    body = body.replace('PUSH32(esp, 0x00080000u); /* 0x00402FCF:',
                        'PUSH32(esp, 0x00800000u); /* 0x00402FCF:')
    return body


def lifter_stamp():
    h = hashlib.sha1()
    for p in (os.path.join(_TOOLS, 'lift', n) for n in ('lift32.py', 'lift32_sse.py', 'generate.py', 'eh32.py')):
        h.update(open(p, 'rb').read().replace(b'\r\n', b'\n'))
    for p in (os.path.abspath(__file__), os.path.join(_HERE, 'tools', 'gen', 'modules.py')):
        h.update(open(p, 'rb').read().replace(b'\r\n', b'\n'))
    return h.hexdigest()[:16]


class Module:
    """One module's image, catalog and lift."""

    def __init__(self, work, name, file, base, size, stamp):
        self.name, self.base, self.stamp, self.file = name, base, stamp, file
        self.path = os.path.join(work, name, os.path.basename(file))
        self.work = os.path.join(work, name)
        pe = pefile.PE(self.path)
        if pe.FILE_HEADER.TimeDateStamp != stamp or pe.OPTIONAL_HEADER.ImageBase != base:
            sys.exit(f'{self.path}: not the build at the base this project lifts (tools/gen/analyse.py)')
        self.image = pe.get_memory_mapped_image()
        self.exports = {}
        if hasattr(pe, 'DIRECTORY_ENTRY_EXPORT'):
            for e in pe.DIRECTORY_ENTRY_EXPORT.symbols:
                if e.name and e.address:
                    self.exports[e.name.decode()] = base + e.address
        self.entry = base + pe.OPTIONAL_HEADER.AddressOfEntryPoint
        info = analyze_pe(self.path)
        self.iat = build_iat_map(info)
        self.cs, self.ce = info.code_start, info.code_end
        self.code = self.image[self.cs - base:self.ce - base]

    def read(self, va, n):
        off = va - self.base
        return self.image[off:off + n] if 0 <= off and off + n <= len(self.image) else None

    def catalog(self):
        cat = json.load(open(os.path.join(self.work, 'functions.json')))
        byaddr = {f['address']: f for f in cat['functions'] if self.cs <= f['address'] < self.ce}
        want = set()
        for p in ('rtti_seeds.json', 'run_seeds.json'):
            path = os.path.join(self.work, p)
            if os.path.exists(path):
                want |= {e['address'] for e in json.load(open(path))
                         if self.cs <= e['address'] < self.ce and e['address'] not in byaddr}
        want |= {va for va in self.exports.values() if self.cs <= va < self.ce and va not in byaddr}
        # Hand-added seeds (tools/gen/extra_seeds.json): functions the PE
        # analysis cannot see -- no static caller and no data pointer, only a
        # UI callback or a computed reference (e.g. shell sub_01016C80).
        extra = os.path.join(_HERE, 'tools', 'gen', 'extra_seeds.json')
        if os.path.exists(extra):
            for e in json.load(open(extra)).get(self.name, []):
                a = int(e['address'], 0) if isinstance(e['address'], str) else e['address']
                if self.cs <= a < self.ce:
                    want.add(a)
        known = sorted(set(byaddr) | want)
        nxt = {a: (known[i + 1] if i + 1 < len(known) else self.ce) for i, a in enumerate(known)}
        for a in want:
            byaddr[a] = {'address': a, 'end': min(nxt[a], a + 0x100), 'calls_to': [], 'entry_kind': 'start'}
        return byaddr, len(want)


def catches(m, head):
    for i in head:
        if (i.mnemonic == 'push' and i.op_str.startswith('0x')) or \
                (i.mnemonic == 'mov' and i.op_str.startswith('eax, 0x')):
            fi = eh32.funcinfo(m.read, int(i.op_str.split()[-1], 16))
            if fi is not None and int.from_bytes(m.read(fi + 12, 4), 'little'):
                return True
    return False


def lift_module(m, out, idx, entries, log):
    byaddr, injected = m.catalog()
    hooks = {m.exports[n]: fn for n, fn in HOOK_EXPORTS.get(m.name, {}).items()}
    hooks.update(HOOK_FUNCTIONS.get(m.name, {}))
    patches = PATCHES.get(m.name, {})
    log(f'[{m.name}] base=0x{m.base:08X} code=0x{m.cs:08X}-0x{m.ce:08X} IAT={len(m.iat)} '
        f'catalog={len(byaddr) - injected} seeds injected={injected}')

    md = Cs(CS_ARCH_X86, CS_MODE_32)
    md.detail = True
    lifter = Lifter(iat_map=m.iat, lifted=set(byaddr), precise_carry=True, precise_sbb=True)
    starts = {a for a in byaddr if byaddr[a].get('entry_kind') != 'alias'}
    splits = find_splits(md, m.code, m.cs, m.ce, starts)
    starts -= splits
    st = {'lifted': 0, 'errors': 0, 'no_terminator': 0, 'eh_frames': 0, 'eh_pads': 0, 'eh_catch_no_pad': 0,
          'added': 0, 'hooks': 0, 'optnone': 0}
    chunk = []

    def flush(force=False):
        nonlocal chunk, idx
        if not force:
            return
        per = CHUNK.get(m.name, 400)
        windows = {}
        for item in sorted(chunk, key=lambda c: c[1]):
            windows.setdefault(item[1] >> 16, []).append(item)
        for w, items in sorted(windows.items()):
            groups, cur, size = [], [], 0
            for item in items:
                if cur and (len(cur) >= per or size + len(item[0]) > MAX_FILE_BYTES):
                    groups.append(cur)
                    cur, size = [], 0
                cur.append(item)
                size += len(item[0])
            if cur:
                groups.append(cur)
            for k, group in enumerate(groups):
                write_chunk(out, idx, group)
                os.replace(os.path.join(out, 'recomp_%04d.c' % idx),
                           os.path.join(out, 'recomp_%s_%04X_%d.c' % (m.name, w, k)))
                idx += 1
        chunk = []

    def lift_one(addr, end, reached):
        name = 'sub_%08X' % addr
        if addr in hooks:
            body = 'extern void %s(void);\nvoid %s(void) { %s(); }\n' % (hooks[addr], name, hooks[addr])
            st['hooks'] += 1
        else:
            try:
                lo = min(reached) if reached else addr
                insns, leaders = (linear_disassemble_function(md, m.code, m.cs, lo, end, reached=reached)
                                  if end > addr else ([], None))
                if leaders is not None:
                    leaders.add(addr)
                head = [i for i in insns if i.address >= addr]
                eh = eh32.resume_points(md, m.read, head)
                if eh is not None:
                    st['eh_frames'] += 1
                    st['eh_pads'] += bool(eh)
                elif catches(m, head[:eh32.PROLOGUE_WINDOW]):
                    st['eh_catch_no_pad'] += 1
                    log(f'[{m.name}] {name} catches, but has no landing pad')
                body = (lift_function_linear(lifter, name, insns, leaders, addr, eh_resume=eh) if insns
                        else 'void %s(void) { }\n' % name)
                body = apply_replacements(body, {va: c for va, c in REPLACE.get(m.name, {}).items() if reached and va in reached})
                body = apply_patches(body, {va: c for va, c in patches.items() if reached and va in reached})
                body = sync_x87_rounding(body)
                body = i76_fixups(body)
            except Exception as e:                  # noqa: BLE001
                body = '/* ERROR %s: %s */\nvoid %s(void) { RECOMP_NOT_LIFTED(0x%08Xu); }\n' % (name, e, name, addr)
                st['errors'] += 1
                log(f'[{m.name}] error in {name}: {e}')
        if body.count('\n') >= BIG_FUNCTION_LINES.get(m.name, BIG_FUNCTION_LINES_DEFAULT) \
                and addr not in HOT_FUNCTIONS.get(m.name, ()):
            body = body.replace('void %s(void)' % name, 'RECOMP_BIG_FN void %s(void)' % name, 1)
            st['optnone'] += 1
        chunk.append((body, addr, name))
        entries.append((addr, name))
        st['lifted'] += 1
        flush()

    todo = sorted(byaddr)
    while todo:
        outside = set()
        for addr in todo:
            reached, behind, called = set(), set(), set()
            end, clean = true_extent(md, m.code, m.cs, addr, min(addr + EXTENT_REACH, m.ce), starts,
                                     reached=reached, behind=behind, called=called)
            outside |= {t for t in behind if t not in reached} | called
            st['no_terminator'] += not clean
            lift_one(addr, end, reached)
        todo = sorted(t for t in outside if m.cs <= t < m.ce and t not in byaddr)
        for t in todo:
            byaddr[t] = {'address': t, 'end': m.ce, 'calls_to': [], 'entry_kind': 'start'}
        st['added'] += len(todo)
    flush(force=True)
    return idx, st


def publish(new, out):
    os.makedirs(out, exist_ok=True)
    changed = 0
    have = set(os.listdir(new))
    for fn in os.listdir(out):
        if fn not in have:
            os.remove(os.path.join(out, fn))
            changed += 1
    for fn in sorted(have):
        src, dst = os.path.join(new, fn), os.path.join(out, fn)
        if os.path.exists(dst) and filecmp.cmp(src, dst, shallow=False):
            continue
        os.replace(src, dst)
        changed += 1
    shutil.rmtree(new)
    return changed


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--work', default=os.path.join(_HERE, 'work', 'analysis'))
    ap.add_argument('--out', default=os.path.join(_HERE, 'src', 'recomp', 'gen'))
    ap.add_argument('--modules', default=','.join(m[0] for m in MODULES))
    ap.add_argument('--check', action='store_true')
    args = ap.parse_args()
    if args.check:
        try:
            sys.exit(0 if open(os.path.join(args.out, 'lift_stamp.txt')).read().strip() == lifter_stamp() else 1)
        except OSError:
            sys.exit(1)
    want = args.modules.split(',')
    mods = [Module(args.work, *m) for m in MODULES if m[0] in want]
    final = args.out
    args.out = final.rstrip('/') + '.new'
    shutil.rmtree(args.out, ignore_errors=True)
    os.makedirs(args.out)
    t0 = time.time()
    entries, idx, stats = [], 0, {}

    def log(s):
        print(s, flush=True)
    for m in mods:
        t = time.time()
        idx, st = lift_module(m, args.out, idx, entries, log)
        st['seconds'] = round(time.time() - t)
        stats[m.name] = st
        log(f'[{m.name}] ' + ' '.join(f'{k}={v}' for k, v in st.items()))

    if len({a for a, _ in entries}) != len(entries):
        sys.exit('two modules lifted the same address: their bases overlap (tools/gen/modules.py)')
    with open(os.path.join(args.out, 'recomp_funcs.h'), 'w', newline='\n') as f:
        f.write('/* Interstate \'76 - AUTO-GENERATED by run_lift.py */\n#pragma once\n'
                '#include <stdint.h>\n\n'
                'void recomp_fldcw(uint16_t cw);\n'
                'void recomp_not_lifted(uint32_t va);\n'
                '#define RECOMP_NOT_LIFTED(va) recomp_not_lifted(va)\n\n'
                '/* host hooks called from patched lifted code */\n'
                'void i76_engine_frame_after(void);\n'
                'int i76_stepper_begin(uint32_t);\n'
                'void i76_engine_set_far(int);\n'
                'float i76_engine_substep_dt(void);\n'
                'void i76_tick_pre(uint32_t); void i76_tick_post(uint32_t);\n'
                'void i76_render_pre(void); void i76_render_post(void);\n'
                'void i76_cam_pre(void); void i76_cam_post(void);\n'
                'int i76_cam_swap_in(void); void i76_cam_swap_out(int);\n'
                'void i76_poetry_hand_3d(uint32_t);\n'
                'void i76_terrain_hull_fix(uint32_t, int);\n'
                'int i76_tick20(void); int i76_tickai(void);\n'
                'float i76_rate_cloud_u(void); float i76_rate_cloud_v(void);\n'
                'float i76_rate_cam(void); float i76_rate_zoom(void);\n'
                'float i76_rate_thr_up(void); float i76_rate_thr_dn(void);\n'
                'float i76_step20_dt(void); float i76_smoke_t(void);\n'
                'int i76_sound_gate(uint32_t, uint32_t);\n'
                'int i76_radar_gate(void); int i76_wmiss_gate(void);\n'
                'void i76_flame_dmg_ok(int); int i76_flame_dmg_allowed(void);\n'
                'float i76_ai_gain_rate(void); float i76_ai_gain_dt(void);\n'
                'int i76_aifire_should_call(uint32_t); int i76_aifire_result(uint32_t);\n'
                'void i76_aifire_store(uint32_t, int);\n'
                'int i76_ai_backaway_stamp(void);\n'
                'void i76_skid_hb_enter(uint32_t); void i76_skid_hb_release(uint32_t);\n'
                'void i76_ai_ease_pre(uint32_t); void i76_ai_ease_post(uint32_t);\n'
                'void i76_radar_turn_pre(uint32_t);\n'
                'int i76_hazard_step_begin(void); void i76_hazard_step_end(void);\n'
                'int i76_canister_step_pre(uint32_t);\n'
                'uint32_t i76_terrain_lod_a(uint32_t); uint32_t i76_terrain_lod_b(uint32_t);\n'
                'uint32_t i76_terrain_tex_mul5(void); int i76_terrain_vertex_over(void);\n'
                'uint32_t i76_clutter_table_start(void); uint32_t i76_clutter_table_end(void);\n'
                'uint32_t i76_clutter_pool_size(void); uint32_t i76_road_pool_size(void);\n'
                'int i76_clutter_pool_full(void); int i76_road_node_overflow(uint32_t);\n'
                'void i76_hud_gauge_pre(void); void i76_hud_gauge_post(void);\n'
                'void i76_hud_quad_pre(uint32_t, uint32_t, uint32_t);\n'
                'void i76_hud_rect_pre(uint32_t);\n'
                'float i76_coll_dt(void); float i76_coll_accept_dt(void);\n'
                'uint32_t i76_display_render_w(void); uint32_t i76_display_render_h(void);\n'
                'uint32_t i76_display_render_w_bits(void); uint32_t i76_display_render_h_bits(void);\n'
                'uint32_t i76_display_render_wm1_bits(void); uint32_t i76_display_render_hm1_bits(void);\n'
                'uint32_t i76_zoom_mask_rle(uint32_t);\n'
                'void i76_coll_pass_enter(void); void i76_coll_pass_leave(void);\n'
                'int i76_coll_dup(void);\n'
                'void i76_coll_shapes_pre(uint32_t); void i76_coll_shapes_post(int);\n\n'
                '#if defined(__clang__)\n'
                '#define RECOMP_BIG_FN __attribute__((optnone, noinline))\n'
                '#elif defined(__GNUC__)\n'
                '#define RECOMP_BIG_FN __attribute__((optimize("O0"), noinline))\n'
                '#else\n'
                '#define RECOMP_BIG_FN\n'
                '#endif\n\n')
        for a, n in entries:
            f.write('void %s(void);\n' % n)
    with open(os.path.join(args.out, 'recomp_dispatch.c'), 'w', newline='\n') as f:
        f.write('/* Interstate \'76 - AUTO-GENERATED by run_lift.py */\n'
                '#include "recomp_types.h"\n#include "recomp_funcs.h"\n\n'
                'const recomp_dispatch_entry_t recomp_dispatch_table[] = {\n')
        for a, n in sorted(entries):
            f.write('    { 0x%08Xu, %s },\n' % (a, n))
        f.write('};\nconst uint32_t recomp_dispatch_count = %d;\n' % len(entries))
    with open(os.path.join(args.out, 'recomp_target.h'), 'w', newline='\n') as f:
        f.write('/* Generated by run_lift.py: the modules this build runs. */\n#pragma once\n'
                '#define I76_TITLE "%s"\n' % TITLE)
        f.write('#define I76_MODULE_COUNT %d\n' % len(mods))
        f.write('/* file (in the game folder), base, entry, PE timestamp, loaded by the game\n'
                ' * (LoadLibrary) rather than at the start */\n#define I76_MODULES { \\\n')
        for m in mods:
            f.write('    { "%s", 0x%08Xu, 0x%08Xu, 0x%08Xu, %d }, \\\n'
                    % (m.file.replace('/', '\\\\'), m.base, m.entry, m.stamp, m.name in ON_DEMAND))
        f.write('}\n')
    lines = sum(sum(1 for _ in open(os.path.join(args.out, fn), encoding='utf-8', errors='replace'))
                for fn in os.listdir(args.out) if fn.endswith(('.c', '.h')))
    stats['total'] = {'functions': len(entries), 'files': idx, 'lines': lines,
                      'seconds': round(time.time() - t0)}
    json.dump(stats, open(os.path.join(args.work, 'lift_stats.json'), 'w'), indent=1)
    open(os.path.join(args.out, 'lift_stamp.txt'), 'w').write(lifter_stamp() + '\n')
    changed = publish(args.out, final)
    print(f'[*] {changed} of {len(os.listdir(final))} files changed in {final}')
    print('=' * 60)
    for name, st in stats.items():
        if name != 'total':
            print(f'  {name:8} lifted {st["lifted"]:6}  errors {st["errors"]}  no terminator {st["no_terminator"]}'
                  f'  EH frames with catches {st["eh_pads"]} (no landing pad: {st["eh_catch_no_pad"]})')
    print('  %s lines of C in %d files, %ds' % (format(lines, ','), idx, time.time() - t0))
    print('=' * 60)


if __name__ == '__main__':
    main()
