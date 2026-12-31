#!/usr/bin/env python3
"""Rayman 3 Vita: makes the game code file (r3v_code.bin) from YOUR disc image.

    1. Double-click this file. On Linux, in a terminal:  python3 <this file>
    2. Choose your Rayman 3 disc image (.iso) in the window that opens.
    3. Wait. r3v_code.bin appears next to the disc image.
    4. Copy r3v_code.bin to ux0:data/r3vita/ on your Vita.

You can also give the disc image on the command line:
    python3 <this file> "path to the game.iso"

It opens only the disc image you choose (Rayman 3, GameCube, European version,
GRHP41), and doesn't look for others. It takes the game's code from it, turns it into C
and compiles that for the Vita's CPU, all on this computer. The game then starts
faster and runs faster than when the Vita translates it at start-up.

Needs Python 3.11 or newer. The first time, it downloads an ARM compiler (the Arm
GNU Toolchain, from developer.arm.com) into its own folder; nothing is installed
on the computer. An installed VitaSDK or arm-none-eabi-gcc is used if it works.

r3v_code.bin is made from your game: keep it to yourself.

Options:
  --out FILE        where to write r3v_code.bin (default: next to the disc image)
  --cc PATH         the C compiler to use (arm-vita-eabi-gcc or arm-none-eabi-gcc)
  --jobs N          compile N files at a time (default: from the CPU and memory)
  --work DIR        work folder (default: inside the builder's folder, see below)
  --keep            keep the generated code and objects in the work folder
  --no-pause        don't wait for Enter at the end
  --clean           delete the builder's folder (compiler and work files) and stop

The builder's folder: Rayman3Vita_builder in your user folder on Windows
(C:\\Users\\you), ~/.cache/rayman3vita on Linux and macOS.
"""

import os
import sys

# the folder this file is in (Downloads, usually) is not a place to import from
sys.path[:] = [p for p in sys.path if p and os.path.abspath(p) != os.path.dirname(os.path.abspath(__file__))]

import base64
import concurrent.futures
import hashlib
import io
import platform
import re
import shutil
import subprocess
import tarfile
import time
import traceback
import urllib.error
import urllib.request
import zipfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = HERE                # where the builder's tools are; the one-file version unpacks them (setup_root)

# The Arm GNU Toolchain package used when no ARM compiler is installed
ARM_VERSION = "14.2.rel1"
ARM_URLS = ["https://developer.arm.com/-/media/Files/downloads/gnu/{v}/binrel/{name}"]
ARM_HOSTS = {  # (system, machine) -> package host part, archive type, SHA-256
    ("Windows", "AMD64"): ("mingw-w64-x86_64", "zip",
                           "f074615953f76036e9a51b87f6577fdb4ed8e77d3322a6f68214e92e7859888f"),
    ("Windows", "ARM64"): ("mingw-w64-x86_64", "zip",
                           "f074615953f76036e9a51b87f6577fdb4ed8e77d3322a6f68214e92e7859888f"),   # runs under Windows' emulation
    ("Windows", "x86"): ("mingw-w64-i686", "zip",
                         "6facb152ce431ba9a4517e939ea46f057380f8f1e56b62e8712b3f3b87d994e1"),
    ("Linux", "x86_64"): ("x86_64", "tar.xz",
                          "62a63b981fe391a9cbad7ef51b17e49aeaa3e7b0d029b36ca1e9c3b2a9b78823"),
    ("Linux", "aarch64"): ("aarch64", "tar.xz",
                           "87330bab085dd8749d4ed0ad633674b9dc48b237b61069e3b481abd364d0a684"),
    ("Darwin", "arm64"): ("darwin-arm64", "tar.xz",
                          "c7c78ffab9bebfce91d99d3c24da6bf4b81c01e16cf551eb2ff9f25b9e0a3818"),
    ("Darwin", "x86_64"): ("darwin-x86_64", "tar.xz",
                           "2d9e717dd4f7751d18936ae1365d25916534105ebcb7583039eff1092b824505"),
}

# The Vita's CPU, as VitaSDK's compiler is configured; given explicitly so that
# arm-none-eabi-gcc makes the same kind of code (Thumb-2, NEON, hard float).
TARGET_FLAGS = ["-march=armv7-a", "-mtune=cortex-a9", "-mfpu=neon", "-mfloat-abi=hard", "-mthumb"]
# The same flags as the CMake rule for r3v_code.bin (CMakeLists.txt, r3v_code_objs).
CODE_FLAGS = ["-O2", "-w", "-fno-strict-aliasing", "-fno-pic", "-fno-unwind-tables",
              "-fno-asynchronous-unwind-tables", "-fno-common", "-fno-stack-protector", "-DGK_FAST_FP"]
