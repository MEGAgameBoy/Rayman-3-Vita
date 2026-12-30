# r3vita — Rayman 3 (GameCube) on PS Vita via static recompilation

r3vita turns the GameCube build of *Rayman 3: Hoodlum Havoc* into native ARM code
for the PS Vita. Developed against the 5-language European build (main.dol SHA-1
`b9d58c24…397b1`, likely `GRHP41`); other builds need their own addresses in the config. It has three parts:

- **gekkorecomp** (`tools/gekkorecomp`): a static recompiler that translates the game's
  PowerPC (Gekko) code into C
- **runtime** (`runtime/`): stands in for the GameCube hardware — memory map, interrupts,
  video timing, disc drive, controllers and the GPU command stream
- **platform layers** (`platform/`): PS Vita, SDL (desktop, for development) and headless
  (automated tests)

No game code or data is included. You supply your own disc image. The recompiler then
generates C from *your* `main.dol` on your machine. That generated code is derived from
the game: keep it, and anything built from it, to yourself.

## Install on your Vita (step by step)

You need your own Rayman 3 disc: nothing of the game comes with this project. Do
the steps in order. Each one says how to check it worked.

### What you need

- A PS Vita or PS TV with **HENkaku** (Ensō or h-encore). If yours has none yet,
  follow [vita.hacks.guide](https://vita.hacks.guide/) first.
- **VitaShell**, to install the VPK and copy files (it comes with most setups).
- **Your own Rayman 3 GameCube disc, the European (PAL) version**, game ID
  `GRHP41`. The US (`GRHE41`) and other versions don't work. You need it as a plain
  `.iso` file of about 1.4 GB, dumped from your disc (for example with CleanRip on a
  Wii). A `.rvz`, `.wbfs`, `.ciso`, `.gcz` or NKit file has to be turned into a plain
  ISO first: in Dolphin, right-click the game, *Convert File...*, format *ISO*.
- A **Windows 10 or 11 PC** (or Linux) for step 5, with about 3 GB free.
- About **1.5 GB free** on the Vita's `ux0:`.

### Step 1: the shader compiler (libshacccg.suprx)

The game draws with the Vita's GPU, and its shaders are compiled on the console
by Sony's shader compiler, which can't be shared. Install the ShaRKBR33D app (from
[VitaDB](https://vitadb.rinnegatamante.eu/) or its
[GameBrew page](https://www.gamebrew.org/wiki/ShaRKBR33D_Vita)) with VitaShell, run it
once and let it finish. It puts `libshacccg.suprx` in `ur0:data/`.

*Check:* VitaShell shows `ur0:data/libshacccg.suprx`. (Other vitaGL ports need the
same file: if one already runs on your Vita, you have it.)

### Step 2: the CapUnlocker plugin (the fourth CPU core)

Games normally get three of the Vita's four CPU cores. The
[CapUnlocker](https://github.com/GrapheneCt/CapUnlocker) plugin by GrapheneCt opens
the fourth, and this port uses it. The easy way is the AutoPlugin 2 app, which has
CapUnlocker in its list and does the steps below for you. By hand:

1. Download `CapUnlocker.skprx` (from its
   [GameBrew page](https://gamebrew.org/wiki/CapUnlocker_Vita)) and copy it into
   `ur0:tai/`.
2. Open `ur0:tai/config.txt` in VitaShell (press Triangle on it, *Open in text
   editor*, or edit a copy on your PC) and add this line right under `*KERNEL`:
   ```
   ur0:tai/CapUnlocker.skprx
   ```
   Leave the other lines as they are.
3. Restart the Vita (and run HENkaku again if your setup needs that).

*Check:* the game doesn't show "THE CAPUNLOCKER PLUGIN IS MISSING" at start-up.

### Step 3: install the VPK

Download `Rayman3Vita.vpk` from the
[latest release](https://github.com/MEGAgameBoy/Rayman-3-Vita/releases/latest), copy it
to the Vita (for example to `ux0:downloads/`) and install it with VitaShell (press
Cross on it). A *Rayman 3 Vita* bubble appears on the home screen.

### Step 4: copy your disc image

1. Create the folder `ux0:data/r3vita/` (in VitaShell: open `ux0:data/`, press
   Triangle, *New folder*).
2. Copy your `.iso` into it. The name doesn't matter (`Rayman 3.iso` is fine): the
   game looks at every `.iso` in that folder and takes the one that is Rayman 3 PAL.

*Check:* start the game. If it can't use your file, it says why (wrong version,
compressed file, unfinished copy) on the screen.

### Step 5: make the game code file on your PC (r3v_code.bin)

The VPK can translate the game by itself at every start, but then it starts slower
and runs slower. The game code file is the game's code compiled on your PC from your
own disc. Make it once (and again after each update of the VPK):

1. **Install Python** (once): get the newest version from
   [python.org/downloads](https://www.python.org/downloads/). If the installer's first page
   has a box *Add python.exe to PATH*, tick it. On Linux it's usually there already
   (version 3.11 or newer is needed).
2. **Download `Rayman3Vita_code_builder.py`** from the
   [latest release](https://github.com/MEGAgameBoy/Rayman-3-Vita/releases/latest) and put it in
   the same folder as your `.iso`.
3. **Double-click it.** It finds the `.iso` by itself (if it's somewhere else, a window
   asks you where). On Linux: `python3 Rayman3Vita_code_builder.py`.
   - The first time, it downloads an ARM compiler (130 to 300 MB) into its own folder.
     Nothing else is installed on your PC.
   - It takes about 5 to 15 minutes. Leave the window open until it says **DONE**.
4. **Copy `r3v_code.bin`**, which is now next to your `.iso`, into `ux0:data/r3vita/` on
   the Vita.

If the file opens in a text editor instead of running, right-click it, *Open with*,
*Python*. If the builder stops, it says why and what to do.

You can delete the builder's folder afterwards (`%LOCALAPPDATA%\Rayman3Vita`, or
`~/.cache/rayman3vita` on Linux); it would then download the compiler again next time.

*Check:* the game doesn't show a warning about the game code file at start-up.

The file is made from your game: keep it to yourself, like the disc image.

### Step 6: play

Start *Rayman 3 Vita*. Your folder should now look like this:

```
ur0:data/libshacccg.suprx        step 1
ur0:tai/CapUnlocker.skprx        step 2 (plus the line in ur0:tai/config.txt)
ux0:data/r3vita/Rayman 3.iso     step 4 (any name ending in .iso)
ux0:data/r3vita/r3v_code.bin     step 5
```

The game makes these itself: `config.txt` (settings, below), `MemoryCardA.raw` (your
saves: copy it somewhere to back them up), and `shader_cache_full/`. The first time an
effect appears it may stutter once while its shader is compiled; after that it comes
from the cache.

**Controls:** Cross = A, Square = B, Circle = X, Triangle = Y, L/R = triggers,
Select = Z, Start = Start, left stick = stick, right stick = C-stick.

**Widescreen:** turn on 16:9 in the game's own options menu; the picture follows it.

### Settings (ux0:data/r3vita/config.txt)

The game writes this file the first time it starts, with each setting explained. Open
it in VitaShell's text editor, change the value after the `=` sign and start the game
again. Delete the file to get the defaults back.

| Setting | Default | What it does |
|---|---|---|
| `R3V_LOG` | `0` | `1` writes `ux0:data/r3vita/log.txt` (needed for bug reports) |
| `R3V_FPS_LIMIT` | `30` | highest frame rate: `30`, `20`, or `0` for the game's own 60 Hz timing |
| `R3V_FRAMESKIP` | `0` | `1` to `4` draws one frame in 2 to 5; `auto` only skips when drawing is what slows the game |
| `R3V_WIDESCREEN` | `game` | `game` follows the game's screen option, `1` always 16:9, `0` always 4:3 |
| `R3V_COPY_EVERY` | `2` | effects made of small copies of the picture (the swamp) updated every 2nd frame; `1` = every frame (slower there) |
| `R3V_CORE3` | `1` | use the fourth core (CapUnlocker); `0` = don't, and don't warn |
| `R3V_GL_SCALE` | `1` | 3D resolution: `2` is twice as sharp and slower |
| `R3V_AX` | `1` | sound on (`0` = off) |
| `R3V_AUDIO_LATENCY` | `150` | sound buffer in ms (more = fewer crackles, more delay) |
| `R3V_AUDIO_STRETCH` | `0` | `1` plays the sound slower at the same pitch when the game slows down |
| `R3V_STICK_CURVE`, `R3V_STICK_DEADZONE` | `1.5`, `12` | analog stick response curve and dead zone |

When a new version adds or changes settings, it saves your old file as
`config_old.txt` and writes a new one with your values kept.

### If something goes wrong

| On screen, or what you see | What to do |
|---|---|
| **NO RAYMAN 3 DISC IMAGE FOUND** | Step 4. The screen lists the files it found and why each one can't be used: another version than PAL `GRHP41`, a compressed or NKit file (convert it to ISO in Dolphin), or a file too small (an unfinished copy). |
| **THE SHADER COMPILER (libshacccg.suprx) IS MISSING** | Step 1. |
| **THE CAPUNLOCKER PLUGIN IS MISSING** | Step 2: check the line is under `*KERNEL`, and restart the Vita. X starts the game anyway, slower. |
| **WARNING: THE GAME CODE FILE IS MISSING** | Step 5. X starts the game anyway: it translates the game itself, slower. |
| **WARNING: THE GAME CODE FILE CANNOT BE USED** | `r3v_code.bin` was made for another version of the VPK: make it again (step 5) with the code builder from the same release as your VPK. |
| The VPK won't install | Use VitaShell, and check there is space on `ux0:`. |
| The game crashes or something looks wrong | Set `R3V_LOG=1` in `config.txt`, do it again, and attach `ux0:data/r3vita/log.txt` to an [issue](https://github.com/MEGAgameBoy/Rayman-3-Vita/issues). Never attach the disc image or `r3v_code.bin`. |

## Status (read this first)

Not finished, but the game runs. With the full disc image, the recompiled game goes
on desktop from the licence screen through the logos, language selection, the intro
trailer, the 3D title screen, the main menu, save-file creation on the emulated memory
card, the opening video and the story scene, into the **first level, played in-engine**.
On a real PS Vita it boots from your disc image and plays, with films, saves and sound;
heavy scenes still run below 30 fps (docs/BRINGUP.md has the measurements).

| Part | State | How it was checked |
|---|---|---|
| Real game (GRHP41) | reaches the first level | headless runs with scripted controller input, frames inspected |
| Recompiler: full Gekko instruction set, including paired singles and quantized loads/stores | done | 39 differential test programs (C programs plus random-instruction programs) give byte-identical output under `qemu-ppc -cpu 750` and as recompiled C. The decoder agrees with binutils on 24,623 encodings, including an exhaustive sweep of every extended opcode. Paired singles pass known-answer tests (qemu doesn't implement them). |
| Function discovery, jump tables, non-contiguous functions | done | same test programs (switch tables, function pointers, interleaved code) |
| REL modules loaded at run time (the game's video player, `vid_dll.rel`) | done | linked at a fixed address and recompiled with the DOL; `OSLink`/`OSUnlink` redirected |
| Runtime: memory map, PI interrupts, VI retrace, DI disc reads, SI pads, EXI RTC/SRAM, CP/PE, exceptions | done | `tests/gcdemo`: a GameCube program written against the hardware registers is recompiled and run; its rendered frames are checked pixel by pixel |
| Guest threads (`OSSaveContext`/`OSLoadContext`), preemption, thread re-creation | done | `tests/gcthreads`, plus the game's video player re-creating its threads |
| GX graphics, software renderer | done (reference) | `gcdemo`; the game up to the first level |
| GX graphics, **GPU renderer** (OpenGL ES 2: vitaGL on the Vita, EGL/SDL on desktop) | first version | TEV stages become generated shaders; textures, blending, depth, fog, EFB copies to texture and to the frame buffer. Checked on desktop (Mesa) from boot to the first level, about 4 times faster than software there. |
| Video (FMV) | done | the pictures are decoded by the runtime (`hle_vid.c`), for the game's own player (`vid_dll.rel`); the runtime shows the frame the video hardware points at |
| Memory card saves | done | `tests/gccard`, and the game's own CARD library: a new card image is formatted, and the game saves successfully |
| PS Vita build (eboot + VPK) | runs on hardware | tested on a PS Vita through many rounds of device logs |
| Audio (DSP AX microcode) | done (high-level) | `runtime/src/gc/ax.c`: voices decoded, resampled and mixed; no effects |

## Requirements

- Linux or WSL with Python 3.11+ (or 3.10 with `tomli`) and pyelftools, GCC, CMake and Ninja
  (the Windows builder installs all of this itself)
- For tests: `gcc-powerpc-linux-gnu`, `binutils-powerpc-linux-gnu`, `qemu-user`
- For the desktop build: `libsdl2-dev`
- For the Vita build: [VitaSDK](https://vitasdk.org) with `VITASDK` set, plus vitaGL
  and its dependencies (`vdpm vitaGL vitaShaRK SceShaccCgExt libmathneon taihen`)
- For the desktop GPU renderer: EGL and GLES2 development files (Mesa: `libegl-dev
  libgles-dev`); without them the desktop build uses the software renderer
- Your own Rayman 3 GameCube disc image as an ISO/GCM

## The release VPK (nothing to build)

The release VPK holds no game code and no game data, so it can be shared. When it
starts, it reads `main.dol` from your own disc image and translates the game's PowerPC
code to ARM code in memory. This takes about a second at each start (`xlate/`: the
same function discovery as the PC builder, then a PowerPC-to-ARM translator). Then the
game runs on the same runtime as a personal build.

Installing it is the guide above. The disc image can have any name ending in `.iso`
(or `.gcm`) in `ux0:data/r3vita/`; `R3V_DISC=path` in `config.txt` picks one file. The
translator checks `main.dol` against `config/GRHP41.toml`.

### Faster: the game code file (made on your PC)

The release VPK runs faster with a game code file: the game's code compiled on your PC
by GCC from your own disc, as in a personal build, but kept outside the VPK. With the
file, the release VPK runs as fast as a personal build and starts sooner; without it,
it translates the game itself as above.

Making it is step 5 of the guide above. With `R3V_LOG=1`, `log.txt` says
`game code: ... 8396 functions` when the game uses the file.

The file must come from the same version of the source as the VPK (both carry the
same version string, from `runtime/include/gekko.h`). A file made for another version,
or from another version of the game, is ignored with the reason on screen and in
`log.txt`, and the game is translated instead. Like the disc image, the file is made from your game: keep
it to yourself. `R3V_CODE_FILE=0` in `config.txt` ignores it; `R3V_CODE_FILE=path` reads
it from somewhere else.

How it works: `cmake -DR3V_GEN=<generated code> --target r3v_code_file` compiles the
generated C (`-fno-pic`, no unwind tables) and merges it with `ld -r` into one
relocatable ARM ELF file; `tools/make_code_file.py` checks that it only needs the
runtime names in `runtime/src/gc/xl_imports.txt` and relocation types the loader knows.
At start-up `runtime/src/gc/xl_module.c` puts its code in the executable memory the
translator would use and its data on the heap, applies the relocations, links calls to
the runtime through small veneers, and takes the function table from the file.

The release VPK is built by GitHub Actions from this repository
(`.github/workflows/release-vpk.yml`, `scripts/build_release_vpk.sh`), with no disc
involved. Without the code file it is slower than a personal build: the generated C is
compiled with GCC, while the translator's code is not as good yet. How the translator is
checked: `xlate/test` runs every game function both ways under qemu-arm from random
states. The two ways are the translator's ARM code and the generated C compiled for
ARM. The test compares registers, memory, hardware writes and graphics data. Then the
whole game runs under qemu-arm with the translator, and its frames are compared with a
desktop build of the generated C.

## Building for your copy of the game

### On Windows: drag and drop

1. Download `build_vpk_windows.bat` from the
   [latest release](https://github.com/MEGAgameBoy/Rayman-3-Vita/releases/latest)
   (or use the one in a copy of this repository).
2. Drag your Rayman 3 GameCube disc image (`.iso`) onto it.
3. Wait. `Rayman3Vita.vpk` appears next to the disc image.

The builder runs in WSL, the Linux that comes with Windows 10 and 11. If WSL isn't set
up yet, the window says how (once: `wsl --install` in an administrator PowerShell, then
a restart). The first build installs VitaSDK and the build tools (about 300 MB; it asks
for your Linux password once) and takes 20-40 minutes in all; later builds are quicker.
To use your own LiveArea pictures (see `--art` below), run
`build_vpk_windows.bat disc.iso pictures_folder` from a command prompt.

On Ubuntu or Debian, `bash build_vpk_linux.sh disc.iso` (also in the release) does the
same. Both builders work on their own: without a copy of the repository next to them
they download the source into `~/rayman-3-vita` (inside WSL on Windows) and update it
on later runs.

### By hand

The quick way, from your disc image (extracts `main.dol` and `vid_dll.rel`, writes the
config, recompiles and builds):

```sh
scripts/build_game.sh disc.iso work      # set VITASDK to also get work/r3vita.vpk
scripts/build_game.sh --vita-only --art my_pictures disc.iso work   # only the VPK, your own LiveArea pictures
```

`--art` takes a folder with `icon0.png` (128x128), `bg.png` (840x500), `startup.png`
(280x158) and optionally `pic0.png` (960x544), all 8-bit indexed PNGs; without it the VPK
uses the project's own pictures. `--title` changes the LiveArea name ("Rayman 3 Vita").

**Why there is no ready-made VPK.** The VPK holds the game's own code, translated to ARM,
so it can't be shared. It also can't be built on the Vita itself: there is no C compiler
for the console, and compiling the generated code takes about 20 minutes on a fast PC. At
run time the VPK already reads everything else (levels, sounds, films) straight from your
disc image. So a release is this source code, and everyone makes their own VPK once, on their own
PC, from their own disc image: on Windows by dropping the image on
`build_vpk_windows.bat`.

Or step by step:

```sh
# 1. extract main.dol from your disc image (Dolphin: right-click the game >
#    Properties > Filesystem > right-click "Disc" > Extract System Data; main.dol is in sys/)

# 2. find the OS routines the runtime hooks (context switch, REL linking) and paste the
#    output into config/GRHP41.toml; REL modules (vid_dll.rel) also need [[rel]] entries,
#    which prepare_game.py writes for you
python3 tools/find_os_symbols.py main.dol

# 3. recompile (writes C to gen/, plus gen/report.txt)
PYTHONPATH=tools python3 -m gekkorecomp.recomp main.dol gen --config config/GRHP41.toml

# 4a. desktop build, for development
cmake -B build -G Ninja -DR3V_GEN=$PWD/gen && ninja -C build
./build/r3vita disc.iso            # or ./build/r3vita_headless disc.iso (writes frames as PPM)

# 4b. PS Vita build
cmake -B build-vita -G Ninja -DCMAKE_TOOLCHAIN_FILE=$VITASDK/share/vita.toolchain.cmake -DR3V_GEN=$PWD/gen
ninja -C build-vita                # -> build-vita/r3vita.vpk
```

On the Vita, install `r3vita.vpk` with VitaShell and copy your disc image (any name
ending in `.iso`) to `ux0:data/r3vita/`. With `R3V_LOG=1` in `config.txt`, a log is
written to `ux0:data/r3vita/log.txt`.

The GPU renderer compiles its shaders on the console with Sony's runtime shader
compiler, `ur0:data/libshacccg.suprx`. Like other vitaGL ports, you extract it from your
own console's firmware (for example with the ShaRKBR33D tool). Without it, r3vita says
so at start-up and falls back to the software renderer, which is far too slow on the
Vita. Compiled shaders are cached in `ux0:data/r3vita/shader_cache_full/`, so the first
appearance of an effect may stutter once.

Settings go in `ux0:data/r3vita/config.txt`, one `NAME=value` per line. The file the
game writes lists the player settings; the developer switches (the same names as the
desktop environment variables below, e.g. `R3V_GX_THREAD=0`) can be added to it too.

The self-translating VPK runs the translated code from a VM block. Measured on a Vita,
it runs code as fast as the eboot's own text and as an ordinary executable block from
the [kubridge](https://github.com/bythos14/kubridge) plugin; `R3V_CODEMEM=kubridge`
uses the latter anyway, `R3V_MEMBENCH=1` logs the start-up memory timings again.
`R3V_PROFILE=1` adds a time profile of the game's functions to the log (`perf:   time
profile`, from a 1 kHz sample of the running function, with the runtime's own work in
categories; a few % slower). Code compiled on a PC (a game code file or a personal
build) carries the profile marks already (the generator writes them; set
`GK_PROFILE_MARKS=0` when building to leave them out), so there the profile is on
unless `R3V_PROFILE=0`. The log always has the game thread's CPU performance
counters (`perf:   cpu counters`: cycles, instructions, cache and TLB misses, branch
mispredictions, stalls; a new group of events every 5 seconds; `R3V_PMU=0` turns them off).
With the profile on, `perf:   hardware register time by register` says which registers
the `[hardware registers]` time went to; `R3V_REG_STATS=1` also counts every access.

`R3V_PATCH=addr=value,addr=value,...` (hex, 32-bit words in the game's RAM, up to 32)
holds those words at every video field: a way to try values in the game's data, the
way the widescreen fix does. Desktop: `R3V_CPU_LOG=from:to` logs the CPU time per
frame over those frames, to compare settings on the same pad script.

Desktop: `R3V_GL=0` forces the software renderer. Vertices are transformed on the CPU
(`gx_fast.inc`, shared with `R3V_WORKERS` helper threads); `R3V_GL_XF=1` does it in
vertex shaders instead. `R3V_GX_THREAD=0` keeps the GPU command processing on the game's
thread. Headless runs use the GPU only with `R3V_GL=1` (offscreen EGL; frames are read
back for `R3V_OUT`). `tools/pad_to_level1.txt` is a pad script (`R3V_PAD_SCRIPT`) from
boot to the first level; `docs/BRINGUP.md` lists the measuring switches.

**Controls:** Cross = A, Square = B, Circle = X, Triangle = Y, L/R = triggers, Select = Z,
Start = Start, left stick = stick, right stick = C-stick.

The runtime checks that the disc's `main.dol` is the exact file the code was recompiled
from, and refuses to boot otherwise.

## Self-test VPK

`r3vita-selftest.vpk` contains the runtime plus the recompiled `tests/gcdemo` program and
its own tiny disc image, with no game data. If it works on hardware, it shows the same
textured checkerboard and shaded triangle as `docs/selftest_frame.png`. That proves the
whole pipeline (PowerPC binary → C → ARM → Vita) on a real Vita.

## Debugging a bring-up

- `R3V_TRACE=1` logs hardware register accesses (each distinct register and value
  a few times, with the guest return address), disc reads, and every 2 s a stats
  line: interrupts delivered, pending causes, decrementer state.
- `tools/where.sh` attaches gdb to a running build and prints every guest
  thread's call stack (`f_XXXXXXXX` = recompiled function at that guest address).
- Build with `-DCMAKE_C_FLAGS=-DGK_TRACE_CALLS` to record function entries; the
  stats line then also lists the most recent calls.
- Headless runs write frames as PPM: `R3V_FRAMES=300 R3V_OUT=frames ./build/r3vita_headless disc.iso`.
- `R3V_PAD_SCRIPT="120:START,126:-,300:A+SUP"` scripts controller input for headless
  runs: from presented frame N on, hold the listed buttons (A B X Y Z L R START, UP/DOWN/LEFT/RIGHT
  for the d-pad, SUP/SDOWN/SLEFT/SRIGHT for the stick, CUP… for the C-stick, `-` for none).
- `tools/disasm.py main.dol 0x8006CE94 40` disassembles guest code.
- Memory card: `MemoryCardA.raw` in the save directory (Vita: `ux0:data/r3vita/`).
  `R3V_NO_CARD_A=1` removes the card; `R3V_CARD_B=1` adds one in slot B.
  `R3V_CARDLOG=1` logs card commands.
- `R3V_GXLOG=FRAME[:N]` logs the GX state (TEV stages, textures, blending) of the first N
  draws from a frame on. `R3V_XFB_ALWAYS=1` always presents from the guest frame buffer.
- `R3V_OUT_EVERY=N` writes only every Nth frame in headless runs.
- `tools/sample_profile.sh` takes stack samples of a running build with gdb and
  prints where the time goes.

## Tests

```sh
python3 tests/run_tests.py --random 4    # recompiler vs qemu-ppc
python3 tests/ps_tests.py                # decoder cross-checks + paired singles
python3 tests/gcdemo/run.py              # runtime end to end (frames checked)
python3 tests/gcthreads/run.py           # guest thread switching
python3 tests/gccard/run.py              # memory card protocol
python3 tests/gxcopies/run.py build/r3vita_headless   # EFB copies made later (desktop GL build)
```

## Roadmap to playable

1. **Run on a Vita.** Expect hardware-only problems (memory budget, vitaGL differences,
   speed). The log at `ux0:data/r3vita/log.txt` is the starting point.
2. **Audio.** High-level emulation of the AX DSP microcode (voice mixing, ADPCM decoding,
   resampling) feeding the existing AI path.
3. **Renderer accuracy.** Indirect texturing (water and heat effects), EFB format details,
   destination alpha, lines and points, EFB reads by the CPU. Compare with Dolphin.
4. **Speed on the Vita.** Profile on hardware. Likely work: fewer GL state changes per
   draw, vertex transform on the GPU, keeping guest registers in locals inside hot
   functions, skipping idle loops, and NEON for paired singles.
5. **Play-through.** Fix what later levels hit.

## Layout

```
tools/gekkorecomp/   recompiler: ppc.py (decoder), analyze.py, codegen.py, recomp.py
tools/               prepare_game.py, find_os_symbols.py, disasm.py, where.sh,
                     sample_profile.sh, elf2dol.py, mkgcm.py (test discs), make_livearea.py
scripts/build_game.sh  disc image -> recompiled builds -> smoke test
runtime/include/     gekko.h — the interface generated code compiles against
runtime/src/         cpu.c; gc/hw.c, boot.c, gx.c (+ gx_gl.inc, GPU renderer), threads.c, rel.c
platform/            host.h; vita/, sdl/, headless/, posix_common.c
config/GRHP41.toml   per-game recompiler config (prepare_game.py writes the real one)
tests/               differential, decoder, runtime and thread tests
```

## Credits and licence

Hardware behaviour follows public documentation (YAGCD, libogc headers) and published
PowerPC manuals. The Vita build uses VitaSDK and vitaGL (with vitaShaRK, SceShaccCgExt,
math-neon and taiHEN stubs), which are downloaded and built by the build scripts, not
kept in this repository. The widescreen fix follows RibShark's Rayman 3 widescreen code.

r3vita's own code is MIT-licensed (`LICENSE`). The libraries built into the VPK keep
their own licences (LGPL-3.0, GPL-3.0, MIT, BSD): their texts are in
[`licenses/`](licenses/README.md) and inside the VPK. Because one of them is GPL-3.0,
the VPK as a whole is distributed under the GPL-3.0, with this repository as its
source.

Rayman is a trademark of Ubisoft; this project is not affiliated with or endorsed by
Ubisoft or Nintendo. No part of the game is included: you need your own disc.
