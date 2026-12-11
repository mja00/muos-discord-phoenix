"""Sets DT_FINI_ARRAYSZ to 0 in a 64-bit little-endian ELF shared library, so its destructors never run."""

import struct
import sys

DT_NULL, DT_FINI_ARRAYSZ, PT_DYNAMIC = 0, 28, 2

path = sys.argv[1]
with open(path, "r+b") as elf:
    data = bytearray(elf.read())
    if data[:4] != b"\x7fELF" or data[4] != 2 or data[5] != 1:
        sys.exit(f"{path}: not a 64-bit little-endian ELF")
    phoff, = struct.unpack_from("<Q", data, 0x20)
    phentsize, phnum = struct.unpack_from("<HH", data, 0x36)
    for i in range(phnum):
        p_type, _, p_offset, _, _, p_filesz = struct.unpack_from("<IIQQQQ", data, phoff + i * phentsize)
        if p_type != PT_DYNAMIC:
            continue
        for entry in range(p_offset, p_offset + p_filesz, 16):
            tag, value = struct.unpack_from("<qQ", data, entry)
            if tag == DT_NULL:
                break
            if tag == DT_FINI_ARRAYSZ:
                struct.pack_into("<qQ", data, entry, tag, 0)
                elf.seek(0)
                elf.write(data)
                sys.exit(0)
    sys.exit(f"{path}: no DT_FINI_ARRAYSZ")
