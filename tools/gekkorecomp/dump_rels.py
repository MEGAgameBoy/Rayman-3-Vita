"""Writes the REL modules a game config lists, linked at their fixed bases as
the recompiler links them, as raw sections plus an index (ADDR:path lines).
Used by the translator tests (xlate/test) to place them in guest memory; the
output is the player's own game code and stays in the work directory.

    python3 tools/gekkorecomp/dump_rels.py main.dol game.toml WORKDIR
"""
import os
import sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..'))
from tools.gekkorecomp.binfile import link_rel          # noqa: E402
from tools.gekkorecomp.recomp import load_config        # noqa: E402


def main():
    dol, toml, work = sys.argv[1:4]
    cfg = load_config(toml)
    out = []
    for r in cfg.get('rel', []):
        path = os.path.join(os.path.dirname(os.path.abspath(dol)), os.path.basename(r['file']))
        if not os.path.exists(path):
            continue
        m = link_rel(path, r['base'], r['bss'])
        for k, sec in enumerate(m.sections):
            f = os.path.join(work, f'rel_{r["base"]:08X}_{k}.bin')
            with open(f, 'wb') as fh:
                fh.write(bytes(sec.data))
            out.append(f'{sec.addr:08X}:{f}')
    with open(os.path.join(work, 'extra.txt'), 'w') as fh:
        fh.write('\n'.join(out) + '\n')


if __name__ == '__main__':
    main()