MB_PER_JOB = 800           # memory one compile can need

GAME_ID = "GRHP41"
WINDOWS = os.name == "nt"
ISSUES = "https://github.com/MEGAgameBoy/Rayman-3-Vita/issues"
CONVERT = ("Turn it into a plain .iso first: open it in the Dolphin emulator's game list, right-click the game, "
           "choose \"Convert File...\", format \"ISO\".")


class Stop(Exception):
    """Something the player has to know or do: shown without a traceback."""


LOG = []


def say(msg=""):
    LOG.append(msg)
    print(msg, flush=True)


def progress(msg):
    print("\r  " + msg.ljust(60), end="", flush=True)


def base_dir():
    """The builder's own folder: the compiler and the work files."""
    if not WINDOWS:
        base = os.environ.get("XDG_CACHE_HOME") or os.path.join(os.path.expanduser("~"), ".cache")
        return os.path.join(base, "rayman3vita")
    if not base_dir.chosen:
        # Not in AppData: what the Microsoft Store's Python writes there goes to a private
        # folder instead, and the programs it starts (the compiler) don't see it.
        # GCC for Windows can't always open paths with letters outside the PC's own
        # alphabet (a user folder with an accent in its name, say).
        places = [os.path.join(os.path.expanduser("~"), "Rayman3Vita_builder"),
                  os.path.join(os.environ.get("PROGRAMDATA") or "C:\\ProgramData", "Rayman3Vita_builder"),
                  os.path.join((os.environ.get("SystemDrive") or "C:") + "\\", "Rayman3Vita_builder")]
        places = [p for p in places if p.isascii()]
        base_dir.chosen = next((p for p in places if other_programs_see(p)), places[-1])
    return base_dir.chosen


base_dir.chosen = None


def other_programs_see(folder):
    """Windows: can this write to the folder, and does a program started from here find the file?"""
    p = os.path.join(folder, "test.txt")
    word = "seen-%d" % os.getpid()
    try:
        os.makedirs(folder, exist_ok=True)
        with open(p, "w", encoding="ascii") as f:
            f.write(word)
        cmd = os.path.join(os.environ.get("SystemRoot") or "C:\\Windows", "System32", "cmd.exe")
        seen = word in run([cmd, "/d", "/c", "type", p])[1]
        os.remove(p)
        return seen
    except OSError:
        return False


def leave_old_folder():
    """Before, the builder's folder was in AppData. Keeps the compiler package that was
    downloaded there, and deletes the rest of what the builder had made in it."""
    base = os.environ.get("LOCALAPPDATA")
    old = os.path.join(base, "Rayman3Vita") if WINDOWS and base else ""
    if not old or not os.path.isdir(old):
        return
    dl = os.path.join(old, "downloads")
    if os.path.isdir(dl):
        new = os.path.join(base_dir(), "downloads")
        os.makedirs(new, exist_ok=True)
        for n in os.listdir(dl):
            if n.startswith("arm-gnu-toolchain-") and n.endswith(".zip") and not os.path.exists(os.path.join(new, n)):
                try:
                    shutil.move(os.path.join(dl, n), os.path.join(new, n))
                except OSError:
                    pass
    for n in ("downloads", "toolchain", "tools", "work", "test"):
        remove_tree(os.path.join(old, n))
    try:
        os.rmdir(old)                        # only when nothing else is in it
    except OSError:
        pass


def run(cmd, **kw):
    env = dict(os.environ, PYTHONUTF8="1", LC_ALL="C")
    env.update(kw.pop("env", {}))
    r = subprocess.run(cmd, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
                       encoding="utf-8", errors="replace", env=env, **kw)
    return r.returncode, r.stdout


def remove_tree(path):
    for i in range(5):                       # antivirus can hold new files for a moment
        shutil.rmtree(path, ignore_errors=True)
        if not os.path.exists(path):
            return True
        time.sleep(0.5)
    return False


def free_mb(path):
    while not os.path.isdir(path):
        path = os.path.dirname(path)
    return shutil.disk_usage(path).free >> 20


# ------------------------------------------------------------ the disc image

