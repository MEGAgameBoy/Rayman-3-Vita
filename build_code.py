#!/usr/bin/env python3
"""Rayman 3 Vita: make the game code file (r3v_code.bin) from YOUR disc image.

    Windows: drag the disc image (.iso) onto build_code_windows.bat, or run
             py build_code.py "D:\\games\\Rayman 3.iso"
    Linux:   python3 build_code.py ~/games/rayman3.iso

It reads the game's code from your Rayman 3 disc image (PAL, GRHP41), turns it
into C and compiles that for the Vita's CPU. The release VPK then loads it instead
of translating the game at every start, so the game starts faster and runs
faster. Copy r3v_code.bin, written next to the disc image, to ux0:data/r3vita/.

Needs Python 3.11 or newer, and an ARM compiler: an installed VitaSDK
(arm-vita-eabi-gcc) or arm-none-eabi-gcc is used when there is one; otherwise
the Arm GNU Toolchain is downloaded once from developer.arm.com (a few hundred
MB) into a cache folder, and only the parts the build uses are kept. Nothing else
is installed.

The file is made from your game: keep it to yourself.

Options:
  --out FILE        where to write r3v_code.bin (default: next to the disc image)
  --cc PATH         the C compiler to use (arm-vita-eabi-gcc or arm-none-eabi-gcc)
  --jobs N          compile N files at a time (default: the number of CPU threads)
  --work DIR        work folder (default: a cache folder, see below)
  --keep            keep the generated code and objects in the work folder
  --no-pause        don't wait for Enter at the end (Windows)

Cache and work folder: %LOCALAPPDATA%\\Rayman3Vita on Windows,
~/.cache/rayman3vita on Linux and macOS.
"""

import concurrent.futures
import hashlib
import os
import platform
import shutil
import subprocess
import sys
import tarfile
import time
import urllib.request
import zipfile

ROOT = os.path.dirname(os.path.abspath(__file__))

# Arm GNU Toolchain release used when no ARM compiler is installed
ARM_VERSION = "14.2.rel1"
ARM_URL = "https://developer.arm.com/-/media/Files/downloads/gnu/{v}/binrel/{name}"
ARM_HOSTS = {  # (system, machine) -> package host part, archive type
    ("Windows", "AMD64"): ("mingw-w64-x86_64", "zip"),
    ("Windows", "x86"): ("mingw-w64-i686", "zip"),
    ("Windows", "ARM64"): ("mingw-w64-i686", "zip"),  # runs under emulation
    ("Linux", "x86_64"): ("x86_64", "tar.xz"),
    ("Linux", "aarch64"): ("aarch64", "tar.xz"),
    ("Darwin", "arm64"): ("darwin-arm64", "tar.xz"),
    ("Darwin", "x86_64"): ("darwin-x86_64", "tar.xz"),
}

# The Vita's CPU, as VitaSDK's compiler is configured; given explicitly so that
# arm-none-eabi-gcc makes the same kind of code (Thumb-2, NEON, hard float).
TARGET_FLAGS = ["-march=armv7-a", "-mtune=cortex-a9", "-mfpu=neon", "-mfloat-abi=hard", "-mthumb"]
# The same flags as the CMake rule for r3v_code.bin (CMakeLists.txt, r3v_code_objs).
CODE_FLAGS = ["-O2", "-w", "-fno-strict-aliasing", "-fno-pic", "-fno-unwind-tables",
              "-fno-asynchronous-unwind-tables", "-fno-common", "-fno-stack-protector", "-DGK_FAST_FP"]

WINDOWS = os.name == "nt"


class Stop(Exception):
    pass


def say(msg=""):
    print(msg, flush=True)


def cache_dir():
    if WINDOWS:
        base = os.environ.get("LOCALAPPDATA") or os.path.expanduser("~")
        return os.path.join(base, "Rayman3Vita")
    base = os.environ.get("XDG_CACHE_HOME") or os.path.join(os.path.expanduser("~"), ".cache")
    return os.path.join(base, "rayman3vita")


