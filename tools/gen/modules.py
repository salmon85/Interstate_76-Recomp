"""The modules lifted, where each is mapped, and which build of each.

Bases are fixed (a lifted module's code names its own addresses) and must
not overlap. I76.EXE keeps its own: it has no relocations, and occupies
0x00400000 to 0x0066B000. Every DLL moves (rebase) to a slot of its own
from 0x01000000, below 0x10000000 where win32hle puts the guest's heap:

- I76SHELL.DLL   the front-end shell (ShellMain), loaded by I76.EXE on demand
- STRLKUP.DLL    string table lookup, imported by I76.EXE statically
- ZDX5DRAW.DLL   the DirectDraw software 3D renderer, loaded on demand
- ZGLIDE.DLL     the 3dfx Glide 3D renderer plugin, loaded on demand

The Nitro Pack's 1998 build (I76.EXE 1,050,624 bytes, 1998-02-19).

    python3 tools/gen/modules.py            # the table, checked on its own
    python3 tools/gen/modules.py GAME       # and against a game folder
"""
import os
import sys

# name, file in the game folder (/ between folders), base, SizeOfImage,
# PE timestamp of the build supported.
MODULES = (
    ('game',    'I76.EXE',       0x00400000, 0x0026B000, 0x34ECB06C),
    ('shell',   'I76SHELL.DLL',  0x01000000, 0x00100000, 0x34EBBEF4),
    ('strlkup', 'STRLKUP.DLL',   0x01400000, 0x00012000, 0x338B5E9B),
    ('zdx5',    'ZDX5DRAW.DLL',  0x01800000, 0x0007A000, 0x34E6689D),
    ('zglide',  'ZGLIDE.DLL',    0x01C00000, 0x0018B000, 0x34F77CBA),
)

# Modules loaded with LoadLibrary rather than at the start.
ON_DEMAND = {'shell', 'zdx5', 'zglide'}

LOWEST, HEAP = 0x00400000, 0x10000000


def by_name(name):
    for m in MODULES:
        if m[0] == name:
            return m
    raise KeyError(name)


def check(game=None):
    spans = sorted((base, base + size, name) for name, _, base, size, _ in MODULES)
    for (_, a1, an), (b0, _, bn) in zip(spans, spans[1:]):
        if a1 > b0:
            raise SystemExit(f'{an} overlaps {bn}')
    if spans[0][0] < LOWEST or spans[-1][1] > HEAP:
        raise SystemExit(f'outside 0x{LOWEST:08X}..0x{HEAP:08X}')
    if game:
        import pefile
        for name, file, _, size, stamp in MODULES:
            pe = pefile.PE(os.path.join(game, file), fast_load=True)
            got = (pe.OPTIONAL_HEADER.SizeOfImage, pe.FILE_HEADER.TimeDateStamp)
            if got != (size, stamp):
                raise SystemExit(f'{file}: size 0x{got[0]:X}, stamp 0x{got[1]:08X}; '
                                 f'this project lifts size 0x{size:X}, stamp 0x{stamp:08X}')
    print(f'{len(MODULES)} modules, no overlaps, 0x{spans[0][0]:08X}..0x{spans[-1][1]:08X}'
          + (f', all as in {game}' if game else ''))


if __name__ == '__main__':
    check(sys.argv[1] if len(sys.argv) > 1 else None)