def iso_problem(path):
    """None when the file is a disc image the builder can use, else what is wrong with it."""
    try:
        with open(path, "rb") as f:
            d = f.read(0x440)
            f.seek(0x8001)
            pc = f.read(5) == b"CD001"
    except OSError as e:
        return "it can't be opened (%s)." % (e.strerror or e)
    if d[:4] in (b"RVZ\x01", b"WIA\x01", b"CISO", b"WBFS") or d[:4] == b"\x01\xc0\x0b\xb1":
        return "it is a compressed disc image. " + CONVERT
    if d[:4] == b"PK\x03\x04" or d[:4] == b"Rar!" or d[:6] == b"7z\xbc\xaf\x27\x1c":
        return "it is an archive (.zip, .7z, .rar). Extract it first and use the .iso inside."
    if d[0x200:0x204] == b"NKIT":
        return "it is an NKit image, with parts of the disc removed. " + CONVERT
    is_gc = d[0x1C:0x20] == b"\xc2\x33\x9f\x3d"
    gid = d[:6].decode("latin-1")
    if is_gc and gid == GAME_ID:
        return None
    if is_gc and gid[:3] == "GRH":
        region = {"E": "the American version", "J": "the Japanese version"}.get(gid[3], "another version")
        return ("it is %s of Rayman 3 (%s). Only the European (PAL) GameCube version works (%s)."
                % (region, gid, GAME_ID))
    if is_gc:
        title = d[0x20:0x60].split(b"\0")[0].decode("latin-1").strip()
        return "it is another game: %s (%s)." % (title, gid)
    if d[0x18:0x1C] == b"\x5d\x1c\x9e\xa3":
        return "it is a Wii disc. The GameCube version of Rayman 3 is needed."
    if pc:
        return "it isn't a GameCube disc (a PC or PlayStation 2 disc, probably). The GameCube version is needed."
    return "it isn't a GameCube disc image, or it is damaged."


def ask_for_iso():
    """A file window; without one (no tkinter, no display), a question in the terminal."""
    try:
        import tkinter
        from tkinter import filedialog, messagebox
        root = tkinter.Tk()
        root.withdraw()
        try:
            root.attributes("-topmost", True)
        except tkinter.TclError:
            pass
    except Exception:
        root = None
    try:
        while True:
            if root:
                say("Choose your Rayman 3 disc image in the window that just opened.")
                p = filedialog.askopenfilename(parent=root, title="Choose your Rayman 3 disc image (.iso)", initialdir=HERE,
                                               filetypes=[("Disc images", "*.iso *.gcm"), ("All files", "*.*")])
            else:
                say("Drag your Rayman 3 disc image (.iso) into this window, then press Enter:")
                try:
                    p = input("> ").strip().strip("'\"").replace("\\ ", " " if not WINDOWS else "\\ ")
                except EOFError:
                    p = ""
            if not p:
                raise Stop("No disc image was chosen. Start this again and choose your Rayman 3 .iso.")
            why = iso_problem(p)
            if not why:
                return p
            msg = "%s can't be used: %s" % (os.path.basename(p), why)
            say(msg)
            if root:
                messagebox.showwarning("Rayman 3 Vita", msg, parent=root)
    finally:
        if root:
            root.destroy()


def find_iso(arg):
    """The disc image given on the command line (or dropped on this file), else the one the
    player chooses. Never looks for one."""
    if not arg:
        return os.path.abspath(ask_for_iso())
    if not os.path.isfile(arg):
        raise Stop("%s is a folder. Give the disc image itself (.iso)." % arg if os.path.isdir(arg) else
                   "Can't find the disc image %s" % arg)
    why = iso_problem(arg)
    if why:
        raise Stop("%s can't be used: %s" % (os.path.basename(arg), why))
    return os.path.abspath(arg)


# --------------------------------------------------------------- the compiler

