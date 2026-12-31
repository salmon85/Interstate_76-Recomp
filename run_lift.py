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
        # Rear-view mirror: 100 m far clip -> 1000 m so it shows the same world.
        0x0044553C: 'MEM32(esp) = 0x447A0000u;',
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
        # Validate/sync the fullscreen/API/FPS flags after I76PLYR.DEF is loaded.
        0x0049726F: '{ extern void i76_display_on_config_load(void); i76_display_on_config_load(); }',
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
