#!/usr/bin/env python3
"""Runs the one-file code builder the ways a player would, with made-up discs.

    python3 test_builder.py Rayman3Vita_code_builder.py [--local]

--local uses an ARM compiler that is already installed instead of downloading one.
"""

import hashlib
import os
import shutil
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.stdout.reconfigure(errors="replace")


def run(folder, builder, *args):
    r = subprocess.run([sys.executable, os.path.join(folder, builder), *args], cwd=os.path.expanduser("~"),
                       stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                       text=True, encoding="utf-8", errors="replace", env=dict(os.environ, PYTHONUTF8="1", DISPLAY=""))
    print("$ %s %s  -> %d\n%s\n%s" % (builder, " ".join(args), r.returncode, r.stdout.replace("\r", "\n"), "-" * 70),
          flush=True)
    return r.returncode, r.stdout


def main():
    builder, local = os.path.abspath(sys.argv[1]), "--local" in sys.argv
    name = os.path.basename(builder)
    cc = ["--cc", shutil.which("arm-none-eabi-gcc")] if local else []
    top = os.path.join(os.getcwd(), "t")
    shutil.rmtree(top, ignore_errors=True)
    # a folder with spaces and accents in its name, the builder and the disc image next to each other
    folder = os.path.join(top, "Téléchargements de René", "Rayman 3 (PAL)")
    os.makedirs(folder)
    shutil.copy(builder, folder)

    def disc(path, *kind):
        subprocess.run([sys.executable, os.path.join(HERE, "make_test_disc.py"), path, *kind], check=True)

    # 1. discs that can't be used are named with the reason
    for kind, words in (("nkit", "NKit"), ("usa", "American"), ("rvz", "compressed"), ("pc", "isn't a GameCube"),
                        ("gc", "another game: Made-up game")):
        p = os.path.join(top, kind + ".iso")
        disc(p, kind)
        code, text = run(folder, name, p, "--no-pause")
        assert code == 1 and words in text, kind
        assert os.path.exists(os.path.join(folder, "Rayman3Vita_builder_log.txt"))
    p = os.path.join(folder, "Rayman 3 - Hoodlum Havoc (Europe).iso")
    disc(p)
    disc(os.path.join(folder, "Another.iso"), "usa")
    # 2. double-click: no arguments, finds the disc image by itself, downloads the compiler, builds
    code, text = run(folder, name, "--test-disc", "--no-pause", *cc)
    made = os.path.join(folder, "r3v_code.bin")
    assert code == 0 and os.path.getsize(made) > 1000
    if not local:
        assert "Getting the ARM compiler" in text
    first = open(made, "rb").read()
    os.remove(made)
    # 3. again, with the disc image given: the compiler is there already, the result the same
    code, text = run(folder, name, p, "--test-disc", "--no-pause", *cc)
    assert code == 0 and "Getting the ARM compiler" not in text
    assert open(made, "rb").read() == first
    # 4. the right ID with another program is refused without the test switch
    code, text = run(folder, name, p, "--no-pause", *cc)
    assert code == 1 and "isn't the original one" in text
    print("ALL OK: r3v_code.bin %d bytes, SHA-256 %s" % (len(first), hashlib.sha256(first).hexdigest()))


if __name__ == "__main__":
    main()
