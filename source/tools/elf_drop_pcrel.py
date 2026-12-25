"""Drop the PC-relative relocations (R_ARM_THM_CALL, R_ARM_THM_JUMP24, R_ARM_CALL, R_ARM_JUMP24, R_ARM_PREL31,
R_ARM_REL32, R_ARM_THM_JUMP11/8) from an ARM ELF linked with -q, in place, before vita-elf-create.

The linker has resolved them, and within one segment they need nothing at load time; vita-elf-create keeps
only what the loader must patch. With ~400k relocations vita-elf-create 2026.08 corrupts its heap
(0xC0000374) right at some size limit (r95: 96 relocations past a build that converted), so the ~100k
PC-relative ones go first. A relocation between segments would be reported and kept.

    py -3 tools/elf_drop_pcrel.py <elf>
"""
import struct, sys

PCREL = {10, 28, 29, 30, 42, 102, 103, 3}   # THM_CALL, CALL, JUMP24, THM_JUMP24, PREL31, THM_JUMP11, THM_JUMP8, REL32

def main(path):
    b = bytearray(open(path, 'rb').read())
    assert b[:4] == b'\x7fELF' and b[4] == 1 and b[5] == 1, 'ELF32 little-endian only'
    shoff, = struct.unpack_from('<I', b, 0x20)
    shentsize, shnum = struct.unpack_from('<HH', b, 0x2E)
    secs = [struct.unpack_from('<10I', b, shoff + i * shentsize) for i in range(shnum)]
    # segment of an address: the PT_LOAD containing it
    phoff, = struct.unpack_from('<I', b, 0x1C)
    phentsize, phnum = struct.unpack_from('<HH', b, 0x2A)
    loads = []
    for i in range(phnum):
        p_type, p_off, p_va, p_pa, p_fs, p_ms = struct.unpack_from('<6I', b, phoff + i * phentsize)
        if p_type == 1: loads.append((p_va, p_va + p_ms))
    def seg(a):
        for k, (lo, hi) in enumerate(loads):
            if lo <= a < hi: return k
        return -1
    total = dropped = kept_cross = 0
    for i, s in enumerate(secs):
        name, typ, flags, addr, off, size, link, info, align, entsize = s
        if typ != 9 or entsize != 8: continue             # SHT_REL
        target = secs[info]
        if not (target[2] & 2): continue                  # relocations of a non-allocated section: left alone
        symtab = secs[link]
        out = bytearray()
        for k in range(size // 8):
            r_off, r_info = struct.unpack_from('<II', b, off + k * 8)
            total += 1
            t = r_info & 0xFF
            if t in PCREL:
                sym = r_info >> 8
                st_value, = struct.unpack_from('<I', b, symtab[4] + sym * 16 + 4)
                st_shndx, = struct.unpack_from('<H', b, symtab[4] + sym * 16 + 14)
                if st_shndx != 0 and seg(st_value) not in (-1, seg(r_off)):
                    kept_cross += 1                        # across segments: the loader would need it
                else:
                    dropped += 1
                    continue
            out += struct.pack('<II', r_off, r_info)
        b[off:off + len(out)] = out
        struct.pack_into('<I', b, shoff + i * shentsize + 20, len(out))   # sh_size
    open(path, 'wb').write(b)
    print('%s: %d relocations in allocated sections, %d PC-relative dropped, %d kept (across segments)'
          % (path, total, dropped, kept_cross))

if __name__ == '__main__':
    main(sys.argv[1])