def compiler_works(cc):
    """The compiler's target when it runs and can build for the Vita, else None."""
    try:
        code, out = run([cc, "-dumpmachine"])
    except OSError:
        return None
    machine = out.strip()
    if code != 0 or not machine.startswith("arm"):
        return None
    d = os.path.join(base_dir(), "test")
    os.makedirs(d, exist_ok=True)
    with open(os.path.join(d, "t.c"), "w", encoding="utf-8") as f:
        f.write("#include <stdint.h>\n#include <string.h>\n#include <math.h>\n#include <arm_neon.h>\n"
                "uint32_t t(const void *p, double x) { uint32_t v; memcpy(&v, p, 4); return v + (uint32_t)floor(x); }\n"
                "float32x4_t n(float32x4_t a, float32x4_t b) { return vmulq_f32(a, b); }\n")
    code, compiler_works.why = run([cc] + compile_flags(machine) + ["-c", "t.c", "-o", "t.o"], cwd=d)
    if code == 0:
        code, compiler_works.why = run([cc, "-r", "-nostdlib", "-o", "t.elf", "t.o"], cwd=d)
    return machine if code == 0 else None


compiler_works.why = ""


def compile_flags(machine):
    return CODE_FLAGS + ([] if "vita" in machine else TARGET_FLAGS + ["-D__vita__"])


def toolchain_dir():
    return os.path.join(base_dir(), "toolchain", ARM_VERSION)


def find_compiler(cc_arg, only_own):
    """An ARM compiler that is already here, or None."""
    if cc_arg:
        m = compiler_works(cc_arg)
        if not m:
            raise Stop("--cc %s: that can't build for the Vita.\n%s" % (cc_arg, compiler_works.why[-2000:]))
        return cc_arg, m
    exe = ".exe" if WINDOWS else ""
    cands = []
    if not only_own:
        for base in filter(None, [os.environ.get("VITASDK"), "/usr/local/vitasdk", os.path.expanduser("~/vitasdk"),
                                  "C:\\vitasdk"]):
            cands.append(os.path.join(base, "bin", "arm-vita-eabi-gcc" + exe))
        cands += [shutil.which(n) for n in ("arm-vita-eabi-gcc", "arm-none-eabi-gcc")]
    try:                                     # the one an earlier run downloaded
        with open(os.path.join(toolchain_dir(), "ready.txt"), encoding="utf-8") as f:
            cands.append(os.path.join(toolchain_dir(), f.read().strip()))
    except OSError:
        pass
    for c in cands:
        if c and os.path.isfile(c):
            m = compiler_works(c)
            if m:
                return c, m
    return None


def download(url, dest):
    """Into dest; carries on where it stopped when the connection drops."""
    tmp = dest + ".part"
    for attempt in range(5):
        have = os.path.getsize(tmp) if os.path.exists(tmp) else 0
        head = {"User-Agent": "Mozilla/5.0 (rayman3vita code builder)"}
        if have:
            head["Range"] = "bytes=%d-" % have
        try:
            with urllib.request.urlopen(urllib.request.Request(url, headers=head), timeout=60) as r:
                if r.status != 206:
                    have = 0
                total = have + int(r.headers.get("Content-Length") or 0)
                last = 0.0
                with open(tmp, "ab" if have else "wb") as f:
                    while True:
                        b = r.read(1 << 18)
                        if not b:
                            break
                        f.write(b)
                        have += len(b)
                        if time.time() - last > 0.5:
                            last = time.time()
                            progress("%d of %d MB" % (have >> 20, total >> 20))
            if have < total:
                raise OSError("the connection closed early")
            os.replace(tmp, dest)
            progress("%d MB downloaded" % (have >> 20))
            print(flush=True)
            return
        except urllib.error.HTTPError as e:
            if e.code == 416 and have:       # the partial file is no good
                os.remove(tmp)
            elif e.code in (403, 404):
                raise
            err = e
        except OSError as e:
            err = e
        if attempt == 4:
            raise err
        time.sleep(2 + 3 * attempt)


def system_downloaders(url, dest):
    """The computer's own download programs. They use the system's certificates: on Windows,
    Python only sees the root certificates that Windows happens to have fetched already, and
    on a Mac none until its "Install Certificates" has been run."""
    cmds = []
    if WINDOWS:
        sysdir = os.path.join(os.environ.get("SystemRoot") or "C:\\Windows", "System32")
        curl = os.path.join(sysdir, "curl.exe")
        ps = os.path.join(sysdir, "WindowsPowerShell", "v1.0", "powershell.exe")
        if os.path.exists(ps):
            quoted = [s.replace("'", "''") for s in (url, dest)]
            cmds.append([ps, "-NoProfile", "-NonInteractive", "-Command",
                         "$ErrorActionPreference='Stop'; $ProgressPreference='SilentlyContinue'; "
                         "[Net.ServicePointManager]::SecurityProtocol='Tls12'; "
                         "Invoke-WebRequest -UseBasicParsing -Uri '%s' -OutFile '%s'" % tuple(quoted)])
    else:
        curl = shutil.which("curl") or ""
    if os.path.exists(curl):
        cmds.insert(0, [curl, "--fail", "--location", "--silent", "--show-error", "--retry", "4",
                        "--connect-timeout", "30", "--output", dest, url])
    return cmds


