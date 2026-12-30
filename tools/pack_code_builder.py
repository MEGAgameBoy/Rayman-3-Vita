#!/usr/bin/env python3
"""Makes the one-file code builder: build_code.py with the tools it needs inside.

    python3 tools/pack_code_builder.py [out.py]     (default: Rayman3Vita_code_builder.py)

Only the builder's own sources go in: no game data. The same sources always give
the same file.
"""

import base64
import glob
import io
import os
import sys
import zipfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
FILES = ["LICENSE", "tools/prepare_game.py", "tools/find_os_symbols.py", "tools/make_code_file.py",
         "tools/gekkorecomp/*.py", "config/GRHP41.toml", "runtime/include/*.h",
         "runtime/src/gc/xl_imports.txt", "runtime/src/gc/xl_module_abi.c", "runtime/src/game/*.c"]


def main():
    out = sys.argv[1] if len(sys.argv) > 1 else "Rayman3Vita_code_builder.py"
    buf = io.BytesIO()
    n = 0
    with zipfile.ZipFile(buf, "w", zipfile.ZIP_DEFLATED, compresslevel=9) as z:
        for pat in FILES:
            for p in sorted(glob.glob(os.path.join(ROOT, *pat.split("/")))):
                info = zipfile.ZipInfo(os.path.relpath(p, ROOT).replace(os.sep, "/"), (2000, 1, 1, 0, 0, 0))
                info.compress_type = zipfile.ZIP_DEFLATED
                with open(p, "rb") as f:
                    z.writestr(info, f.read())
                n += 1
    text = base64.b64encode(buf.getvalue()).decode()
    lines = "\n".join(text[i:i + 110] for i in range(0, len(text), 110))
    with open(os.path.join(ROOT, "build_code.py"), encoding="utf-8") as f:
        src = f.read()
    mark = '\nPACKED = ""\n'
    if src.count(mark) != 1:
        sys.exit("build_code.py: the PACKED line wasn't found")
    with open(out, "w", encoding="utf-8", newline="\n") as f:
        f.write(src.replace(mark, '\nPACKED = """\n%s\n"""\n' % lines))
    print("%s: %d files inside, %d KB" % (out, n, os.path.getsize(out) // 1024))


if __name__ == "__main__":
    main()
