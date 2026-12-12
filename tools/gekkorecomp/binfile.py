"""Executable loaders: GameCube DOL and 32-bit big-endian PowerPC ELF.

Both produce an `Image`: a list of loadable sections (address, bytes, is_code),
an entry point and an optional BSS range. The ELF path exists so the
recompiler can be tested against programs built with powerpc-linux-gnu-gcc and
run under qemu-ppc; the DOL path is what a GameCube game uses.
"""

import struct
from dataclasses import dataclass


@dataclass
class Section:
    addr: int
    data: bytes
    code: bool
    name: str = ''

    @property
    def end(self):
        return self.addr + len(self.data)


@dataclass
class Image:
    sections: list
    entry: int
    bss_addr: int = 0
    bss_size: int = 0
    symbols: dict = None        # addr -> name (ELF only, optional)

    def code_sections(self):
        return [s for s in self.sections if s.code]

    def find(self, addr):
        for s in self.sections:
            if s.addr <= addr < s.end:
                return s
        return None

    def is_code(self, addr):
        s = self.find(addr)
        return bool(s and s.code)

    def read32(self, addr):
        s = self.find(addr)
        if not s or addr + 4 > s.end:
            return None
        o = addr - s.addr
        return struct.unpack_from('>I', s.data, o)[0]


def load_dol(path):
    with open(path, 'rb') as f:
        raw = f.read()
    if len(raw) < 0x100:
        raise ValueError('file too small for a DOL header')
    offs = struct.unpack_from('>18I', raw, 0x00)
    addrs = struct.unpack_from('>18I', raw, 0x48)
    sizes = struct.unpack_from('>18I', raw, 0x90)
    bss_addr, bss_size, entry = struct.unpack_from('>3I', raw, 0xD8)
    secs = []
    for i in range(18):
        if sizes[i] == 0:
            continue
        code = i < 7
        name = f'text{i}' if code else f'data{i - 7}'
        data = raw[offs[i]:offs[i] + sizes[i]]
        if len(data) != sizes[i]:
            raise ValueError(f'{name}: truncated section')
        secs.append(Section(addrs[i], data, code, name))
    return Image(secs, entry, bss_addr, bss_size)


