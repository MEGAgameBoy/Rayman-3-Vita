#!/usr/bin/env python3
"""Build a minimal GameCube disc image (GCM) from a DOL and a set of files.

Layout follows the real format: disc header with magic 0xC2339F3D at 0x1C,
DOL/FST offsets at 0x420, BI2 at 0x440, FST with a string table, file data
32-byte aligned. Used to test the runtime's boot and DI paths without any
commercial game data.

usage: mkgcm.py GAMEID out.iso main.dol [name=path ...]
"""
import struct
import sys


def build(game_id, out, dol_path, files):
    dol = open(dol_path, 'rb').read()
    hdr = bytearray(0x2440)
    hdr[0:6] = game_id.encode()[:6].ljust(6, b'0')
    struct.pack_into('>I', hdr, 0x1C, 0xC2339F3D)
    hdr[0x20:0x20 + 32] = b'r3vita test disc'.ljust(32, b'\0')
    pos = 0x10000
    dol_off = pos
    pos += (len(dol) + 0x7FFF) & ~0x7FFF
    # build a directory tree from "dir/sub/name" paths
    tree = {}
    for name, blob in files:
        parts = name.split('/')
        node = tree
        for d in parts[:-1]:
            node = node.setdefault(d + '/', {})
        node[parts[-1]] = blob
    entries = [None]            # index 0 = root, filled at the end
    names = bytearray(b'\0')
    data = []                   # (entry index, blob)
    def add_dir(node, parent):
        for key in sorted(node, key=lambda k: k.lower()):
            noff = len(names)
            names.extend(key.rstrip('/').encode() + b'\0')
            if key.endswith('/'):
                idx = len(entries)
                entries.append([1, noff, parent, 0])
                add_dir(node[key], idx)
                entries[idx][3] = len(entries)       # next = first entry after the dir
            else:
                entries.append([0, noff, 0, len(node[key])])
                data.append((len(entries) - 1, node[key]))
    add_dir(tree, 0)
    entries[0] = [1, 0, 0, len(entries)]
    data_start = pos + 0x8000
    dpos = data_start
    file_offs = []
    for idx, blob in data:
        entries[idx][2] = dpos
        file_offs.append(dpos)
        dpos += (len(blob) + 31) & ~31
    fst = bytearray()
    for kind, noff, a, b in entries:
        fst += struct.pack('>III', (kind << 24) | noff, a, b)
    fst += names
    files = [(None, blob) for _, blob in data]
    fst_off = pos
    struct.pack_into('>IIII', hdr, 0x420, dol_off, fst_off, len(fst), len(fst))
    img = bytearray(dpos)
    img[0:len(hdr)] = hdr
    img[dol_off:dol_off + len(dol)] = dol
    img[fst_off:fst_off + len(fst)] = fst
    for (name, blob), off in zip(files, file_offs):
        img[off:off + len(blob)] = blob
    open(out, 'wb').write(img)


if __name__ == '__main__':
    gid, out, dolp = sys.argv[1:4]
    fl = []
    for spec in sys.argv[4:]:
        n, p = spec.split('=', 1)
        fl.append((n, open(p, 'rb').read()))
    build(gid, out, dolp, fl)
