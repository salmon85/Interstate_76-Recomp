"""Write a DLL moved to another base, its relocations applied.

    python3 tools/gen/rebase.py game/Scripts.dll 0x01000000 work/analysis/scripts/Scripts.dll
"""
import os
import struct
import sys

import pefile


def rebase(src, base, dst):
    data = bytearray(open(src, 'rb').read())
    pe = pefile.PE(data=bytes(data), fast_load=True)
    old = pe.OPTIONAL_HEADER.ImageBase
    if old != base:
        pe.parse_data_directories(directories=[pefile.DIRECTORY_ENTRY['IMAGE_DIRECTORY_ENTRY_BASERELOC']])
        if not hasattr(pe, 'DIRECTORY_ENTRY_BASERELOC'):
            raise SystemExit(f'{src} has no relocations: it cannot move')
        delta = (base - old) & 0xFFFFFFFF
        for block in pe.DIRECTORY_ENTRY_BASERELOC:
            for e in block.entries:
                if e.type == 0:
                    continue
                if e.type != 3:
                    raise SystemExit(f'{src}: relocation type {e.type} at RVA 0x{e.rva:X}')
                off = pe.get_offset_from_rva(e.rva)
                v = struct.unpack_from('<I', data, off)[0]
                struct.pack_into('<I', data, off, (v + delta) & 0xFFFFFFFF)
        struct.pack_into('<I', data, pe.OPTIONAL_HEADER.get_file_offset() + 28, base)    # ImageBase
    os.makedirs(os.path.dirname(os.path.abspath(dst)), exist_ok=True)
    with open(dst, 'wb') as f:
        f.write(data)


if __name__ == '__main__':
    if len(sys.argv) != 4:
        raise SystemExit(__doc__)
    rebase(sys.argv[1], int(sys.argv[2], 0), sys.argv[3])