def load_elf(path):
    with open(path, 'rb') as f:
        raw = f.read()
    if raw[:4] != b'\x7fELF' or raw[4] != 1 or raw[5] != 2:
        raise ValueError('expected a 32-bit big-endian ELF')
    (e_type, e_machine, _, e_entry, e_phoff, e_shoff, _, _, e_phentsize,
     e_phnum, e_shentsize, e_shnum, e_shstrndx) = struct.unpack_from('>HHIIIIIHHHHHH', raw, 16)
    if e_machine != 20:
        raise ValueError('not a PowerPC ELF')
    secs = []
    bss_lo, bss_hi = None, None
    # Use section headers so code and data are separated precisely.
    shdrs = []
    for i in range(e_shnum):
        shdrs.append(struct.unpack_from('>10I', raw, e_shoff + i * e_shentsize))
    strtab = shdrs[e_shstrndx]
    def sname(off):
        s = raw[strtab[4] + off:]
        return s[:s.index(b'\0')].decode()
    symbols = {}
    for sh in shdrs:
        name_off, typ, flags, addr, off, size = sh[:6]
        name = sname(name_off)
        if not (flags & 2) or size == 0:       # SHF_ALLOC
            continue
        if typ == 8:                           # SHT_NOBITS
            lo, hi = addr, addr + size
            bss_lo = lo if bss_lo is None else min(bss_lo, lo)
            bss_hi = hi if bss_hi is None else max(bss_hi, hi)
            continue
        code = bool(flags & 4)                 # SHF_EXECINSTR
        secs.append(Section(addr, raw[off:off + size], code, name))
    for sh in shdrs:
        if sh[1] != 2:                         # SHT_SYMTAB
            continue
        link = shdrs[sh[6]]
        for j in range(sh[5] // 16):
            st_name, st_value, st_size, st_info, _, st_shndx = struct.unpack_from(
                '>IIIBBH', raw, sh[4] + j * 16)
            if (st_info & 15) == 2 and st_value:   # STT_FUNC
                s = raw[link[4] + st_name:]
                symbols[st_value] = s[:s.index(b'\0')].decode()
    return Image(secs, e_entry, bss_lo or 0, (bss_hi - bss_lo) if bss_lo else 0, symbols)


# ---- REL modules ---------------------------------------------------------
#
# A REL is relocatable code a game loads at run time (OSLink). To recompile
# one statically it is linked here at a fixed address, exactly as OSLink would
# link it there; the runtime then makes sure the game's OSLink call puts the
# module at that same address (see hle_OSLink in the runtime).

R_PPC_ADDR32, R_PPC_ADDR24, R_PPC_ADDR16, R_PPC_ADDR16_LO, R_PPC_ADDR16_HI, R_PPC_ADDR16_HA = 1, 2, 3, 4, 5, 6
R_PPC_ADDR14, R_PPC_ADDR14_BRTAKEN, R_PPC_ADDR14_BRNTAKEN, R_PPC_REL24, R_PPC_REL14 = 7, 8, 9, 10, 11
R_DOLPHIN_NOP, R_DOLPHIN_SECTION, R_DOLPHIN_END = 201, 202, 203


@dataclass
class RelModule:
    id: int
    base: int
    bss: int
    size: int               # file size: bytes the game loads
    bss_size: int
    entries: list           # prolog, epilog, unresolved (absolute, 0 if none)
    raw: bytes              # the unlinked file, as the game reads it
    linked: bytes           # the file after linking at `base`
    sections: list          # Section list (code/data at base + offset, bss zeroed)


def link_rel(path, base, bss):
    with open(path, 'rb') as f:
        raw = f.read()
    (mid, _, _, nsec, sinfo, _, _, version, bss_size, rel_off, imp_off, imp_size) = struct.unpack_from('>12I', raw, 0)
    pro_s, epi_s, unr_s = raw[0x30], raw[0x31], raw[0x32]
    pro, epi, unr = struct.unpack_from('>3I', raw, 0x34)
    if version >= 2:
        align, bss_align = struct.unpack_from('>2I', raw, 0x40)
        if (align and base % align) or (bss_align and bss % bss_align):
            raise ValueError(f'{path}: base/bss not aligned to {align}/{bss_align}')
    secinfo = [struct.unpack_from('>2I', raw, sinfo + 8 * i) for i in range(nsec)]
    sec_addr = []
    for off, size in secinfo:
        if off & ~1:
            sec_addr.append(base + (off & ~1))
        elif size:
            sec_addr.append(bss)              # the BSS section
        else:
            sec_addr.append(0)
    img = bytearray(raw)

    def put32(a, v):
        struct.pack_into('>I', img, a - base, v & 0xFFFFFFFF)

    def get32(a):
        return struct.unpack_from('>I', img, a - base)[0]

    def put16(a, v):
        struct.pack_into('>H', img, a - base, v & 0xFFFF)

    for i in range(imp_size // 8):
        imp_id, off = struct.unpack_from('>2I', raw, imp_off + 8 * i)
        if imp_id not in (0, mid):
            raise ValueError(f'{path}: imports from module {imp_id}, which is not supported')
        p = 0
        while True:
            d, typ, sec, addend = struct.unpack_from('>HBBI', raw, off)
            off += 8
            p += d
            if typ == R_DOLPHIN_END:
                break
            if typ == R_DOLPHIN_SECTION:
                p = sec_addr[sec]
                continue
            if typ in (0, R_DOLPHIN_NOP):
                continue
            x = addend if imp_id == 0 else sec_addr[sec] + addend
            if not (base <= p < base + len(raw)):
                raise ValueError(f'{path}: relocation outside the module at {p:08X}')
            if typ == R_PPC_ADDR32:
                put32(p, x)
            elif typ == R_PPC_ADDR24:
                put32(p, (get32(p) & ~0x03FFFFFC) | (x & 0x03FFFFFC))
            elif typ == R_PPC_ADDR16:
                put16(p, x)
            elif typ == R_PPC_ADDR16_LO:
                put16(p, x)
            elif typ == R_PPC_ADDR16_HI:
                put16(p, x >> 16)
            elif typ == R_PPC_ADDR16_HA:
                put16(p, (x >> 16) + (1 if x & 0x8000 else 0))
            elif typ in (R_PPC_ADDR14, R_PPC_ADDR14_BRTAKEN, R_PPC_ADDR14_BRNTAKEN):
                put32(p, (get32(p) & ~0xFFFC) | (x & 0xFFFC))
            elif typ == R_PPC_REL24:
                put32(p, (get32(p) & ~0x03FFFFFC) | ((x - p) & 0x03FFFFFC))
            elif typ == R_PPC_REL14:
                put32(p, (get32(p) & ~0xFFFC) | ((x - p) & 0xFFFC))
            else:
                raise ValueError(f'{path}: unknown relocation type {typ}')
    entries = [(sec_addr[s] + v) if v or s else 0 for s, v in ((pro_s, pro), (epi_s, epi), (unr_s, unr))]
    secs = []
    for i, (off, size) in enumerate(secinfo):
        if not size:
            continue
        if off & ~1:
            o = off & ~1
            secs.append(Section(base + o, bytes(img[o:o + size]), bool(off & 1), f'rel{mid}_{i}'))
        else:
            secs.append(Section(bss, bytes(size), False, f'rel{mid}_bss'))
    return RelModule(mid, base, bss, len(raw), bss_size, entries, raw, bytes(img), secs)


def load(path):
    with open(path, 'rb') as f:
        magic = f.read(4)
    return load_elf(path) if magic == b'\x7fELF' else load_dol(path)