def system_download(url, dest):
    tmp = dest + ".sys"
    why = "no other download program on this computer"
    for cmd in system_downloaders(url, tmp):
        if os.path.exists(tmp):
            os.remove(tmp)
        p = subprocess.Popen(cmd, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        try:
            while True:
                try:
                    text = p.communicate(timeout=0.5)[0].decode("utf-8", "replace").strip()
                    break
                except subprocess.TimeoutExpired:
                    if os.path.exists(tmp):
                        progress("%d MB" % (os.path.getsize(tmp) >> 20))
        finally:
            if p.poll() is None:
                p.kill()
        if p.returncode == 0 and os.path.exists(tmp):
            os.replace(tmp, dest)
            progress("%d MB downloaded" % (os.path.getsize(dest) >> 20))
            print(flush=True)
            return
        why = "%s: %s" % (os.path.basename(cmd[0]), text[-300:])
    raise OSError(why)


def sha256_of(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for b in iter(lambda: f.read(1 << 20), b""):
            h.update(b)
    return h.hexdigest()


def needed(rel):
    """The parts of the toolchain the build uses: the compiler, assembler and linker
    with their headers. Not the documentation, C++, nor the C libraries for every
    ARM chip, which are most of its size. rel: path inside the toolchain."""
    if rel.startswith(("share/", "arm-none-eabi/include/c++/", "arm-none-eabi/lib/")):
        return False
    m = re.match(r"lib/gcc/arm-none-eabi/[^/]+/(.*)", rel)
    return not (m and (m.group(1).startswith("plugin/") or m.group(1).endswith((".a", ".o"))))


def unpack(arc, dest, everything):
    """Unpacks the toolchain; returns the compiler's path inside dest. The archives
    for Linux and macOS hold one folder with everything in it, the Windows ones
    hold bin/, lib/ ... directly."""
    is_zip = arc.endswith(".zip")
    box = zipfile.ZipFile(arc) if is_zip else tarfile.open(arc, "r:*")
    with box:
        members = [((m.filename if is_zip else m.name).replace("\\", "/"), m)
                   for m in (box.infolist() if is_zip else box.getmembers())]
        cc = [n for n, _ in members if re.search(r"(^|/)bin/arm-none-eabi-gcc(\.exe)?$", n)]
        if not cc:
            raise Stop("The downloaded compiler package has no compiler in it.")
        cc = min(cc, key=len)
        top = cc[:cc.index("bin/")]
        take = [m for n, m in members if everything or needed(n[len(top):])]
        if is_zip:
            for i, m in enumerate(take):
                box.extract(m, dest)
                if i % 100 == 0:
                    progress("%d of %d files" % (i, len(take)))
        else:
            box.extractall(dest, members=take, **({"filter": "tar"} if sys.version_info >= (3, 12) else {}))
    progress("%d files unpacked" % len(take))
    print(flush=True)
    return cc


def install_toolchain():
    system, cpu = platform.system(), platform.machine()
    host = ARM_HOSTS.get((system, cpu)) or ARM_HOSTS.get((system, cpu.upper()))
    if not host:
        raise Stop("There is no ready-made ARM compiler for this computer (%s %s). Install arm-none-eabi-gcc and "
                   "start this again." % (system, cpu))
    if free_mb(base_dir()) < 3000:
        raise Stop("There isn't enough free space: the ARM compiler needs about 3 GB on the drive of %s while it is "
                   "being unpacked." % base_dir())
    name = "arm-gnu-toolchain-%s-%s-arm-none-eabi.%s" % (ARM_VERSION, host[0], host[1])
    dl = os.path.join(base_dir(), "downloads")
    os.makedirs(dl, exist_ok=True)
    arc = os.path.join(dl, name)
    say("  Getting the ARM compiler (only the first time):")
    for again in (False, True):
        if not os.path.exists(arc):
            for u in ARM_URLS:
                url = u.format(v=ARM_VERSION, name=name)
                say("  " + url)
                try:
                    download(url, arc)
                    break
                except Exception as e:
                    say("  Python couldn't get it (%s)." % e)
                say("  Trying with the computer's own download program...")
                try:
                    system_download(url, arc)
                    break
                except Exception as e:
                    say("  that didn't work either (%s)." % e)
            else:
                raise Stop("The ARM compiler couldn't be downloaded. Check the internet connection (and that no "
                           "antivirus program blocks it) and start this again.\nOr download the file above in your "
                           "browser, put it in this folder without unpacking it, and start this again:\n  %s" % dl)
        got = sha256_of(arc)
        if got == host[2]:
            break
        os.remove(arc)
        if again:
            raise Stop("The ARM compiler's download is damaged (twice). Try again later.")
        say("  the download is damaged: getting it again")
    say("  Unpacking it...")
    for everything in (False, True):
        remove_tree(toolchain_dir())
        os.makedirs(toolchain_dir(), exist_ok=True)
        try:
            rel = unpack(arc, toolchain_dir(), everything)
        except (OSError, KeyError, tarfile.TarError, zipfile.BadZipFile) as e:
            compiler_works.why = "unpacking: %s" % e
            continue
        cc = os.path.join(toolchain_dir(), *rel.split("/"))
        m = compiler_works(cc)
        if m:
            with open(os.path.join(toolchain_dir(), "ready.txt"), "w", encoding="utf-8") as f:
                f.write(rel)
            remove_tree(dl)
            return cc, m
    raise Stop("The downloaded ARM compiler doesn't work on this computer. If an antivirus program is installed, "
               "check that it didn't block or remove files in %s.\n%s" % (toolchain_dir(), compiler_works.why[-1500:]))


# ------------------------------------------------------------------ the build

def setup_root():
    """The one-file version carries the builder's tools at its end: unpack them."""
    global ROOT
    if PACKED:
        ROOT = os.path.join(base_dir(), "tools")
        remove_tree(ROOT)
        os.makedirs(ROOT, exist_ok=True)
        with zipfile.ZipFile(io.BytesIO(base64.b64decode(PACKED))) as z:
            z.extractall(ROOT)
    need = ["tools/prepare_game.py", "tools/find_os_symbols.py", "tools/gekkorecomp/recomp.py",
            "tools/make_code_file.py", "config/GRHP41.toml",
            "runtime/include/gekko.h", "runtime/src/gc/xl_imports.txt", "runtime/src/gc/xl_module_abi.c"]
    missing = [n for n in need if not os.path.exists(os.path.join(ROOT, n))]
    if missing:
        raise Stop("Parts of the builder are missing (%s). Download it again." % ", ".join(missing))


def in_root(*p):
    return os.path.join(ROOT, *p)


def gen_abi():
    """The version string the VPK checks: gekko.h's SHA-1 (16 digits) and the
    float setting, as CMakeLists.txt makes it."""
    with open(in_root("runtime", "include", "gekko.h"), "rb") as f:
        return hashlib.sha1(f.read()).hexdigest()[:16] + "-ff"


def memory_mb():
    try:
        if WINDOWS:
            import ctypes

            class Mem(ctypes.Structure):
                _fields_ = [("len", ctypes.c_ulong), ("load", ctypes.c_ulong)] + [
                    (n, ctypes.c_ulonglong) for n in ("total", "avail", "tpage", "apage", "tvirt", "avirt", "ext")]
            m = Mem()
            m.len = ctypes.sizeof(m)
            ctypes.windll.kernel32.GlobalMemoryStatusEx(ctypes.byref(m))
            return m.avail >> 20
        with open("/proc/meminfo", encoding="ascii") as f:
            return int(re.search(r"MemAvailable:\s+(\d+)", f.read()).group(1)) >> 10
    except Exception:
        return 8192


def compile_all(cc, machine, gen, objs, jobs):
    srcs = sorted(os.path.join(gen, n) for n in os.listdir(gen) if n.endswith(".c"))
    srcs.append(in_root("runtime", "src", "gc", "xl_module_abi.c"))
    native = in_root("runtime", "src", "game", "native_GRHP41.c")
    if os.path.exists(native):
        with open(os.path.join(gen, "recomp.h"), encoding="utf-8") as f:
            if "nat_skin" in f.read():
                srcs.append(native)
    flags = compile_flags(machine) + ["-fno-diagnostics-show-caret", '-DR3V_GEN_ABI="%s"' % gen_abi(),
                                      "-I" + in_root("runtime", "include"), "-I" + gen]
    os.makedirs(objs, exist_ok=True)
    names = {s: os.path.splitext(os.path.basename(s))[0] + ".o" for s in srcs}

    def one(src):
        for last in (False, True):           # once more: antivirus or a full memory can stop one
            code, text = run([cc] + flags + ["-c", src, "-o", names[src]], cwd=objs)
            if code == 0 or last:
                return src, code, text
            time.sleep(1)

    t0 = time.time()
    done = 0
    progress("0 of %d files" % len(srcs))
    with concurrent.futures.ThreadPoolExecutor(max_workers=jobs) as ex:
        futs = [ex.submit(one, s) for s in sorted(srcs, key=lambda s: -os.path.getsize(s))]
        for f in concurrent.futures.as_completed(futs):
            src, code, text = f.result()
            if code != 0:
                for g in futs:
                    g.cancel()
                raise Stop("Compiling %s failed:\n%s" % (os.path.basename(src), text[-1500:]))
            done += 1
            left = (time.time() - t0) / done * (len(srcs) - done)
            progress("%d of %d files, about %d min %02d s left" % (done, len(srcs), left // 60, left % 60))
    took = time.time() - t0
    progress("%d files compiled in %d min %02d s" % (len(srcs), took // 60, took % 60))
    print(flush=True)
    return [names[s] for s in srcs]


def put_result(src, out):
    """Copies the result next to the disc image, or somewhere else that can be written."""
    for p in [out, os.path.join(HERE, "r3v_code.bin"), os.path.join(os.path.expanduser("~"), "r3v_code.bin")]:
        try:
            os.makedirs(os.path.dirname(os.path.abspath(p)), exist_ok=True)
            shutil.copyfile(src, p)
            return p
        except OSError as e:
            say("  can't write %s (%s)" % (p, e.strerror or e))
    raise Stop("r3v_code.bin couldn't be saved. Close the programs that use it and check the free space.")


def build(iso, out, cc_arg, jobs, work, keep, test_disc):
    t_start = time.time()
    say("Disc image: %s" % iso)
    say()
    work = os.path.abspath(work) if work else os.path.join(base_dir(), "work")
    remove_tree(work)
    os.makedirs(work, exist_ok=True)
    if free_mb(work) < 700:
        raise Stop("There isn't enough free space: about 700 MB are needed on the drive of %s." % work)
    setup_root()

    say("Step 1 of 5: the ARM compiler")
    leave_old_folder()
    cc, machine = find_compiler(cc_arg, test_disc) or install_toolchain()
    say("  using %s" % cc)

    say("Step 2 of 5: reading the game's code from the disc image")
    code, text = run([sys.executable, in_root("tools", "prepare_game.py"), iso, work], cwd=ROOT)
    if code != 0:
        raise Stop("The disc image can't be read: it is damaged or incomplete.\n" + text[-1500:])
    with open(os.path.join(work, "main.dol"), "rb") as f:
        sha = hashlib.sha1(f.read()).hexdigest()
    with open(in_root("config", GAME_ID + ".toml"), encoding="utf-8") as f:
        if sha not in f.read() and not test_disc:
            raise Stop("The game's program on this disc image isn't the original one (it is damaged, incomplete or "
                       "modded). Use an unmodified copy of your disc. (main.dol %s)" % sha)
    say("  OK")

    say("Step 3 of 5: turning it into C (a minute or two)")
    gen = os.path.join(work, "gen")
    code, text = run([sys.executable, "-m", "gekkorecomp.recomp", os.path.join(work, "main.dol"), gen,
                      "--config", os.path.join(work, "game.toml"), "--quiet"],
                     env={"PYTHONPATH": in_root("tools")}, cwd=ROOT)
    if code != 0:
        raise Stop("Turning the game's code into C failed:\n" + text[-1500:])
    say("  OK")

    say("Step 4 of 5: compiling it for the Vita (the longest part: 3 to 15 minutes)")
    jobs = jobs or max(1, min(os.cpu_count() or 2, memory_mb() // MB_PER_JOB))
    objs = os.path.join(work, "obj")
    names = compile_all(cc, machine, gen, objs, jobs)

    say("Step 5 of 5: making r3v_code.bin")
    with open(os.path.join(objs, "objects.rsp"), "w", encoding="utf-8") as f:   # too many for a Windows command line
        f.write("\n".join(names))
    code, text = run([cc, "-r", "-nostdlib", "-o", "r3v_code.elf", "@objects.rsp"], cwd=objs)
    if code != 0:
        raise Stop("Linking failed:\n" + text[-1500:])
    made = os.path.join(work, "r3v_code.bin")
    code, text = run([sys.executable, in_root("tools", "make_code_file.py"), os.path.join(objs, "r3v_code.elf"),
                      in_root("runtime", "src", "gc", "xl_imports.txt"), made], cwd=ROOT)
    if code != 0:
        raise Stop("Packing the code file failed:\n" + text[-1500:])
    out = put_result(made, out)
    if not keep:
        remove_tree(work)
    took = time.time() - t_start
    say()
    say("DONE in %d min %02d s. Your file is here:" % (took // 60, took % 60))
    say("  %s  (%.1f MB)" % (out, os.path.getsize(out) / 1e6))
    say()
    say("Now copy r3v_code.bin to  ux0:data/r3vita/  on your Vita (with VitaShell: USB or FTP),")
    say("next to your disc image. It is made from your game: keep it to yourself.")
    return out


def save_log():
    """After a failure: what was on screen, in a file that can be attached to an issue."""
    home = os.path.expanduser("~")
    text = "\n".join(LOG).replace(home, "~")          # not the player's name
    for d in (HERE, home):
        p = os.path.join(d, "Rayman3Vita_builder_log.txt")
        try:
            with open(p, "w", encoding="utf-8") as f:
                f.write("%s, Python %s (%s)\n\n%s\n" % (platform.platform(), platform.python_version(),
                                                        sys.executable.replace(home, "~"), text))
            return p
        except OSError:
            pass
    return None


def main():
    for s in (sys.stdout, sys.stderr):
        try:
            s.reconfigure(errors="replace")
        except Exception:
            pass
    opts = {"--out": None, "--cc": None, "--jobs": None, "--work": None}
    flags = {"--keep": False, "--no-pause": False, "--check": False, "--clean": False, "--test-disc": False}
    iso = None
    args = sys.argv[1:]
    while args:
        a = args.pop(0)
        if a in ("-h", "--help"):
            print(__doc__)
            return 0
        if a in opts and args:
            opts[a] = args.pop(0)
        elif a in flags:
            flags[a] = True
        elif iso is None:
            iso = a
    say("Rayman 3 Vita: game code file builder")
    say()
    status = 0
    out = None
    try:
        if sys.version_info < (3, 11):
            raise Stop("This needs Python 3.11 or newer, and this is Python %s.\nGet the newest one from "
                       "https://www.python.org/downloads/ and start this again." % platform.python_version())
        if flags["--clean"]:
            leave_old_folder()
            say("Deleted %s" % base_dir() if remove_tree(base_dir()) else "Couldn't delete all of %s" % base_dir())
        elif flags["--check"]:
            setup_root()
            say("all the files it needs are here (version %s)" % gen_abi())
        else:
            found = find_iso(iso)
            out = build(found, opts["--out"] or os.path.join(os.path.dirname(found), "r3v_code.bin"), opts["--cc"],
                        int(opts["--jobs"] or 0), opts["--work"], flags["--keep"], flags["--test-disc"])
    except Stop as e:
        say()
        say("STOPPED: %s" % e)
        status = 1
    except KeyboardInterrupt:
        say("\nStopped.")
        status = 130
    except Exception:
        say()
        say("STOPPED by a mistake in the builder itself:\n" + traceback.format_exc())
        status = 1
    if status == 1:
        log = save_log()
        say()
        if log:
            say("What happened is saved in %s" % log)
        say("If you need help, attach that file to an issue here (never your disc image or r3v_code.bin):")
        say("  " + ISSUES)
    if not flags["--no-pause"] and not flags["--check"] and sys.stdin and sys.stdin.isatty():
        if WINDOWS and out and iso is None:              # started by a double-click: show the file
            subprocess.Popen('explorer /select,"%s"' % out)
        if WINDOWS or iso is None:
            try:
                input("\nPress Enter to close this window.")
            except (EOFError, KeyboardInterrupt):
                pass
    return status


# The one-file version (tools/pack_code_builder.py) has the builder's tools here, as
# a zip file in base64: the Python and C sources of the "tools", "config" and
# "runtime" folders of https://github.com/MEGAgameBoy/Rayman-3-Vita. No game data.
PACKED = ""

if __name__ == "__main__":
    sys.exit(main())