def run(cmd, **kw):
    r = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
                       encoding="utf-8", errors="replace", **kw)
    return r.returncode, r.stdout


# ---------------------------------------------------------------- the compiler

def compiler_works(cc):
    try:
        code, out = run([cc, "-dumpmachine"])
    except OSError:
        return None
    if code != 0:
        return None
    machine = out.strip()
    if not machine.startswith("arm"):
        return None
    return machine


def find_compiler(cc_arg):
    """An installed ARM compiler, or None."""
    exe = ".exe" if WINDOWS else ""
    cands = []
    if cc_arg:
        cands.append(cc_arg)
    vitasdk = os.environ.get("VITASDK")
    for base in filter(None, [vitasdk, "/usr/local/vitasdk", os.path.expanduser("~/vitasdk"), "C:\\vitasdk"]):
        cands.append(os.path.join(base, "bin", "arm-vita-eabi-gcc" + exe))
    for name in ("arm-vita-eabi-gcc", "arm-none-eabi-gcc"):
        p = shutil.which(name)
        if p:
            cands.append(p)
    # one downloaded by an earlier run
    tc = os.path.join(cache_dir(), "toolchain")
    if os.path.isdir(tc):
        for d in sorted(os.listdir(tc)):
            cands.append(os.path.join(tc, d, "bin", "arm-none-eabi-gcc" + exe))
    for c in cands:
        if os.path.isfile(c) or shutil.which(c):
            m = compiler_works(c)
            if m:
                return c, m
            if c == cc_arg:
                raise Stop("--cc %s: that doesn't run as an ARM compiler" % c)
    return None


def download(url, dest):
    tmp = dest + ".part"
    req = urllib.request.Request(url, headers={"User-Agent": "rayman3vita-build-code"})
    with urllib.request.urlopen(req, timeout=60) as r, open(tmp, "wb") as f:
        total = int(r.headers.get("Content-Length") or 0)
        done = 0
        last = 0.0
        while True:
            b = r.read(1 << 20)
            if not b:
                break
            f.write(b)
            done += len(b)
            now = time.time()
            if now - last > 1:
                last = now
                if total:
                    print("\r  %d of %d MB" % (done >> 20, total >> 20), end="", flush=True)
                else:
                    print("\r  %d MB" % (done >> 20), end="", flush=True)
    print("\r  %d MB downloaded           " % (done >> 20), flush=True)
    os.replace(tmp, dest)


def keep_member(path):
    """The parts of the Arm toolchain the build uses: the compiler, assembler and
    linker, and the headers. Not the C libraries for the other ARM chips, nor the
    documentation, which are most of its size."""
    p = path.replace("\\", "/")
    parts = p.split("/", 1)
    rest = parts[1] if len(parts) > 1 else ""
    if rest.startswith("share/") or rest.startswith("arm-none-eabi/include/c++/"):
        return False                      # documentation, C++ headers
    if rest.startswith("arm-none-eabi/lib/"):
        return False                      # the C libraries, one per ARM variant
    if rest.startswith("lib/gcc/arm-none-eabi/"):
        # <ver>/ holds libgcc and start-up files for every ARM variant (not
        # needed: the code file is linked by the VPK, not here) and the plugin
        # headers; the compiler's own headers (include/) are needed
        sub = rest.split("/", 4)
        if len(sub) == 5 and (sub[4].startswith("plugin/") or sub[4].endswith((".a", ".o"))):
            return False
    return True


def test_compile(cc, machine):
    """Can this compiler build a small file with the flags the build uses?"""
    d = os.path.join(cache_dir(), "test")
    os.makedirs(d, exist_ok=True)
    src = os.path.join(d, "t.c")
    with open(src, "w") as f:
        f.write("#include <stdint.h>\n#include <string.h>\n#include <math.h>\n"
                "uint32_t t(const void *p, double x) { uint32_t v; memcpy(&v, p, 4); return v + (uint32_t)floor(x); }\n")
    flags = list(CODE_FLAGS) + ([] if "vita" in machine else TARGET_FLAGS + ["-D__vita__"])
    code, text = run([cc] + flags + ["-c", src, "-o", os.path.join(d, "t.o")])
    return code == 0, text


