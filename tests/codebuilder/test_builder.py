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
    if not local:
        # 5. a computer where Python can't check certificates: the system's own downloader is used
        assert run(folder, name, "--clean", "--no-pause")[0] == 0
        blind = os.path.join(folder, "blind.py")
        with open(blind, "w", encoding="utf-8") as f:
            f.write("import runpy, ssl, sys\n"
                    "ssl.SSLContext.load_default_certs = lambda *a, **k: None\n"
                    "ssl.SSLContext.set_default_verify_paths = lambda *a, **k: None\n"
                    "sys.argv = sys.argv[1:]\n"
                    "runpy.run_path(sys.argv[0], run_name='__main__')\n")
        os.remove(made)
        code, text = run(folder, "blind.py", os.path.join(folder, name), "--test-disc", "--no-pause")
        assert code == 0 and "CERTIFICATE_VERIFY_FAILED" in text and "own download program" in text
        assert open(made, "rb").read() == first
        # each of those programs by itself, on a small file
        sys.path.insert(0, os.path.dirname(os.path.dirname(HERE)))
        import build_code as b
        url = b.ARM_URLS[0].format(v=b.ARM_VERSION, name="arm-gnu-toolchain-%s-x86_64-arm-none-eabi.tar.xz.sha256asc"
                                   % b.ARM_VERSION)
        small = os.path.join(folder, "it's small.txt")
        cmds = b.system_downloaders(url, small)
        assert len(cmds) == (2 if os.name == "nt" else 1)
        for cmd in cmds:
            r = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
            print(os.path.basename(cmd[0]), r.returncode, r.stdout, flush=True)
            assert r.returncode == 0 and "arm-none-eabi" in open(small, encoding="utf-8").read()
            os.remove(small)
    print("ALL OK: r3v_code.bin %d bytes, SHA-256 %s" % (len(first), hashlib.sha256(first).hexdigest()))


if __name__ == "__main__":
    main()
