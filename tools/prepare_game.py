#!/usr/bin/env python3
"""Prepare a work directory from YOUR GameCube disc image.

usage: prepare_game.py disc.iso WORKDIR [--list]

  - checks the disc header, prints the game ID
  - extracts main.dol (exactly as stored on the disc) and its SHA-1
  - finds OSSaveContext/OSLoadContext and writes WORKDIR/game.toml, keeping
    any [functions]/[jumptables] entries from config/<GAMEID>.toml when that
    config was made for the same main.dol
  - extracts the REL modules (*.rel) the game links at run time and gives
    each a fixed address just below the FST, for the recompiler ([[rel]])
  - --list prints the disc's file table
"""
import hashlib
import os
import re
import struct
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def be32(b, o):
    return struct.unpack_from('>I', b, o)[0]


def read_at(f, off, n):
    f.seek(off)
    return f.read(n)


def dol_size(hdr):
    end = 0x100
    for i in range(18):
        off, size = be32(hdr, 4 * i), be32(hdr, 0x90 + 4 * i)
        if size:
            end = max(end, off + size)
    return end


def list_fst(f, fst_off, fst_size):
    fst = read_at(f, fst_off, fst_size)
    n = be32(fst, 8)
    strtab = n * 12
    out = []
    def name(i):
        no = be32(fst, i * 12) & 0xFFFFFF
        return fst[strtab + no:fst.index(b'\0', strtab + no)].decode('latin-1')
    def walk(start, end, prefix):
        i = start
        while i < end:
            word = be32(fst, i * 12)
            if word >> 24:                         # directory
                nxt = be32(fst, i * 12 + 8)
                walk(i + 1, nxt, prefix + name(i) + '/')
                i = nxt
            else:
                out.append((prefix + name(i), be32(fst, i * 12 + 4), be32(fst, i * 12 + 8)))
                i += 1
    walk(1, n, '/')
    return out


def main():
    if len(sys.argv) < 3:
        print(__doc__)
        return 2
    iso, work = sys.argv[1], sys.argv[2]
    os.makedirs(work, exist_ok=True)
    with open(iso, 'rb') as f:
        hdr = read_at(f, 0, 0x440)
        if len(hdr) < 0x440 or be32(hdr, 0x1C) != 0xC2339F3D:
            print('error: not a GameCube disc image (missing magic at 0x1C)')
            return 1
        game_id = hdr[:6].decode('latin-1')
        title = hdr[0x20:0x60].split(b'\0')[0].decode('latin-1', 'replace')
        dol_off, fst_off, fst_size = be32(hdr, 0x420), be32(hdr, 0x424), be32(hdr, 0x428)
        dol_hdr = read_at(f, dol_off, 0x100)
        dol = read_at(f, dol_off, dol_size(dol_hdr))
        files = list_fst(f, fst_off, fst_size)
        fst_max = be32(hdr, 0x42C)
        rels = []
        for path, off, size in files:
            if path.lower().endswith('.rel') and size >= 0x40:
                rels.append((path, read_at(f, off, size)))
    dol_path = os.path.join(work, 'main.dol')
    with open(dol_path, 'wb') as out:
        out.write(dol)
    sha1 = hashlib.sha1(dol).hexdigest()
    print(f'disc: {game_id}  "{title}"  ({len(files)} files)')
    print(f'main.dol: {len(dol)} bytes, sha1 {sha1}')
    if '--list' in sys.argv:
        for path, off, size in files:
            print(f'  {off:10d} {size:10d}  {path}')

    finder = subprocess.run([sys.executable, os.path.join(ROOT, 'tools', 'find_os_symbols.py'), dol_path],
                            capture_output=True, text=True)
    os_cfg = finder.stdout
    if finder.returncode:
        print('warning: OS context routines not found uniquely:\n' + os_cfg)

    # keep game-specific analysis hints if the shipped config matches this DOL
    keep = ''
    shipped = os.path.join(ROOT, 'config', f'{game_id}.toml')
    if os.path.exists(shipped):
        text = open(shipped).read()
        if sha1 in text:
            for sect in ('functions', 'jumptables'):
                m = re.search(rf'^\[{sect}\].*?(?=^\[|\Z)', text, re.S | re.M)
                if m:
                    keep += m.group(0).rstrip() + '\n\n'
            print(f'using hints from config/{game_id}.toml')
    # REL modules: same FST placement as the runtime's boot code, modules packed
    # downwards from just below the BI2 copy, each followed by its BSS.
    fst_addr = (0x81800000 - max(fst_max, fst_size)) & ~31
    top = ((fst_addr - 0x2000) & ~31) & ~0xFF
    rel_cfg = ''
    for path, data in rels:
        name = os.path.basename(path)
        with open(os.path.join(work, name), 'wb') as out:
            out.write(data)
        bss_size = be32(data, 0x20)
        need = ((len(data) + 31) & ~31) + ((bss_size + 31) & ~31)
        base = (top - need) & ~0xFF
        bss = (base + len(data) + 31) & ~31
        top = base
        rel_cfg += (f'\n[[rel]]\nfile = "{name}"\nbase = 0x{base:08X}\nbss = 0x{bss:08X}\n'
                    f'sha1 = "{hashlib.sha1(data).hexdigest()}"\n')
        print(f'REL module {path}: {len(data)} bytes + {bss_size} BSS, recompiled at {base:08X}')
    # version-specific speed-ups ([speedups] of the shipped config): only when
    # main.dol and the film module are exactly the ones they were made for
    extra_hooks, unchecked = '', ''
    if os.path.exists(shipped) and sha1 in open(shipped).read():
        try:
            import tomllib
        except ImportError:
            import tomli as tomllib
        sp = tomllib.load(open(shipped, 'rb')).get('speedups', {})
        rel_ok = any(hashlib.sha1(data).hexdigest() == sp.get('rel_sha1') for _, data in rels) and \
            f'base = 0x{sp.get("rel_base", 0):08X}' in rel_cfg
        if sp and rel_ok:
            extra_hooks = ''.join(f'{k} = "{v}"\n' for k, v in sp.get('hooks', {}).items())
            if sp.get('unchecked'):
                unchecked = 'unchecked = [' + ', '.join(f'[0x{a:08X}, 0x{b:08X}]' for a, b in sp['unchecked']) + ']\n'
            print('using the speed-ups for this version (film colour conversion and decoder)')
        elif sp:
            print('note: the film module differs from the one the speed-ups were made for: not used')
    cfg_path = os.path.join(work, 'game.toml')
    with open(cfg_path, 'w') as out:
        out.write(f'# generated by prepare_game.py for {game_id}, main.dol sha1 {sha1}\n')
        out.write(f'[recomp]\nfuncs_per_file = 300\nsha1 = "{sha1}"\n{unchecked}\n')
        out.write(keep)
        out.write(os_cfg.rstrip('\n') + '\n')          # ends with the [hooks] table
        out.write(extra_hooks)
        out.write(rel_cfg)
    print(f'wrote {dol_path} and {cfg_path}')
    return 0


if __name__ == '__main__':
    sys.exit(main())