def unpack(arc, dest, every_file):
    top = None
    if arc.endswith(".zip"):
        with zipfile.ZipFile(arc) as z:
            for m in z.infolist():
                if every_file or keep_member(m.filename):
                    z.extract(m, dest)
                    top = top or m.filename.replace("\\", "/").split("/")[0]
    else:
        with tarfile.open(arc, "r:*") as t:
            members = [m for m in t.getmembers() if every_file or keep_member(m.name)]
            kw = {"filter": "tar"} if sys.version_info >= (3, 12) else {}
            t.extractall(dest, members=members, **kw)
            top = members[0].name.split("/")[0] if members else None
    if not top:
        raise Stop("The toolchain archive was empty.")
    return os.path.join(dest, top, "bin", "arm-none-eabi-gcc" + (".exe" if WINDOWS else ""))


def install_toolchain():
    host = ARM_HOSTS.get((platform.system(), platform.machine()))
    if not host:
        raise Stop("No ready-made ARM compiler for this computer (%s %s). Install arm-none-eabi-gcc "
                   "and run this again, or give its path with --cc." % (platform.system(), platform.machine()))
    name = "arm-gnu-toolchain-%s-%s-arm-none-eabi.%s" % (ARM_VERSION, host[0], host[1])
    url = ARM_URL.format(v=ARM_VERSION, name=name)
    dl = os.path.join(cache_dir(), "downloads")
    os.makedirs(dl, exist_ok=True)
    arc = os.path.join(dl, name)
    say("No ARM compiler on this computer: getting the Arm GNU Toolchain %s (once)." % ARM_VERSION)
    say("  " + url)
    if not os.path.exists(arc):
        try:
            download(url, arc)
        except Exception as e:
            raise Stop("The download failed (%s).\nCheck the internet connection, or download the file above "
                       "yourself, put it in %s and run this again." % (e, dl))
    # the checksum Arm publishes next to each package
    try:
        sha_file = arc + ".sha256asc"
        if not os.path.exists(sha_file):
            download(url + ".sha256asc", sha_file)
        want = open(sha_file, encoding="ascii", errors="replace").read().split()[0].lower()
        h = hashlib.sha256()
        with open(arc, "rb") as f:
            for b in iter(lambda: f.read(1 << 20), b""):
                h.update(b)
        if h.hexdigest() != want:
            os.remove(arc)
            os.remove(sha_file)
            raise Stop("The downloaded toolchain is damaged (its checksum doesn't match): deleted it. "
                       "Run this again to download it again.")
        say("  checksum OK")
    except Stop:
        raise
    except Exception as e:
        say("  (couldn't check its checksum: %s)" % e)
    dest = os.path.join(cache_dir(), "toolchain")
    os.makedirs(dest, exist_ok=True)
    say("  unpacking the parts the build needs...")
    cc = unpack(arc, dest, False)
    m = compiler_works(cc)
    ok, text = test_compile(cc, m) if m else (False, "")
    if not ok:
        say("  that wasn't enough: unpacking all of it...")
        cc = unpack(arc, dest, True)
        m = compiler_works(cc)
        ok, text = test_compile(cc, m) if m else (False, "")
        if not ok:
            raise Stop("The downloaded compiler doesn't work (%s):\n%s" % (cc, text[-2000:]))
    try:
        os.remove(arc)  # unpacked: the archive isn't needed again
    except OSError:
        pass
    return cc, m


# ---------------------------------------------------------------- the build

def check_sources():
    need = ["tools/prepare_game.py", "tools/find_os_symbols.py", "tools/gekkorecomp/recomp.py",
            "tools/make_code_file.py", "config/GRHP41.toml",
            "runtime/include/gekko.h", "runtime/src/gc/xl_imports.txt", "runtime/src/gc/xl_module_abi.c"]
    missing = [n for n in need if not os.path.exists(os.path.join(ROOT, n))]
    if missing:
        raise Stop("This folder is missing parts of the builder (%s). Unzip the whole download and run "
                   "build_code.py from the unzipped folder." % ", ".join(missing))


def gen_abi():
    """The version string the VPK checks: gekko.h's SHA-1 (16 digits) and the
    float setting, as CMakeLists.txt makes it."""
    h = hashlib.sha1(open(os.path.join(ROOT, "runtime/include/gekko.h"), "rb").read()).hexdigest()
    return h[:16] + "-ff"


def compile_all(cc, machine, gen, objs, jobs):
    srcs = sorted(os.path.join(gen, n) for n in os.listdir(gen) if n.endswith(".c"))
    srcs.append(os.path.join(ROOT, "runtime", "src", "gc", "xl_module_abi.c"))
    flags = list(CODE_FLAGS) + ['-DR3V_GEN_ABI="%s"' % gen_abi(),
                                "-I" + os.path.join(ROOT, "runtime", "include"), "-I" + gen]
    if "vita" not in machine:
        flags = TARGET_FLAGS + flags + ["-D__vita__"]
    os.makedirs(objs, exist_ok=True)
    big_first = sorted(srcs, key=lambda s: -os.path.getsize(s))
    out = {}

    def one(src):
        obj = os.path.join(objs, os.path.splitext(os.path.basename(src))[0] + ".o")
        code, text = run([cc] + flags + ["-c", src, "-o", obj])
        return src, obj, code, text

    t0 = time.time()
    done = 0
    with concurrent.futures.ThreadPoolExecutor(max_workers=jobs) as ex:
        futs = [ex.submit(one, s) for s in big_first]
        for f in concurrent.futures.as_completed(futs):
            src, obj, code, text = f.result()
            if code != 0:
                for g in futs:
                    g.cancel()
                raise Stop("Compiling %s failed:\n%s" % (os.path.basename(src), text[-3000:]))
            out[src] = obj
            done += 1
            el = time.time() - t0
            left = el / done * (len(srcs) - done)
            print("\r  %d of %d files, %d min %02d s left   " % (done, len(srcs), left // 60, left % 60),
                  end="", flush=True)
    say("\r  %d files compiled in %d min %02d s              " % (len(srcs), (time.time() - t0) // 60,
                                                               (time.time() - t0) % 60))
    return [out[s] for s in srcs]


def build(iso, out, cc_arg, jobs, work, keep):
    if sys.version_info < (3, 11):
        raise Stop("This needs Python 3.11 or newer (this is %s). Get it from https://www.python.org/downloads/"
                   % platform.python_version())
    check_sources()
    if not os.path.isfile(iso):
        raise Stop("Can't find the disc image %s" % iso)
    work = work or os.path.join(cache_dir(), "work")
    if os.path.isdir(work):
        shutil.rmtree(work, ignore_errors=True)
    os.makedirs(work, exist_ok=True)
    t_start = time.time()

    say("== 1/5 The ARM compiler")
    found = find_compiler(cc_arg)
    if found:
        ok, text = test_compile(*found)
        if not ok:
            raise Stop("The ARM compiler %s can't build for the Vita:\n%s\nGive another one with --cc, or "
                       "remove it from the PATH so that this downloads one." % (found[0], text[-2000:]))
    cc, machine = found if found else install_toolchain()
    say("  %s (%s)" % (cc, machine))

    say("== 2/5 Reading the game's code from the disc image")
    code, text = run([sys.executable, os.path.join(ROOT, "tools", "prepare_game.py"), iso, work])
    say("  " + "\n  ".join(l for l in text.strip().splitlines() if l.strip())[-2000:])
    if code != 0:
        raise Stop("The disc image can't be used (see above). It must be Rayman 3 PAL (GRHP41), "
                   "a plain .iso dumped from your disc.")

    say("== 3/5 Turning it into C (a few minutes)")
    gen = os.path.join(work, "gen")
    env = dict(os.environ, PYTHONPATH=os.path.join(ROOT, "tools"))
    code, text = run([sys.executable, "-m", "gekkorecomp.recomp", os.path.join(work, "main.dol"), gen,
                      "--config", os.path.join(work, "game.toml"), "--quiet"], env=env)
    if code != 0:
        raise Stop("Generating the code failed:\n" + text[-3000:])

    say("== 4/5 Compiling it for the Vita (the longest part)")
    objs = compile_all(cc, machine, gen, os.path.join(work, "obj"), jobs)

    say("== 5/5 Making r3v_code.bin")
    elf = os.path.join(work, "r3v_code.elf")
    rsp = os.path.join(work, "objects.rsp")   # Windows command lines are too short for all the files
    with open(rsp, "w") as f:
        f.write("\n".join('"%s"' % o.replace("\\", "/") for o in objs))
    code, text = run([cc, "-r", "-nostdlib", "-o", elf, "@" + rsp])
    if code != 0:
        raise Stop("Linking failed:\n" + text[-3000:])
    tmp_out = os.path.join(work, "r3v_code.bin")
    code, text = run([sys.executable, os.path.join(ROOT, "tools", "make_code_file.py"), elf,
                      os.path.join(ROOT, "runtime", "src", "gc", "xl_imports.txt"), tmp_out])
    if code != 0:
        raise Stop("Packing the code file failed:\n" + text[-3000:])
    if text.strip():
        say("  " + text.strip().splitlines()[-1])
    os.makedirs(os.path.dirname(os.path.abspath(out)), exist_ok=True)
    shutil.copyfile(tmp_out, out)
    if not keep:
        shutil.rmtree(work, ignore_errors=True)
    say()
    say("Done in %d min: %s (%.1f MB)" % ((time.time() - t_start) // 60, out, os.path.getsize(out) / 1e6))
    say("Copy it to ux0:data/r3vita/ on your Vita. It is made from your game: keep it to yourself.")


def main():
    args = sys.argv[1:]
    opts = {"--out": None, "--cc": None, "--jobs": None, "--work": None}
    flags = {"--keep": False, "--no-pause": False}
    iso = None
    i = 0
    while i < len(args):
        a = args[i]
        if a in opts and i + 1 < len(args):
            opts[a] = args[i + 1]
            i += 2
            continue
        if a in flags:
            flags[a] = True
        elif a in ("-h", "--help"):
            say(__doc__)
            return 0
        elif a == "--check":          # the release check: every file the build needs is here
            try:
                check_sources()
            except Stop as e:
                say("STOPPED: %s" % e)
                return 1
            say("build_code.py: all the files it needs are here (version %s)" % gen_abi())
            return 0
        elif iso is None:
            iso = a
        i += 1
    status = 0
    try:
        if not iso:
            raise Stop("Give the disc image: drag your Rayman 3 .iso onto build_code_windows.bat (Windows), "
                       "or run: python3 build_code.py your.iso")
        iso = os.path.abspath(iso)
        out = opts["--out"] or os.path.join(os.path.dirname(iso), "r3v_code.bin")
        jobs = int(opts["--jobs"]) if opts["--jobs"] else (os.cpu_count() or 2)
        build(iso, out, opts["--cc"], max(1, jobs), opts["--work"], flags["--keep"])
    except Stop as e:
        say()
        say("STOPPED: %s" % e)
        status = 1
    except KeyboardInterrupt:
        say("\nStopped.")
        status = 1
    if WINDOWS and not flags["--no-pause"]:
        try:
            input("\nPress Enter to close this window.")
        except EOFError:
            pass
    return status


if __name__ == "__main__":
    sys.exit(main())
