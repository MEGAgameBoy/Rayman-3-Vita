# Bring-up log: Rayman 3 (GameCube) on r3vita

Input: `main.dol`, SHA-1 `b9d58c24b5f17d0d96e56dc278cca6b6057397b1`. Built with
Metrowerks CodeWarrior. It has 5 language files (English/French/German/Spanish/Italian),
so it is likely the European build `GRHP41`. Text is 2 MB at `0x80003100`–`0x801F4140`
and the entry point is `0x80005308`.

## Recompilation

- `find_os_symbols.py` found exactly one candidate each:
  `OSSaveContext` = `0x800C0900`, `OSLoadContext` = `0x800C0980`.
  Both match the documented context layout (in `config/GRHP41.toml`).
- Result: **8,280 functions, 150 switch tables (all sizes exact), 0 warnings,
  0 invalid instructions in reachable code**, in about 6 s. The C output is 43 MB.
- Analyzer fixes this game exposed (all general, covered by the tests):
  - linker copy/clear tables after the startup code were taken as functions →
    starts guessed only from pointers are dropped if their code hits an invalid word
  - a switch whose index and index×4 live in different registers → the bounds
    check guarding the table load sets the table size
- Desktop build: the whole game compiles with 0 errors (about 7 min on 2 cores).
  Vita build: a 20 MB ARM eboot, 0 warnings, packs into a VPK.

## Boot progress (headless, test disc with your DOL and an empty file table)

Reached, in order:
1. CPU/OS init, interrupt controller, memory interface, BAT setup (real-mode `rfi` call)
2. EXI: real-time clock and settings memory read
3. Audio: `__OSInitAudioSystem` handshake, ARAM size probe
4. SI: controller detected (standard-controller ID)
5. Disc drive init (inquiry command)
6. Video init and reconfigure; retrace interrupts at 60 Hz
7. DSP audio microcode upload via the ROM loader protocol; the microcode reports
   "running" and the game sends its first audio command list
8. GPU: command stream decoded, draw-done and token interrupts, EFB copies
9. **The game draws its own "LICENSED BY NINTENDO" screen** and keeps presenting
   frames (640×448)

Runtime bugs found and fixed on the way:
- DSP control register hid the halt bit, breaking the SDK's read-modify-write;
  the hello message must come when the DSP is un-halted, not at reset
- `rfi` to a physical address (code run with the MMU off), and `rfi` back to the
  return address (a return that also changes MSR)
- the context-switch replacement must clear the context's "saved by exception"
  flag, as the real routine does
- the disc-drive inquiry must leave the remaining-length register at 0, or the SDK retries
- switching threads from inside an interrupt handler abandoned host frames without
  resetting the exception nesting level; after 8 such switches every further
  interrupt on that thread was silently dropped
- GPU token and draw-done interrupts raised in the same instant: one handler
  acknowledged both; on hardware they never overlap, so they are now serialised
- DSP microcode boot protocol: kept the top bit of each mail, and stayed silent
  during upload
- ARAM addresses wrap at 16 MB (what the SDK's size probe relies on)

## Where it stops: missing disc files (diagnosed 2026-11-15)

The loader thread (`f_80035934`, which references `%sBIN/fix.lvl`) runs the licence
screen (`f_8003BDCC`). Under it, the sound engine (`f_8018800C`) loads
`/DRIVERS/THEMEPROG.HXG`:

1. `f_80197568` looks the path up in the disc's file table (`f_800B11DC`, returns
   -1 when absent). On success it opens the file, allocates a buffer and fills an
   in-memory file object at `0x805D643C` (+60 entry number, +64 size, +68 position).
2. On the test disc the lookup fails, so the object stays "not open" (+60 = -1).
   `f_8018800C` does not check the result.
3. The parser `f_801CAC50` opens the "file" (the game's `fopen` at `0x80197664` is
   a stub returning that same object) and reads header words. Each read returns
   0 bytes (the object isn't open), so its variables keep the `0xCD` fill of
   Ubisoft's allocator.
4. A header count of `0xCDCDCDCD` × 52 bytes gives an allocation request of
   `0xCDCDCDA4`, which fails: `f_8006CE94` prints `ERROR: failed to alloc memory`
   and halts.

An earlier version of this log blamed a runtime inaccuracy (the heap had room
left). That was wrong: the request size itself was garbage. **The next step needs
the full disc image.** With it, this lookup succeeds and loading continues
(`fix.lvl`, textures, sound banks).

Frame pacing checked: the licence screen runs at a steady ~30 fps (every other
retrace).

## Since then (no disc needed)

- `scripts/build_game.sh disc.iso`: one command from disc image to all builds
  plus a headless smoke test (`tools/prepare_game.py` extracts `main.dol` and
  writes the config)
- `R3V_PAD_SCRIPT`: scripted controller input for headless runs, to get through menus
- memory card emulation (slot A, 512 KB image `MemoryCardA.raw` next to the saves).
  Tested at the protocol level by `tests/gccard`. The game sees the card at boot
  but hasn't sent card commands yet.

## With the full disc (from 2026-11-30)

Disc: GRHP41, 811 files. Reached, in order, by headless runs with scripted input:

1. Licence, Ubisoft and Dolby logos, language selection (A accepted once the SI
   raised its polling interrupts).
2. Memory card check, then the intro trailer (video).
3. Title screen ("Press START") with its real-time 3D background, and the attract
   video when left idle.
4. Main menu (New / Load / Options / Album), save-file name entry, "save to
   memory card?", **Save Successful**.

Fixed on the way:
- **SRAM layout**: language and flags were at the wrong offsets, and the flash ID
  checksums were 0. The card library checks those when it finds an unlocked card
  and reported the card as damaged.
- **Memory card format**: a new card image is now formatted exactly as
  `CARDFormat` does it (header, two directories, two block maps with valid
  checksums), as Dolphin does.
- **REL module**: videos are decoded by `vid_dll.rel`, code the game loads and
  links at run time (`OSLink`). The recompiler now links each REL at a fixed
  address (`[[rel]]` in the config, found and placed by `prepare_game.py`) and
  recompiles it with the DOL. The runtime hooks `OSLink`/`OSUnlink`
  (found by `find_os_symbols.py`), copies the module to that address and runs
  the game's own `OSLink` there, so the relocated module in memory is
  byte-identical to what was recompiled. The arena is lowered to keep the heap
  out of that area.
- **What is on screen**: frames were presented on every EFB→XFB copy. The video
  player copies twice per frame, the second time a cleared EFB, so only black was
  shown. Now the frame the VI points at is presented. Copied frames keep a host
  RGBA copy (no YUYV conversion), and frames drawn into the XFB by the CPU are
  detected and converted.
- **Display lists**: commands written while the CPU FIFO is not the GPU FIFO
  (`GXBeginDisplayList`) were executed immediately. That desynchronised the
  command parser and the game waited forever on a draw sync token. They now only
  go to memory, to be run when the list is called.
- **GX command buffer** grows for large primitives drawn straight through the FIFO.
- **Thread re-creation**: the game creates threads again on the same `OSThread`
  structures (the video player does this on every video). Resume records are now
  consumed when used, and a record whose context was rewritten by
  `OSCreateThread` is dropped. Host threads of exited guest threads are reused.
  Before, the second video resumed a dead thread's stale frame and corrupted the
  heap.
- **EXI interrupt line**: computed from all channels' status and mask bits. An
  acknowledgement of a transfer interrupt used to drop the card's "erase
  finished" interrupt, so saving failed.

Then, scripted further: "Save Successful" → opening video → story scene → **the first
level (The Fairy Council), running in-engine** with the HUD and tutorial text; Start
opens the in-game pause menu.

## Speed and the GPU renderer

Profiling the first level (`tools/sample_profile.sh`) with the software renderer: about
90% of the time was spent rasterising triangles, and the game's own code was a small
share. So the next step was a GPU renderer (`runtime/src/gc/gx_gl.inc`, OpenGL ES 2):

- The CPU still decodes the command stream and transforms and lights vertices. The
  GPU rasterises into an EFB framebuffer object and runs each TEV configuration as a
  generated fragment shader (cached by configuration). It also does alpha test, fog,
  depth and blending.
- Consecutive primitives are batched into one draw until a BP register changes.
- EFB copies to texture stay on the GPU, keyed by their destination address. Copies to
  the XFB become textures and are presented through the same VI logic as before.
- Desktop (Mesa, offscreen EGL): boot to the first level in 83 s instead of about
  280 s, and the game waits for the next retrace about a third of the time in the
  level, so desktop now runs at full speed.
- On the Vita it runs through vitaGL, which compiles the shaders on the console with
  `libshacccg.suprx` and caches them in `ux0:data/r3vita/shader_cache/`.

## First run on hardware (2026-11-30)

The first VPK crashed before `main` and left no log. Its core dump, parsed with
vita-parse-core, showed `_start` calling `memset` through a linker veneer. The module
had been loaded 0x49000 bytes above its link address. The veneer held `memset`'s
absolute link-time address with no relocation, so the jump landed inside an unrelated
function (`glMatrixRotated`), which wrote through a null pointer.

The code is about 20 MB, more than a Thumb branch reaches (16 MB), so ld inserts
long-branch veneers: 277 of them, all broken the same way. VitaSDK's binutils makes
veneers position-independent by default. The stock binutils used here needs
`--pic-veneer` (now set in CMake for the Vita target, and in the toolchain wrapper), plus
`--no-merge-exidx-entries` and 64 KiB-aligned data, also as VitaSDK does.
`tools/check_vita_elf.py` runs after every Vita link and fails the build if an absolute
veneer or a misaligned segment comes back. The log now starts with the build time and
the free memory.

Second hardware run: it booted, but at 0-1 fps. The log showed `vitaGL init failed`:
`vglInitExtended` returns whether vitaGL had to lower the resolution, not whether it
started, so the GPU renderer was switched off by mistake. Fixed. The log now has a
`perf:` line every 5 s (fps, share of time in GPU command decoding, GL calls,
presenting, the game; vertex rate, decoding and transform shares; texture decodes).

Third hardware run (GPU renderer on): menus and logos at 50-90 fps, but 3D at 2-3 fps.
About 45,000 vertices per frame. The CPU spent ~17% of the time decoding them and ~31%
transforming and lighting them; GL calls took 9% and the game itself ~22%. Video is
limited by the game's own decoder (recompiled code, ~85%). Changes:

- **Vertex transform and lighting on the GPU** (`gen_xf_vs`): XF matrix memory, lights
  and channel colours are uniforms. Per-vertex matrix indices go in as attributes, and the
  vertex shader does what `xf_vertex` did. `R3V_XF_CHECK=1` draws each batch both ways
  and compares the pictures: 20,000 batches from the title screen into the level, no
  difference. `R3V_GL_XF=0` returns to the CPU transform.
- **Vertices decoded straight into the GPU buffer** (`gl_decode_raw`), from a
  per-primitive plan of the attributes present; colours stay bytes; indexed draws.
- **Bug fix:** per-vertex matrix indices were divided by 3. They are row numbers, like
  the MATINDEX defaults (`GX_PNMTX1` = 3), so skinned models used the wrong matrices.
- The `GL error 0500` came from `glPixelStorei(GL_UNPACK_ALIGNMENT)`, which vitaGL
  rejects. Removed.
- `ux0:data/r3vita/config.txt`: `NAME=value` lines become environment variables on the
  Vita, so the desktop switches (`R3V_GL_XF=0`, `R3V_GL_SCALE`, ...) work there too.

Fourth hardware run: 2D was fine, but with the GPU transform no 3D at all was visible
(with the CPU transform it had been dark blue and glitchy). The cause was not the
shaders. **vitaGL returns negative numbers for valid uniform locations** (a negated
pointer); only -1 means "not found". The renderer skipped every upload whose location
was not `>= 0`, so on the Vita no matrix, TEV colour, fog setting or sampler unit ever
reached the shaders. All checks are now `!= -1`. Found by running vitaGL's GLSL-to-Cg
translator on the host on the generated shaders (they translate and compile with
NVIDIA's `cgc`), which ruled out the shader text, then reading vitaGL's
`glGetUniformLocation`.

Also: fog depth now comes from a varying (clip z and w, divided per fragment) instead
of `gl_FragCoord.z`, which vitaGL maps to `WPOS`. `R3V_FOG_FRAGCOORD=1` brings back the
old way for comparison.

Fifth run: no change, so the uniforms were not the whole story. The shaders had been
compiled with vitaShaRK's fast settings (`SHARK_OPT_UNSAFE`, fastmath, fastprecision,
fastint). `fastprecision` lets the compiler use half floats, and this renderer needs
full floats: 24-bit depth values for fog, 342-pixel viewport offsets, world-space
positions in the GPU transform. Now `SHARK_OPT_DEFAULT` with fastmath only;
`R3V_SHADER_FAST=1` restores the old settings. vitaGL's shader cache is keyed by the
shader source alone, so each setting has its own cache folder
(`shader_cache_full`, `shader_cache_fast`).

To stop guessing, the renderer now runs a **self-test at start** and logs it: a
uniform array indexed by a byte attribute in a vertex shader, vertex shader precision
(1000.125 - 1000), fog-style 24-bit arithmetic in a fragment shader, and a fragment
shader uniform array. Each draws into a small framebuffer and reads one pixel back.
All four pass on Mesa. `R3V_GL_NOTEST=1` skips it.

Sixth run, first self-test results from the Vita:
- **`int()` rounds to nearest on the Vita's GPU** (ties to even): `int(5.5)` is 6,
  `int(40.5)` is 40. GLSL truncates. The transform shader picked matrix rows with
  `int(index + 0.5)`, so on the Vita every odd row number (`GX_PNMTX1` = 3, ...) read
  the wrong matrix. Now `int(floor(...))`, exact on both.
- Fog-style arithmetic works but a varying carries about 17-18 bits, not 24 (zc off by
  16 in 16.7 million): harmless for fog.
- Vertex shader precision and uniform arrays are fine at full precision.
The screen was still black apart from the HUD, so there are now **debug views**,
chosen with `R3V_GL_VIEW`: normal, no
fog, vertex colour only, texture only, white (shows where geometry lands), no depth
test. Each one tells which input of the picture is missing.

Seventh run: still no 3D, in every view, so the GPU transform puts nothing on screen
on the device. With the user's `libshacccg.suprx` in Vita3K's `ur0:data/`, Vita3K now
runs the real vitaGL path (it needs `backend-renderer: Vulkan`; Mesa's lavapipe is
enough, the OpenGL backend shows a black screen). There **both transforms draw the
title's 3D correctly**: the remaining fault exists only on the hardware.

So the Vita build now probes at start: the first 24 perspective batches are also drawn
offscreen with the CPU transform and with variants of the GPU draw (as is, indices from
client memory instead of an index buffer, all attributes as floats), read back and
compared. The first variant that matches on 80% of the batches is kept; if none does,
the CPU transform takes over. The log says what was picked. `R3V_XF_PROBE=0` skips it,
`R3V_XF_VARIANT=1|2` forces a variant. On desktop every variant matches (also checked
with `R3V_XF_CHECK` over 20000 batches each). In Vita3K `glReadPixels` returns zeros,
so the probe gives up after 400 batches and keeps the GPU transform.

Vita3K test loop (as user `tester`): `KEYS='45:x 90:Return' EVERY=20 T=250
/home/tester/runcap.sh -r RAYM30001` presses keys at given seconds (xdotool; x is
Cross, Return is START) and screenshots the virtual display into `/tmp/cap`. Log
lines also go to `sceClibPrintf`, which Vita3K prints, since its `log.txt` is only
flushed on a clean exit.

### Testing in Vita3K

Vita3K runs the VPK here (Xvfb + Mesa llvmpipe, OpenGL backend). The current version
needs Qt 6.11, so it is built from the last version before Qt (commit `91f533f8^`).
Notes:
- run it as a normal user with a clean environment, and `SDL_AUDIODRIVER=dummy`
  (without an audio device it crashes in `sceAudioOutOpenPort`)
- in `config.yml`: `initial-setup: true`, `show-welcome: false`,
  `show-live-area-screen: false`
- install by extracting the VPK into `ux0/app/RAYM30001`, put the disc in
  `ux0/data/r3vita/disc.iso`, run with `-r RAYM30001`
- it loads the module at 0x80005000, not at its link address, which also checks the
  veneer fix

It runs the game with the software renderer (no `libshacccg.suprx` here), at a few fps
on two server cores. That makes it a crash and boot check, not a speed measurement.

## Next steps

1. First run on a Vita: memory, vitaGL behaviour, and speed. The CPU side (game code,
   command decoding, vertex transform) will be the limit there.
2. Audio (AX HLE): the game runs with a silent DSP stub.
3. Renderer accuracy against Dolphin: indirect textures, destination alpha, lines and
   points, EFB peeks.

## Tools used

`R3V_TRACE=1` (register traces, disc reads named by file, ARAM DMA logs, interrupt
stats), `R3V_GXLOG=FRAME[:N]` (GX state of the first N draws from a frame on),
`R3V_CARDLOG=1` (memory card commands), `R3V_XFB_ALWAYS=1` (always present from
the guest XFB),
`tools/where.sh` (guest stacks of a running build), the `-DGK_TRACE_CALLS` build
(recent guest calls), `tools/disasm.py main.dol ADDR [N]`, and gdb breakpoints on
`f_XXXXXXXX`. At entry to a recompiled function, guest register rN is at
`$rdi + 4*N`, LR at `$rdi + 648`, and guest RAM starts at `*(char**)&gk_mem`.

## Speed on the Vita: first measurements and fixes

The Vita now renders correctly (the probe picks a working draw variant, or the CPU
transform). Speed work, step one, is measuring where time goes on the device:

- **Idle loops** no longer spin. The recompiler finds three-instruction loops that poll
  a small-data variable until it changes (the OS idle loop in `__OSReschedule` and four
  others in this game) and emits `GK_IDLE`, which sleeps 0.1 ms at a time until the
  next interrupt and counts the time. On desktop that loop alone was 40% of all CPU
  samples; the perf line now shows it as "idle".
- The perf line's **decoding** figure no longer includes GL batch flushes (they were
  counted twice), and the second line counts **guest thread switches** per second.
- `R3V_PROF=file` (headless, Linux) samples the program counter every millisecond;
  `tools/prof_report.py exe file` turns that into a function profile.
- Cheap fixes from the desktop profile: the write-gather pipe (every GX command and
  immediate vertex is an MMIO store to 0xCC008000) skips the generic MMIO dispatch,
  and indirect calls (`gk_call`, C++ virtual calls) go through a 4096-entry
  direct-mapped cache before the binary search.
- The GPU-transform probe gained two variants and now prefers **client arrays**
  (vitaGL copies them into per-frame memory instead of allocating a buffer per
  draw with `glBufferData`), and logs the pixel bounding boxes of the CPU and GPU
  pictures for its first three batches.

Device log after that build: the probe found that **every GPU-transform variant draws
zero pixels** on the hardware (the CPU picture of the same batch covers the screen),
so the Vita runs the CPU transform: about 100k vertices/s at 2-3 fps in 3D, with
transform+lighting 30% and decoding 17% of the time (about 3 and 1.7 microseconds per
vertex). Idle was 1-3%, guest thread switches 0/s in 3D: the time really is spent.

Next build:
- CPU transform: XF state is decoded once per primitive (projection, material and
  ambient colours, enabled lights, light colours and positions, texgen setup) instead
  of per vertex, with no divisions in the per-vertex code (the old code divided by 255
  32 times per vertex). Checked against the GPU transform over 20000 batches: 0 differ.
- CPU-transform batches are indexed: each vertex is converted to clip space once
  instead of once per triangle corner (three times for strips), and uploads shrink.
- Decoder: no per-vertex copy of the VAT struct, array bases read once per primitive.
- Probe: 8 judged batches instead of 24 (the readbacks made it run at 0.2 fps), and on
  the first one it draws the real shader's **stages** in white and logs the pixel
  counts: attributes only, + position matrix, + projection, z forced to 0, constant
  matrix rows, projection/viewport baked in as constants, divided by w in the shader.
  The first stage that drops to zero is the broken step.

## Speed, round three (2026-12-06)

Device log of the previous build (first level, CPU transform, 2.4 fps, about 40,000
vertices per frame): GPU commands 73% of the time (vertex decoding 16%,
transform+lighting 25%, GL calls 10%, the rest mostly the conversion to the GL vertex
layout), the game 25%. Everything ran on one of the Vita's three usable cores.

To measure without a Vita:
- `tools/pad_to_level1.txt`: a pad script that goes from boot to the first level
  (new game, name, save, videos skipped). `R3V_PERF_EVERY=n` reports every n frames.
- `R3V_TIME_SCALE=k` slows the guest clock k times, so the ARM build under qemu
  (`qemu-arm`, about 12x slower) sees the same work per frame as a fast machine and
  the pad script lands at the same moments. `R3V_PROF_FRAME=n` starts the sampler at
  frame n; samples outside the executable are attributed to libraries.
- `R3V_GXCAP=file:frame:n` records n frames of primitives (vertex data, CP/XF state)
  and main memory; `R3V_GXBENCH=file` replays them through the old and the new vertex
  path and times both, also under qemu. `R3V_VCHECK=1` runs the old path beside the
  new one on every vertex and logs differences. `R3V_NULL_RASTER=1` skips the software
  rasteriser; `R3V_GX_SLOW=us` adds a delay per primitive.
- The ARM Linux build for qemu must define `GK_NO_FUSED_FMA` like the Vita: without
  it `fma()` from libm (software on VFPv3) took 25% of the samples.

Changes:
- **One-pass vertex path** (`gx_fast.inc`): a plan made once per primitive (attribute
  formats and offsets, the texture coordinates the batch uses, matrices, the viewport
  folded into two constants per axis) drives a single pass that writes the packed GL
  vertex (24 + 12 bytes per texture coordinate instead of 120). Byte-swapped loads.
  Replay of four level frames: 2.1x faster than decode + transform + convert on ARM
  (qemu), 2x on x86. 24 million vertices compared with the old path: none differ.
- **Worker threads** take parts of large primitives (48+ vertices per part). Guest
  threads are pinned to core 0, helpers to cores 1 and 2. A hand-off is checked and
  timed at start ("vertex workers: n").
- **GX thread** (`R3V_GX_THREAD`, on by default with GL): command processing, vertex
  work and all GL calls run on core 1, like the GPU beside the CPU. Gather-pipe chunks
  and VI fields go through a queue (at most 256 KB ahead, about the console's FIFO);
  draw-done and token signals come back as events that the CPU side turns into PE
  interrupts. The game still waits for draw-done once a frame (it spins on a flag), so
  the overlap is within the frame.
- **Gather pipe**: writes are byte-swapped stores into a 16 KB buffer, handed over at
  sync points (CP/PE/PI-pointer reads, FIFO register writes, VI ticks, thread
  switches, idle waits). Before, every write went through a byte loop and every 32
  bytes through the parser. Bug found on the way: `GXEndDisplayList` reads the FIFO
  write pointer to size the list, so that read must flush first.
- Rewrites of unchanged BP state registers are dropped before they end a batch
  (about two thirds of the 2000-5000 BP writes per frame in the level).
- Textures are hashed once per frame (epoch: XFB copy, TLUT load, texture cache
  invalidation) instead of at every bind: a hash touches up to 256 cache lines.
- GL state shadow: unchanged program, texture, blend, depth, cull, scissor, colour
  mask, framebuffer and viewport calls are not sent again.
- **Floating point in the game code**: FPRs live in C locals like GPRs and CR fields
  (synced around calls), and the Vita build uses plain float conversions instead of
  the bit-exact PowerPC ones and skips the 25-bit multiplier emulation (`GK_FAST_FP`):
  each of those moved a value between VFP and integer registers. Level CPU time of the
  game under qemu: -18% (qemu emulates VFP conversions in software, so the device
  should gain more).
- The time base no longer needs a 64-bit division per read (40.5 ticks per us).
- The CPU transform is the default again (`R3V_GL_XF=1` for the GPU one): it is the
  path known to draw right on the device, and it batches across matrix loads, which
  the GPU path cannot.

The perf line now reports the GX thread and the game thread separately, and a third
line gives per-frame vertices, primitives (and how many the workers shared), BP
writes (and how many were unchanged), EFB copies and the vertex work share.

## Round four (2026-12-06, after the first playable log)

The device log of round three: title 10-20 fps, gameplay up to 25 fps (about 20 in
the first level, 11-14 with 40-50k vertices per frame). The GX thread was the limit
(96% busy, 82% of it vertex work), and "vertex workers: no answer": the helper never
ran. Guest threads are created on core 0 and the helper was created there too, to
move itself to core 2 when it first ran; but the start-up check spins on core 0
waiting for it, and the Vita does not time-slice threads of equal priority, so it
never ran. Helpers (`host_helper_create`) now start on their own core.

**Stuck cutscene / no sound: the AX microcode.** The game's audio library sends the
DSP a command list every 5 ms (`0xBABEnnnn` with the size, then the address). The old
stub never answered, so the library never finished a frame: no sound, and voices
never reached their end, so the scene where Murphy explains the score (it waits for
the line of dialogue to finish) never went on. `ax.c` now runs the lists: setup,
the PB list (decode ADPCM/PCM from ARAM, linear resampling, volume envelope and
left/right mix with ramps, loop and end handling, sub-frame parameter updates),
output to the buffer the audio DMA plays, then answers `0xDCD10002`. This game's
lists: `00` setup, `07` main L/R from memory (ignored), `02` PB address, `03`
process, `12` one word, `0A` compressor table, `0E` output (surround, L/R), `0F`
end. PBs are 0xEC bytes (93 words of fields as in the SDK, then padding), mixer
control 16 bits. The DMA buffer holds right, left; the player swapped them before.
`R3V_AX=0` turns it off, `R3V_AXDUMP=n` logs lists and running voices, headless
`R3V_WAV=file` records the output (levels and spectrum checked: music, no clipping).

**Stick**: round dead zone with the rest of the travel rescaled, an octagonal gate
of 0.79 (main) / 0.72 (C) of full range like the console's sticks, and a response
curve (`R3V_STICK_CURVE`, default 1.5) because the Vita's short sticks give the
same output for a much smaller movement.

**Vertex path**: when nothing is lit, modelview, projection and viewport fold into
one 4x4 matrix per primitive (NEON on the Vita: three multiply-adds per vertex);
indexed attributes are prefetched eight vertices ahead. Replay benchmark on x86:
2.3x the old path (was 2.0x), results within 3e-5.

**The game spins on the draw-sync token** (`GXReadDrawSync` in a loop, function
800B7B20 called from 801546DC) while the GX thread works: that was most of the
"game" figure on the game thread. A token read that sees no change while the GX
thread is busy now sleeps in 20 us steps until a signal arrives (counted as idle).
On desktop the game thread went from 80% to 11-19% busy in the level.

**Workers take pieces**: work is cut into 64-vertex pieces that the GX thread and the
workers claim one at a time (job generation in the counter, so a late worker cannot
take a piece of the next job), instead of fixed halves where the GX thread waited for
the slower half. Replay with one worker on x86: 3.1x the old path.

Tools: headless `R3V_AUTOSTEER=frame` steers towards red on screen (not good enough
to finish the flight: lums and mushrooms have the same colour in this dark level).

## Round five (2026-12-06): playable, sound, then the game thread

Device log of round four: the cutscene goes on now, the stick feels right, sound
works but crackles. Workers run (first hand-off 24 us). Heavy scenes: 12-15 fps,
GX thread 63-90% busy, game thread 85-92% busy with "audio" (the AX emulation)
11-13% of it: the game thread was the limit.

- **Crackling**: the old output resampled each 5 ms block on its own, restarting
  its phase (a 200 Hz rattle), and played with no buffer, so any late block was a
  gap. `platform/audio_out.c` keeps one resampler across blocks, builds up a
  latency target first (`R3V_AUDIO_LATENCY`, 100 ms), corrects drift by up to 2%,
  and with `R3V_AUDIO_STRETCH` (on) slows the sound down without changing its
  pitch when the game delivers less than real time (WSOLA: 16 ms grains placed
  where they best match the previous one, up to 2x). Tested with recorded game
  audio fed at 100/80/60/45% speed with delivery jitter: no dropouts down to 60%,
  pitch kept, no clicks; without stretching 140 dropouts at 80%.
- **AX on its own thread** (core 2, priority above the worker): the game thread
  only queues the lists; the "done" mail is delivered at its next interrupt check.
- **Calls keep the ABI's saved registers**: after a call the locals of r2, r13,
  r14-r31, f14-f31 and cr2-cr4 are no longer reloaded, unless the callee (or one of
  its callees) can change them: the recompiler computes, for every function, which
  of those it writes without saving (helpers like `_restgpr_N`, `OSLoadContext`
  and functions calling them), over the call graph to a fixed point. 8390 of 8396
  functions keep them all or most; HLE hooks and functions with savepoints count
  as changing everything. `GK_NO_ABI_RELOAD=1` turns it off, `GK_CLOB_DUMP=file`
  lists the result.
- **Guest RAM in physically contiguous memory** on the Vita (`R3V_PHYCONT=0` to
  turn off): the system maps it with large pages, so the game's accesses over its
  24 MB stop missing the TLB, which covers only 512 KB of 4 KB pages.
- **memcpy and memset on the host**: the C library's byte-at-a-time copy
  (0x800031EC) and fill (0x80003130) were 5% of the game thread's samples under
  qemu. `runtime/src/gc/hle_mem.c` replaces them with host `memmove`/`memset`
  when the range is in RAM (the guest loop otherwise, for MMIO). Hooked with
  `@abi`, so the recompiler still analyses the original body for the
  saved-register rule above. `find_os_symbols.py` finds both by structure.
- **config.txt grows with new versions**: settings the template has and an
  existing config.txt never mentions are appended to it, commented out, with
  their explanations (the log says how many). Before, a config written by an
  older build never showed new options such as `R3V_AUDIO_STRETCH`.
- **"GX thread busy" could pass 100%**: a frame presented from inside an EFB copy
  was counted both as decoding and as presenting. Now counted once, as
  presenting. Busy figures in earlier logs were too high when that happened.
- **Checked**: early frames 0-650 identical to the reference run, the level runs
  to frame 2500 with 43-62k vertices a frame, GX bench 0 of 24M vertices differ,
  recompiler tests 19/19, Vita3K boots to the menu with the GX thread, one vertex
  worker, the DSP thread and 25 MB of contiguous guest RAM.

## Round six (2026-12-07, after the round-five device log and a crash dump)

Device log of round five, first level: 12-30 fps in 3D. In the heavy scenes (30-59k
vertices a frame, 12-18 fps) the **GX thread was the limit**: 86-95% busy, 65-74% of
it vertex work, GL calls 13-19%; the game thread 65-89%. Sound with stretching on
sounded glitchy. The game crashed when the part of the first level where Globox
hides was loading.

**The crash** (core dump of the GX thread): inside vitaGL, drawing the quad that
sets up the scissor test, a write through a null default-uniform buffer. That
happens when `sceGxmBeginScene` failed for a framebuffer, here during an XFB copy
(640x448). Every EFB copy used one framebuffer and attached its target texture to
it; for a texture of another size vitaGL destroys the render target and the depth
buffer and makes new ones, and frees the old ones only a few presented frames
later, from a per-frame list of 128 render targets with no bounds check (its list
of other buffers to free holds 16384, also unchecked, and every draw added two:
`glBufferData` allocated a new vertex and index buffer each time). A stretch of
copies and draws without a presented frame, like an area loading, can run out of
render targets or memory. Fixes:
- **A framebuffer per copy size** (up to 8, least recently used replaced): copies
  of the same size never recreate a render target.
- **No buffer allocation per draw** (see the GPU rings below).
- **Frames shown again**: vitaGL frees memory only when a frame is presented, so
  after 48 copies or 4000 draws without one, or when a batch does not fit in the
  rings, the last frame is presented again (at a point between batches). The
  second perf line counts these ("frames shown again").

**Vertex work** (`gx_fast.inc`). A level capture (94,404 vertices) shows what the
game draws: 47% unlit with indexed float position, RGBA8 colour and one float
texture coordinate, 22% the same with two texture coordinates, 30% lit by two
diffuse lights (direct RGBA8 colour, indexed float normals), the rest under 1%.
- **NEON loop** for those formats, with no float compares and no float-to-integer
  moves to ARM registers (each stalls the Cortex-A9 for ~20 cycles): colour bytes
  are converted and stored by NEON, light terms are clamped with vmax, 1/sqrt is
  vrsqrte with two Newton steps.
- **Specialised loops** for the four common cases (unlit or lit, one or two
  texture coordinates; all attributes indexed by 16 bits, one position matrix):
  the plan lives in locals, so stores to the output do not force reloads (in the
  general loop the compiler reloaded the plan after every store, because a byte
  store may alias anything).
- Counted with qemu's execution log on 60 primitives (23,581 vertices) of the
  capture, per vertex: old loop 405 instructions with 5.7 float-to-ARM moves and
  1.8 divisions/square roots (about 536 cycles with ~20 per move); general NEON
  loop 312 (about 318 cycles); specialised loops 88 instructions, no stalls (about
  94 cycles). Under qemu the NEON code runs slower than VFP code (qemu emulates each
  NEON instruction), so qemu timings say nothing here; the instruction counts do.
- Same results: GX bench check 0 of 94,404 vertices differ (positions, colours,
  texture coordinates; no colour byte off by one), on ARM under qemu.
- `R3V_NEON=0` turns the NEON loops off, `R3V_NEON_SPEC=0` only the specialised ones.

**GPU rings** (Vita): vertices and indices of a batch are written straight into
GPU-mapped memory (a 32 MB and an 8 MB ring from `vglAlloc`; the ring size must divide 2^32), and the draw points
vitaGL at them with `vglBufferData`. Before, every draw had `glBufferData` allocate
two buffers from vitaGL's heap, copy the data and queue the old buffers for freeing.
What the GPU may still read starts at the ring position of four presented frames
ago (vitaGL keeps three in flight); a batch that does not fit goes to the heap and
the old path. `R3V_GPU_RING=0` turns them off.

**The game thread** (the next limit once the GX thread is fast; 65-89% busy in the
log). A desktop profile of the level (frames 2150-6000, rasteriser off) shows no hot
spot: the hottest game function is 5%, the top ones are large floating-point
routines, and in their ARM code over a third of the instructions are loads and
stores of the register copies around calls.
- **Call summaries** (recompiler): for every function, the registers it or
  anything it calls may read or write (U) and may leave changed (W), over the call
  graph to a fixed point (GPRs, FPR halves ps0 and ps1, CR fields). At a call site
  only the locals in U(callee) are written back to the CPU struct and only those
  in W(callee) reloaded; before, every call wrote back all registers the caller
  had changed and reloaded all volatile ones plus every ps1. Indirect calls, `sc`
  and `rfi` count as ABI calls (volatile registers, plus r1, r2, r13); the
  OSSaveContext savepoint is transparent like an interrupt (the context saved
  there is only restored into the same thread at the same point); OSLoadContext
  reads r3 and never returns to its caller. r1, r2 and r13 are always written
  back: the exception handler builds its frames below the interrupted r1 (with a
  stale r1 it overwrote the caller's frame: the first try hung in the video
  thread). A call may only change what it touches (W within U), else a reload
  would pick up a value that was never written back (the second try failed to
  load a file at boot). 8365 of 8396 functions get a known set; per call site the
  write-backs go from 18.5 to 9.7 and the reloads from 14.3 to 7.4 on average. ARM
  code of the four files holding the hottest functions: 11% fewer instructions and
  19% fewer loads/stores (17% and 31% in the hot functions). `GK_NO_CALL_SUMMARY=1`
  turns it off, `GK_SUMM_DUMP=file` lists the sets.
- **Write-gather pipe inline**: a store to 0xCC008000 is appended to the runtime's
  buffer in the generated code instead of through two calls (about 9% of the game
  thread's samples on desktop).
- Checked: recompiler tests 19/19; frames 0-650 identical to the reference run (the
  intro video after it follows real time); 5000 frames into the first level with
  the stick script (Murphy flying, red lums, tutorial texts).

**A hang at the intro video** (found in Vita3K, about one start in two with a fresh
memory card, also with last round's DSP thread but rarer there): the game thread
spun with interrupts off in the game's `__DSPHandler`, which polls the DSP mailbox
after every DSP interrupt. At the video the game halts the DSP, then resets it and
leaves it halted. An AX list finished by the DSP thread in that window was answered
(mail 0xDCD10002 and the DSP interrupt bit) when the game read the control
register; the reset then cleared the mailbox but not the interrupt bit, and the
handler waited for a mail that never came. Now the answer is only posted by a
running DSP (booted, not halted, previous mail read), a reset drains the DSP thread
and drops its answers and clears the DSP interrupt with the mailboxes. Checked in
Vita3K: 0 hangs in 13 fresh starts after the fix.

**Stall report**: when a perf interval presents no frame, the log adds a `stall:`
line (the game thread's lr, ctr, r1, r3, msr; what the GX thread is doing; the
vertex job state) and, once, the last 64 DSP events (`dsp:` lines).
`R3V_DSP_LOG=1` logs every DSP event as it happens.

**Sound**: stretching is off by default (`R3V_AUDIO_STRETCH=1` to turn it on) and
the buffer is 150 ms (`R3V_AUDIO_LATENCY`).

**Perf line**: the game thread's split no longer includes the sound emulation,
which runs on core 2 (shown on its own); the second line shows how busy the vertex
worker was and the frames shown again.

## Round seven (2026-12-07, after the round-six device log and two screenshots)

Device log of round six: the Globox area no longer crashed but showed the water
reflection over everything; 13-20 fps in heavy scenes. The game thread was the
limit there (70-94% busy running game code, waiting for the GX thread 0%); the GX
thread was 45-78% busy, more than half of it vertex work.

**Broken picture in the Globox area**: the area renders its water reflection into
the EFB and copies it to a texture in the middle of the frame, then draws the scene
on top with the depth test. vitaGL ends the scene at every framebuffer switch and by
default neither stores nor reloads the depth buffer across scenes, so after the copy
the depth buffer came back undefined and the reflection quad won everywhere (the
debug views that turn off the depth test made the scene visible again). The EFB
framebuffer now keeps its depth across scenes (`vglSetFramebufferStoreLoadMode`).

**Intro video flicker**: frames are presented on every copy to the XFB, because in
this game the VI never ends up pointing at a buffer whose tags are intact. The
video player copies a blank EFB into the XFB and then the picture into the same XFB
within one field, so every other presented frame was black. A copy with nothing
drawn since the previous one is now presented at the next VI field, unless another
copy comes first (`R3V_DEFER_BLANK=0` for the old behaviour). Frames 0-600 are
identical to the reference run; from 650 on the video plays without black frames.

**Frameskip** (`R3V_FRAMESKIP=n` draws one frame in n+1, up to 4; `auto`): a frame
ends at a copy to the XFB with vertices drawn since the previous one (counting the
video's blank copies locked frameskip 1 onto them). In a skipped frame the GX
thread follows every state change and answers the PE tokens and draw-done waits but
draws nothing, makes no EFB copies and presents nothing; its XFB is tagged so the
screen keeps the last drawn frame. A frame whose copy does not clear the EFB is not
followed by a skipped one. `auto` skips every other frame only while the GX thread
is busy for nearly the whole frame time and longer than the game thread needs to
make a frame (averaged). The game runs at 30 fps by design: on desktop the level
keeps its frame rate with `auto` and skips almost nothing; with the GX thread slowed
down (`R3V_GX_SLOW=150`) the game went from about 20 to about 27 frames per second
(14 of them shown). When the game thread is the limit, as in the round-six device
log, skipping would only show fewer frames. The perf line counts skipped frames.

**Vertex output staging** (Vita): the vertex loops wrote straight into the GPU ring,
uncached memory, with five small stores per vertex. Each run of up to 64 vertices is
now built in a cached buffer on the stack and copied over in one go
(`R3V_VSTAGE=0` to compare).

**Paired-single loads and stores**: `psq_l`/`psq_st` with an unscaled float GQR (the
common case) are done inline in the generated code; before, each went through a
helper that reloaded the memory base and decoded the GQR.

**Counters**: `R3V_PERF_MORE=1` adds timebase reads, interrupt checks and indirect
calls per frame (desktop, first level: about 190, 50-75 and 5000: the game thread's
time is the game's own code).

- Checked: recompiler tests 19/19 and the paired-single tests; frames 0-600
  identical to the reference run; 5000 frames into the first level with
  `R3V_FRAMESKIP` off and auto, frameskip 1 and 2 through the intro video and the
  title screen (5000 frames with 1); Vita3K: fresh-card starts to the intro video
  with frameskip off, 1 and auto. The Globox area itself was not reached in testing.

## Round eight (2026-12-08, after the round-seven device log)

Device log: the Globox area was still unreadable; heavy scenes ran at 14-20 fps
in steps (30, 20, 15) and did not go higher with the CPU overclocked; dialogs
and cutscenes drifted out of sync with their voices.

**Sound blocks**: the audio interrupt fell due every 5 ms of real time, but the
game thread only ticks the hardware at loop back-edges and in its idle loop, and
the tick log (R3V_DSP_LOG=seconds, with timestamps now) showed gaps of 12-18 ms
even on the desktop. Each block that fell due in a gap repeated the buffer
already played and raised an interrupt the game never saw: it mixed 70-170 of
the 200 frames a second. The sound crackled and its streams, the voices among
them, ran slower than the picture, which follows the clock. Late blocks are now
owed and handed over as soon as the game has taken the previous one and read the
DSP's answer for the last command list (20 ms at most); the output buffer's
latency absorbs the delay. Desktop and Vita3K: 199-200 frames mixed a second,
none repeated. The perf log has a "sound:" line. With the game's sound on time,
the intro video in Vita3K plays at its full rate, and on the desktop the level
runs at 60 fps where it held 30 before: the 30 was the game waiting for sound.
R3V_AI_REPEAT=1 restores the old behaviour.

**Frame pacing** (R3V_FPS_LIMIT, default 30): after a new frame is shown, the
next refresh waits until 1/limit s has passed (not while the video player is
loaded); and when the game is idle with a frame ready (the GX thread has copied
one to the XFB, or has drawn since the last flip and has nothing left to do) and
the limit allows, the next refresh comes at once instead of on the 60 Hz grid,
so a frame a little slower than 33 ms is not held to 50 ms. The game's logic
follows the clock (an artificially slowed run, R3V_GAME_SLOW, was further along
at the same frame number), so irregular refreshes do not change its speed. The
perf line counts refreshes brought forward. 0 = the old timing.

**Widescreen** (R3V_WIDESCREEN, default 1): the game's own 16:9 mode with the
published corrections for GRHP41 ("16:9 Aspect Ratio Fix", RibShark, Dolphin
wiki): three scale factors at 805D9F70, 805DADB8, 805DAE98 set to 1, applied at
every refresh, and the game's 16:9 flag (805D873C, set by its options menu) on,
which takes the path the fix's branch patch forces. Checked against the expected
values first. The output is 16:9, the films 4:3 (while vid_dll is linked).

**Globox area**: not reached in testing (the area is inside a map, not at its
start). Tools for it:
- R3V_MAP_SWAP=a:b swaps two equal-length names in the disc's file table, e.g.
  intro_10:intro_15 starts the first level in its second map.
- Frame dumps: a touch on the Vita's rear touchpad (or R3V_DUMP_FRAME=n) writes
  the next frame's GX commands, the GX registers and main memory to frameN.gxd;
  R3V_GXREPLAY=file draws it again on the desktop (verified: the replay matches
  the live frame), R3V_DUMP_COPIES=1 also writes every EFB copy and the EFB it
  came from.
- Each kind of EFB copy to a texture is logged once (size, format, intensity
  bit, EFB pixel format; depth copies are flagged as unsupported).
Copies of raw channels (R8, G8, B8, A8, RG8, GB8, and R4/RA4/RA8 without the
intensity bit) now take that channel instead of the intensity.

- Checked: frames 0-600 identical to the reference with widescreen and pacing
  off; 4000-5000 frames into the first level with the defaults (30 fps there,
  sound 199-200 frames a second); Vita3K to the intro video (menus 30 fps, film
  4:3 at its full rate).

## Round nine (2026-12-08, after the round-eight device log and a frame dump)

**Globox area, found with the frame dump**: the replay of the dump from the device
drew the same broken picture on the desktop, so it was not vitaGL. The draw log
of the replay: the area renders its reflection (the scene mirrored) into the EFB,
copies it twice at half size (blur), draws the result over the whole screen as a
background, then resets the depth buffer by drawing a full-screen quad with
colour writes off and a Z texture (BP 0xF5 = replace, 24-bit) whose texels give
the depth, before drawing the scene. Z textures were not implemented: the quad
wrote its own depth, almost "near", and nothing drawn after it passed the depth
test, so only the background (the reflection) was visible. Z textures with
"replace" and a uniform texture (this case) now set that constant depth through
the depth range; the replay shows the scene. Varying Z textures and "add" are
logged as unsupported.

**Interrupt re-enable**: enabling interrupts (MSR EE 0 -> 1) always asked for a
hardware tick at the next back-edge. The video player's wait for a free buffer
disables and restores interrupts on every pass, so it ran a tick (clock read, GX
events, VI, sound) per pass; elsewhere 41 checks per frame in the level. Now only
when an interrupt is pending or something fell due while interrupts were off:
28 checks per frame, 1 point less of game thread time on the desktop.
R3V_KICK_ALWAYS=1 restores the old behaviour.

**Device diagnostics**:
- "game loops": every check at a loop back-edge (about once per millisecond)
  records the address it came from (no cost in the generated code); the perf log
  lists the top ones as offsets from gk_irq, and tools/hot_report.py names the
  recompiled functions from the build's r3vita.velf. Samples land on the first
  loop reached after the timer fired, so straight-line code is counted at the
  loop that follows it.
- "disc": reads, KB/s and the share of time the game thread was blocked reading.
- The clocks in effect at start (444/222/222, crossbar now 166 MHz).

**Video**: the films are HVQM4 (.h4m), decoded by the game's own code into a
640x448 RGBA8 texture per frame. On the desktop the decoder and the conversion
take about 0.8 ms a frame; the game thread is otherwise busy in the player's wait
loop (f_817F1FAC, 55% of the samples). The device decoded 5 frames a second where
Vita3K decodes 30: the device log's "game loops" lines during a film will show
where the time goes before anything is replaced.

## Round ten (2026-12-08, after the round-nine device log)

**Rear touchpad**: the frame dump on a rear touch is gone (a touch by accident
froze the game while it wrote the dump). R3V_DUMP_FRAME and the desktop replay
stay for debugging.

**Films**: the colour conversion of every film frame (planar YUV 4:2:0 to a
640x448 RGBA8 texture in 4x4 tiles, through the module's lookup tables) is now
host code, runtime/src/gc/hle_vid.c, hooked at 0x817F0818. Its output is the
same byte for byte (R3V_VIDCHECK=1 runs both and compares: 20 film frames, 0
bytes different); recompiled it took about 40 ARM instructions per pixel, and
in the round-nine device log the conversion and the decoder were each about a
seventh of the game thread's samples during a film. On the desktop the host
version takes 0.44 ms a frame against 0.98 ms; the gap is wider on the Vita.
The film decoder's functions (0x801EDB00-0x801F1820) only ever touch main RAM:
R3V_MMIO_CENSUS=file (desktop) lists every recompiled function that takes the
slow memory path (hardware registers, locked cache), and through boot, the
film, the menus and the first level only 86 functions do, all in the SDK's
hardware libraries. A new recompiler option, `[recomp] unchecked = [[lo, hi]]`,
gives the functions in a range the stack's accessors (mask, no hardware test).
The decoder's code is 23-69% smaller; the 393 film frames of the intro decode
to the same pictures as with the old code (R3V_VIDHASH=1 logs a hash per film
frame). Both speed-ups are in config/GRHP41.toml under [speedups], and
prepare_game.py copies them into game.toml only when main.dol and vid_dll.rel
are exactly the ones they were made for. The films run at 15 frames a second
on the desktop; the perf log now has a "film" line (frames converted per
second, conversion time).

**Register traffic at calls** (gekkorecomp): a call writes back the locals the
callee may read and reloads what it may change.
- The memory HLE hooks (memmove, fill) counted as touching every volatile
  register, and that spread to every caller of memset and memcpy: each such call
  wrote back and reloaded all of the caller's FPR locals. They now have exact
  summaries (HLE_EXACT in codegen.py).
- Registers the ABI preserves are no longer written back before a direct call
  unless the callee may change them or reads one it never saves (the rule
  indirect calls already followed): compiled code only saves and restores them.
- An indirect call is assumed to read the argument registers (r3-r10, f1-f8,
  cr1, r11, r12), not every volatile one.
Average registers written back at a call: 44 to 28; recompiled code 3.4%
smaller on the Vita. Frames 0-600 are identical to the reference. On the
desktop the difference is within the noise; the Vita's in-order core gains
more from fewer stores.

**Frame pacing**: when the game had finished a frame and copied it to the XFB,
the refresh that shows it could still wait for the next field. That refresh
now comes at once (like the catch-up refresh after a frame held by the limit).
R3V_PULL_OLD=1 restores the round-nine rule. The perf log has a "frame
timeline" line: after a flip, when the game first waited, when the GX thread
had finished, when the next flip came, and why pull-in checks said no.

**Pads**: the host pads are read once per video field and cached. The game
probes the three empty ports about once per field each (about 180 SI
transfers a second, each an interrupt), and every SI register read asked the
host again (on the Vita two system calls each time).

**Diagnostics**:
- The "game loops" sampler only takes the timer's own ticks (before, every
  check after an interrupt became pending counted too, which inflated the
  interrupt dispatcher), and reports the share of samples inside interrupt
  handlers.
- Interrupts per second by cause, and time in their handlers.
- Thread switches: average handover time and share of the time.
- Desktop: R3V_PROF samples are tagged (game thread, game thread in an
  interrupt, other threads): `tools/prof_report.py exe prof.txt 40 --tag 12
  --libsyms`. R3V_CPUBENCH=from,to logs the game thread's CPU time between two
  frames.

## Round eleven (2026-12-09, after round ten's device log)

**20 fps in 3D scenes**: the new frame timeline line showed it. After a flip
the game finished its frame at 15-28 ms and the GX thread right after, yet the
next flip came at 50 ms. This game waits for one refresh, then copies the frame
it drew and sets it as the next frame buffer, which the following refresh
shows. With the limit, a refresh that came while the game was still drawing
showed the previous frame in the middle of the next one, and the limit then
counted 1/30 s from there: the game finished, waited until 1/30 s after that
mid-frame refresh, copied, and its frame was shown one more field later. Now,
with a limit below 60 and no film playing, a refresh waits while the game is
working (up to twice the limit, timed from the last refresh) and comes as soon
as the game waits for it, no sooner than 1/limit s after the last flip, one refresh at a time (no catch-up
burst). A refresh with nothing new to show is not held by the limit (it keeps
the 60 Hz grid), which brings the two back in step after a refresh that came
in the middle of a frame. The refresh that shows a frame is then the one that
starts the next. R3V_PACE_GRACE changes the "twice".
On the desktop with the game thread slowed (R3V_GAME_LOAD=350 from frame 2900):
19 fps before, 27-30 fps now; at normal speed the level holds 30.1 fps
(24.8 before, with the GX thread mostly the limit). R3V_PACE_OLD=1 restores the
round-ten rule. R3V_FPS_LIMIT=40 gives 39.8 fps on the desktop.

**The frame limit setting**: round ten's log had no "config:" line, so no
setting from config.txt was in effect (most likely the line still started with
#). The log now says so ("no setting is turned on ... remove the #"), the
"frame pacing" line says when the limit is the default, and "NAME = value"
with spaces is accepted.

**Memory card**: the user's card had an allocation table whose first 512 bytes
were written and the rest still erased: a save stopped after four of its
sixty-four page programs. Every page program (128 bytes) and erase wrote the
whole 512 KB image to the file; on the Vita that takes long enough that the
card library's time limit ran out in the middle of a save, and the game then
reported the card as corrupted. The image is now written lazily: only the
changed range, once the card has been quiet for 0.3 s (and at exit on the
desktop). A card left half written by an interrupted save is repaired at start
when one copy of the directory or of the allocation table is good (the user's
card: restored, empty). A full save on the desktop gives a valid card.

**Films**:
- The colour conversion (round ten's host version) took 17.8 ms a frame on the
  Vita, a fifth of the game thread during films. Each frame is now split
  between the game thread and two helper threads on cores 1 and 2
  (R3V_VIDTHREADS=0: one thread). Each helper has its own "done" semaphore: a
  Vita semaphore counts to 1, so two helpers posting one semaphore lost a post
  and the game hung at the first film frame (seen in Vita3K, not on the
  desktop).
- The decoder's motion compensation (0x801EF300/39C/538/6E4, one call per 4x4
  block: copy, horizontal, vertical and two-way averages) is host code, with
  exact register summaries so the calls cost little. In the new-game film the
  routine that calls them was a quarter of the samples.
- The 394 film frames of the intro decode to the same pictures as round ten
  (R3V_VIDHASH).

## Round twelve (device log 08d07ee4)

**What the log showed**: round eleven's pacing works on the device: the next
flip comes right when the game starts waiting. Light scenes hold 30 fps. Heavy
scenes run at 15-22 fps because both threads are full: the game thread is
90-98% busy and the GX thread 80-92%. The game's hottest functions there are
0x800BA0C0 (13.6% of samples, GX state upload), 0x80136284 (7.2%), 0x800594A0
(6.3%) and 0x800BB23C (5.1%). The vertex worker on core 2 was only 27-30%
busy.

**Lag spikes**: in a scene that sits near the limit, round eleven showed each
frame as soon as it was ready. Frames then alternated between 1/30 and 1/20 s,
which looks like stutter. R3V_FPS_LIMIT=auto is now the default: 30 fps, and a
steady 20 fps while the game can't keep 30. The limit drops to 20 when half of
the last 30 frames took longer than 36 ms. It goes back to 30 when nine in ten
of the last 60 frames were ready (the game waiting for its refresh) within
30 ms. A number in R3V_FPS_LIMIT fixes the limit as before. Films ignore the
limit. Checked on the desktop with the game slowed for 150 frames
(R3V_GAME_LOAD=500, new R3V_GAME_LOAD_UNTIL): it drops to 20 and returns to 30
about 200 frames after the load ends. Output is identical with auto and with a
fixed 30.

**Vertex work**: primitives of 64 vertices and more are now shared with the
worker (128 before; pieces of 32), so it takes more of the GX thread's work in
heavy scenes.

**Films**: the decoder routine that runs motion compensation over a macroblock
(0x801EF214, 33% of the new-game film's samples in this log) is host code
(hle_vid_mc_blocks: copy, horizontal, vertical and two-way averages, four
bytes at a time). The 394 frames of the intro film still hash the same. The
intro film's remaining cost is the block decoder itself (0x801EFDAC, 28%, plus
0x801F07D8, 0x801F0C08, 0x801F13E4), still recompiled code. A test with the
game thread slowed during a film shows the player decodes every frame in order
and never skips: the film glitches on the Vita come from frames arriving late,
not from damaged pictures.

**Punches hitting at the sides**: not changed. The game moves things in bigger
steps per frame at 20 fps than at 30, so a fast swing can pass a target between
two frames. A steady frame rate should make it more consistent.

**Other changes**:
- The front-touch tap that cycled the debug views is gone (the views stay in
  config.txt as R3V_GL_VIEW).
- While the memory card image has unwritten changes (a save, or a card
  format), the PS button and the quick menu are locked
  (sceShellUtilLock), so the system menu can't interrupt a save.
- LiveArea: the title is "Rayman 3 Vita". R3V_LIVEAREA_DIR (cmake) or `--art`
  (scripts/build_game.sh) takes the user's own pictures; without it the
  project's own pictures are used. `livearea/` is in .gitignore.
- scripts/build_game.sh: `--vita-only`, `--art DIR`, `--title NAME`; the VPK is
  copied to the work folder. It made this round's VPK from the disc image.

Regression: frames 0-600 of the scripted run match round eleven (both with
R3V_WIDESCREEN=0, as the round-eleven reference was made).

## Round thirteen (device log 9f02eb51)

**What the log showed** (fixed limit of 30 in config.txt, so the round-twelve
auto limit was off): menus and light scenes hold 30 fps. The intro film still
converts 6-12 frames a second. In the heaviest level scenes both threads are
full:
- The game thread is 85-98% busy. Its top loops are 0x800BA0C0 (11.4%,
  __GXSetSUTexRegs), 0x80136284 (11.2%, the engine's script interpreter loop)
  and 0x800594A0 (5.3%).
- The GX thread is 80-95% busy, and 60-80% of that is vertex work (30,000 to
  50,000 vertices a frame). The vertex worker is 45-63% busy.
- "Presenting" is about 1%, so the GPU finishes every frame with time to spare.
  A lower rendering resolution would therefore not raise the frame rate.

**GPU transform**: the desktop renders the first 600 frames of the scripted
run identically with R3V_GL_XF=1 and with the CPU transform. On the device,
the last test (round three) drew nothing. The shader self-tests added since
pass on the device: uniform arrays, precision and full-precision compilation.
The Vita probe still checks the first eight 3D batches against the CPU
transform and falls back to the CPU if none match. So R3V_GL_XF=1 is safe to
try again, and it is the change that could free most of the GX thread.

**Release builds**: build_vpk_windows.bat (drag the disc image onto it) runs
build_vpk_linux.sh (first written as scripts/wsl_build.sh) in WSL. That script installs the build tools, then
VitaSDK and the vitaGL packages with vdpm, then runs build_game.sh
--vita-only and puts Rayman3Vita.vpk next to the disc image. Not yet run on
Windows. The script's path handling (spaces, the pictures folder) was checked
here with a stub build. .gitattributes keeps LF in the .sh and .py files and
CRLF in the .bat. The Python tools accept 3.10 with tomli.

### Round thirteen, second part (device log 8c5e6724, R3V_GL_XF=1)

The probe still switched to the CPU transform, so that log ran on the CPU
transform. Its stage counts narrow the fault down. The batch had 96,096 pixels
with the CPU transform. With the real shader on the GPU it had 0. Each stage
below changes the real shader in one way:

| Stage | Change | Pixels |
|---|---|---|
| z=0 | z forced to 0, w left as computed | 88,316 |
| divided | x, y and z divided by w in the shader, w = 1 | 88,316 |
| constant rows | matrix rows as constants | 0 |
| baked constants | projection and viewport baked in as constants | 0 |

So x and y are right. The triangles only disappear when the computed z and w
reach the GPU together. Uniform indexing and the projection uniforms are not
the cause. The CPU path sends the same kind of homogeneous (z, w) and draws
correctly, so the computed values themselves must differ on the hardware. One
explanation that fits: w comes out negative there, and the hardware rejects
z < 0 before the division. Dividing in the shader turns those values into a
positive w and a positive z. That is still a guess.

The probe therefore now also tries candidate fixes of the position output:
- the whole position negated (the same point with the opposite sign of w);
- z clamped to [-|w|, |w|];
- z rebuilt as (z / w) * w;
- w made positive (diagnostic only).

It compares the pixels each one covers with the "divided" stage, which puts
everything at the same screen positions. It keeps the first fix that matches
within 5%. The remaining probe batches then check the draw variants with that
fix. The log names the fix, or says that none matched.

Checked on the desktop with R3V_XF_SIMBREAK=1, which negates the position the
way the hardware fault is suspected to:
- The probe picks "negated position".
- All 8 probe batches match.
- R3V_XF_CHECK finds 0 differences in 20,000 batches.

The probe's outcome is saved in ux0:data/r3vita/xf_probe.txt, keyed to the
build, so later starts skip the few slow seconds it costs. Delete the file to
probe again. R3V_XF_FIX=1|2|3 forces a fix.

**Defaults changed at the user's request**:
- R3V_GL_XF=1 (the probe falls back to the CPU transform when nothing
  matches).
- R3V_FPS_LIMIT=30 fixed. The auto 30/20 mode stays available as
  R3V_FPS_LIMIT=auto.

**Punches to the side**: on the desktop without any limit
(R3V_FPS_LIMIT=0), the game shows 33-42 frames a second in level 1. It
waits for the GPU, not for a fixed 1/30 s, so its own target is 60 fps. At
30 fps or less every game step is twice as long or more. A fist that homes
in on a target at the side by turning a fixed amount per step then turns
too little and misses. Not changed yet; the game code for that is not
found yet.

**Release**: build_vpk_linux.sh (repository root; it replaces
scripts/wsl_build.sh) and build_vpk_windows.bat work on their own. Without
a copy of the repository next to them, they clone it into ~/rayman-3-vita
(in WSL on Windows) and update it on later runs. Checked here with a fake
disc image: the clone works, then prepare_game.py stops with "not a
GameCube disc image".

**First Windows build (user report)**: the build reached the runtime and
failed with "implicit declaration of vglSetFramebufferStoreLoadMode". The
vitaGL that vdpm installs is older than the one this port is developed with.
Before that point everything worked: WSL, the VitaSDK install through vdpm,
prepare_game.py and the recompiler.

The builder now builds vitaShaRK (df24065) and vitaGL (a226645) from source,
at the commits used here. vitaGL gets the same options: NO_SPLASHSCREEN=1
HAVE_SHADER_CACHE=1 NO_DEBUG=1. The options were recovered by matching object
sizes, and the rebuilt library is identical in size to the one in use here,
object by object. A marker file in the SDK records each build. Only
SceShaccCgExt, libmathneon and taihen still come from vdpm. Checked here: the
fetch by commit and both builds, which ran in 24 s.

**Second Windows build**: vitaShaRK, vitaGL and the link all worked. The build
then stopped in tools/check_vita_elf.py, the check after the link that catches
absolute long-branch veneers, because pyelftools was not installed in WSL. The
builder now installs python3-pyelftools, and the check script names the package
when it is missing. Apart from tomli on Python 3.10, pyelftools is the only
Python module outside the standard library that the build uses.

## Round fourteen: unchecked memory accesses for the game's own code

Every guest load and store in generated code first tests whether the address
is in main RAM. If not, it calls out of line for hardware registers, the
write-gather pipe or locked cache. That costs a compare and a branch per
access. It also costs registers: the compiler keeps values alive around a call
that almost never happens. Until now only the film decoder used the unchecked
accessors (SMR/SMW: a mask, a byte swap, the access).

- **Census of everything.** A GK_CENSUS_ALL desktop build makes every slow
  path, the pipe included, report its call site (R3V_MMIO_CENSUS=file). One
  run went through boot, the films, the menus and level 1 (4,200 frames, pad
  script). 179 functions took the slow path, all in the SDK's hardware
  libraries and the film module.
- **tools/unchecked_scan.py** maps the census to functions through the
  binary's symbols. It keeps checked every function seen there, every function
  that builds a hardware address (lis 0xCC00-0xCDFF or 0xE000-0xE0FF; 301 do,
  including the engine's own immediate-mode vertex writers), and the SDK
  hardware library areas as a whole (0x800A0000-0x800C8000,
  0x80150000-0x80181000, 0x801F3600-0x801F4000). Inside those areas, register
  pointers come from memory, where no scan can see them. The other 7,030 of
  8,296 functions get the unchecked accessors: 14 ranges in
  config/GRHP41.toml [speedups].
- **Check.** A GK_VERIFY_S build makes the unchecked accessors themselves
  report any address outside main RAM. A full session with that build found
  0 such accesses.
- **Same pictures.** Frames 0-800 (boot, logos, menus) are identical to the
  old code. Later frames differ between any two runs, old code included,
  because the film's length in frames depends on timing and the pad script's
  presses shift with it.
- **Size and speed (desktop).** The generated code's text went from 38.3 MB to
  31.9 MB (-17%). The game thread's load in level 1 went from about 9-11% to
  7-10% of a frame. On the Vita, with smaller caches, it should help at least
  as much. Not measured there yet.
- **Memory backing.** The unchecked accessors mask to 25 bits, so the desktop
  now backs 32 MB of guest RAM. The Vita keeps 24 MB of contiguous memory
  (25 MB is what is free). It relies on the game staying inside its 24 MB, as
  on the hardware.

**GPU transform on the device (log 2cd099bc)**: the probe matched the CPU
picture with the "z clamped to w" fix and the "client arrays" variant, so the
GPU transform now draws right on the hardware. The fix suggests the computed z
comes out slightly beyond ±w there, and the hardware then drops the whole
triangle. It is slower, though. In the heavy scenes of level 1:

| | GX thread | GL calls | Frames per second |
|---|---|---|---|
| CPU transform (earlier logs) | 80-95% busy | 5-9% | 15-20 |
| GPU transform | 95% busy | 18-29% | 10-13 |

With the GPU transform the vertex worker sits at 0%. Its batches end at every
matrix load (190-390 draws a frame), each draw copies its client arrays, and
the vertex preparation runs on the GX thread alone. R3V_GL_XF=0 is the default
again. The Vita log's first line now names the source commit (R3V_VERSION,
read by CMake at configure time), since an incremental build can keep an older
build date.

## Round fifteen: the self-translating VPK

A release VPK can't hold the generated C (it is the game's code), and the Vita has no
C compiler. So the release build (`cmake -DR3V_XLATE=ON`) carries a translator
instead. It turns `main.dol` and `vid_dll.rel` from the player's disc into ARM
machine code at boot.

- `xlate/analyze.c` is a C port of `tools/gekkorecomp/analyze.py`, quirks included.
  On GRHP41 it finds the same 8396 functions (start, end, reachable instructions,
  chunks) and the same 152 jump tables as the Python version (`xlate/test/analyze_test.c`).
- `xlate/rel.c` ports `binfile.py`'s DOL loading and REL linking. `xl_boot.c` places the
  modules the way `prepare_game.py` does: below the BI2 copy, packed downwards.
- `xlate/xlate.c` translates one function at a time into A32 code and keeps the
  generated C's conventions: `void f(CPU *c)`, with guest registers in the struct at
  calls. Register use: r11 holds the CPU, r10 the guest RAM base, and r4-r9 hold six
  guest GPRs per function, chosen by use count.
  - Loads and stores pick checked or unchecked access exactly as the generated C does:
    the unchecked ranges, plus r1/r2/r13 D-form accesses.
  - Floating point follows the Vita build's `GK_FAST_FP` semantics: VFP double
    operations, `vcvt` round trips for single precision, and two roundings for
    multiply-add.
  - Paired singles use the same operations per lane. Quantized loads and stores take the
    float GQR types inline and call the runtime for the others.
  - Calls to translated functions are `bl`s, patched once every function has its place.
    Hooks go through small thunks; the `@orig` ones pass the translated original.
  - `OSSaveContext` call sites call `gk_savepoint` and `setjmp` directly from the
    translated frame.
- Checks:
  - `xlate/test` runs every function, translated and as generated C compiled for ARM,
    under qemu-arm from random states. Every guest call goes to a logging stub, and the
    interrupt check ends loops at a random count.
  - All 8263 contiguous functions match (registers, FPRs, memory, hardware writes, pipe
    data, call log), apart from NaN signs and payloads, which C leaves unspecified. The
    chunked ones are in the analysis-driven run.
  - End to end: the self-translating runtime, cross-built for ARM Linux (software
    renderer), runs under qemu-arm. With the level-1 pad script, frames 0-800 (dumped
    every 50) are identical to a desktop build of the generated C (`GK_FAST_FP`, no
    fused multiply-add).
- Boot cost under qemu: analysis 0.8 s and translation 0.3 s, giving 12 MB of ARM code.
  No cache is needed.
- Calls: `xlate/summary.c` ports the GPR part of codegen.py's clobber sets. On GRHP41 it
  matches the Python dump on all 8396 functions (`xlate/test/clob_test.c`). After a call,
  only the volatile cached registers and the callee's clobbers are reloaded, as the
  generated C does. Frames 0-800 still match under qemu.
- Not yet: speed. The translated code keeps FPRs in the struct, writes every compare
  result to its CR byte, and caches only six GPRs. GCC's -O2 build of the generated C
  is faster. Next: FPRs in VFP registers, compare-and-branch fusion, more GPRs.

## Round sixteen: faster translated code (device log 1f706359)

The self-translating VPK booted (16 MB reserved for the code) but ran level 1 at 8-11
fps, against 17-25 for the PC-built VPK: the game thread was 98% busy. Measured under
qemu with a profile of the first level (frames 3100-3500, `XL_PROFILE`), joined with
the static cost of each translated instruction (`xlate/test/static_cost.c`,
`tools/xl_profile.py`): 5.6 ARM instructions ran per guest instruction. Now 4.3:

- Slow paths (hardware access, interrupt checks, non-float GQR types) moved after
  each function's epilogue, so the common path falls through.
- Dead compare stores: a CR liveness pass skips the CR byte of a compare whose only
  reader is the branch right after it (that branch tests the ARM flags). Calls leave
  cr0, cr1 and cr5-cr7 undefined and returns hand back cr2-cr4, as the ABI says.
- Call summaries: `xlate/summary.c` now ports all of codegen.py's U / W / UC sets
  (GPRs and both FPR lanes). It matches the Python dump on 8396 functions, apart from
  two where it is more careful (`xlate/test/summ_test.c`). A call stores only what the
  callee may read and reloads only what it may change.
- A fast entry: each function has a C entry that sets r10/r11 and calls the fast entry,
  which pushes only the cache registers it uses. Translated code calls fast entries.
- FPR lanes in d8-d15 (kept across calls); a function without direct calls also uses
  d16-d31.
- Loads go straight into the cached register, stores straight from it; halfword loads
  are `ldrh` + `rev16`/`revsh`; stack `lmw`/`stmw` compute the address once.
- Single-precision results set ps1 = ps0 lazily: the write waits for the next reader,
  call, branch or label, and most are overwritten before.
- `dcbi` translates to nothing (the runtime's `gk_dcbi` does nothing).
- `xl_insn_gprs` no longer counts displacement bits of FP D-form loads as rB, nor
  `sync` and the cache hints as reads.

Checks: the harness (stubs now follow the call summaries, volatile CR fields are not
compared), and frames 0-1200 under qemu identical to the GCC-compiled generated C.
(The older reference frames from frame 550 on came from an older runtime.)

Also: the GPU rings fall back to 16 + 4 or 8 + 2 MB when 32 + 8 do not fit next to the
translated code, and the loop sampler names guest functions (`fXXXXXXXX`) in the log.

## Round seventeen: the level crash (device log cc521c98, core dump)

The crash was a data abort in translated code. To find the spot, `xlate/test/xl_locate.c`
lays the code out as the device does, and the dump's saved code page matched it at one
offset: guest 800496D0 in 80049664, a byte-clearing loop. A compare's result was tested
through the ARM flags after a `divwu`, which calls a C helper. `clobbers_flags()` read
`blx` / `bx` as plain data-processing instructions without the S bit, so it kept the
flags as valid across the call. The branch then went the wrong way, and the loop ran
with a garbage count past the end of guest RAM. The harness had flagged 80049664 and
8006AB38 as failing, and I wrongly took them for state-dependent noise. Both pass now.

More speed (qemu level-1 profile, 4.34 -> 4.24 ARM instructions per guest instruction):
- `mr` loads straight into the destination; multiply-adds write the destination.
- An access with no displacement uses the cached base register directly.
- The prologue loads only the cached registers whose entry value can be read
  (`entry_liveness`: reads, the callees' UC, and anything that stores every register).

Boot time had gone from 4.8 to 8.9 s on the device. Faster again:
- The decoder's opcode tables use direct maps.
- The analysis sorts with a radix sort instead of `qsort`.
- The lane masks convert with bit tricks.
- The register counts loop over set bits only.

On x86 the boot work went from 3.4 to 2.5 billion instructions.
Checks: summaries and analysis still match Python, the harness passes everything but
two NaN-payload cases, and frames 0-1200 match the GCC build.

## Round eighteen: where the device time goes (device log d4c68261)

In a level the translated build ran at 10-17 fps; the GCC build of the generated C had
run the same kind of scene at about 20-22 fps (log ca670548). Under qemu the two builds
spend the same game-thread CPU time in level 1 (27.8 s and 29.3 s for frames
3100-3450), and the translator's code is smaller (9.9 MB of ARM code against 12.9 MB of
Thumb-2). So on the Vita the translated code runs slower per instruction. It runs from
a VM block (`sceKernelAllocMemBlockForVM`), and the GCC code ran from the eboot's text.
The game also runs about 1.6 MB of code every frame, spread over 3 MB of the 9.9 MB.

Changes:
- Code layout: `[layout] hot` in the game config (`tools/xl_hotlist.py`, from headless
  profiles of the boot, the menus and level 1; addresses only) lists 3907 functions,
  the most entered first. The translator places them first and together; the 300
  hottest fit in 415 KB. `XL_NOLAYOUT=1` turns it off. `xl_locate` takes the list
  (`XT_HOTFILE`) to lay the code out as the device does.
- Start-up timings in the log (`platform/vita/membench.c`, `R3V_MEMBENCH=0` turns them
  off): the memory block types (cacheability) of the eboot text, heap, stack, VM block
  and guest RAM; the same chain of code run from the eboot and from the VM block at
  footprints of 16 KB to 8 MB; and pointer-chasing data loads from the heap, the VM
  block and guest RAM.
- kubridge: when the kernel plugin is loaded (Android ports use it), an ordinary RX
  block is reserved too, the same timings run in it, and the code goes where the 2 MB
  footprint runs faster (`R3V_CODEMEM=vm` or `kubridge` forces one). The other block is
  freed before vitaGL starts. Weak imports: the VPK runs without the plugin.
- The interrupt flag is the word below guest RAM, alone in its cache line. The check
  at loop back-edges is one load relative to r10 (3 instructions instead of 5), and no
  other thread's data shares the line (it shared one with the DSP's mailbox state).
- Cache maintenance loops (`dcbf`/`dcbi`/`dcbst`/`dcbt`/`icbi` + `addi` + `bdnz`,
  DCFlushRange and friends) are finished at the `bdnz` in one step: about 5% of all
  guest instructions in level 1 ran in two of them.
- `bl` leaves LR alone when the callee only saves and restores it (call summary `lr`,
  `summary.c`: an `mflr` whose value reaches only stores into the stack frame, through
  the function's branches); `bl` to a translated function skips `mov r0, r11`.
- Switch tables with 4 or more targets: one indexed load from an offset table in the
  code instead of a chain of compares.
- `add`/`subf` and the common `rlwinm` forms (`slwi`, `srwi`, `extrwi`, `rotlwi`, masks)
  write the destination in one instruction; `stwu` with a cached base updates it in
  place.
- Register choice weighs uses by loop nesting.

Static model, level 1: 2.77 -> 2.55 billion ARM instructions for 400 frames (the model
still counts the collapsed loops round by round and the switch tables' data words, so
the real drop is larger, about 12%). The harness passes all but the NaN-payload case
and the cache loops (they now finish without reaching the interrupt checks the harness
counts); frames 0-1200 match the GCC build except two frames of the intro film, whose
picture depends on real time.

The headless runner uses real time, so frames that depend on timing can differ between
runs. The reference frames of round seventeen no longer reproduce with the same old
binary; new reference: `fr_g9`.

## Round nineteen: the code memory is not the problem (device log fc9131ff)

The start-up timings answered round eighteen's question. The VM block, a kubridge RX
block and the eboot's text all have the same block type (0c20d050, normal cached
memory) and run the same chain of code at the same speed at every footprint (16 KB:
35 ns per 32-byte block, 128-512 KB: 73-78 ns, 2 MB: 98 ns, 8 MB: 122 ns). Data loads
from the heap, the VM block and guest RAM cost the same too: about 9 ns from L1, 57 ns
from L2 (which holds 512 KB but not 2 MB), 160-270 ns beyond. The timings are now off by
default (`R3V_MEMBENCH=1`), and kubridge is used only with `R3V_CODEMEM=kubridge`.

The level ran at 9-17 fps (heavier scenes than last time: up to 72K vertices a frame).

Under qemu the game thread spent 68% of level 1 in one loop: a busy wait for the GPU's
draw-sync token at the end of each frame (`GXSetDrawSync` then reading the token until
it comes back). The GX thread is slow under qemu, so the qemu CPU-time comparison of
round eighteen measured mostly that wait, not the code. On the Vita the loop sampler
never shows that loop, so there the game thread really is computing.

Changes:
- Write-gather pipe stores are appended inline in the translated code (as the generated
  C does): the store's slow path tests for 0xCC008000 and writes to `gk_gp` (now one
  struct: write position and limit) without calling a C helper, and without saving
  d16-d31 around the call. Level 1 under qemu sends about 30K pipe stores a frame.
  `XL_NOPIPE=1` turns it off.
- A device time profile: every translated function stores its number at guest RAM base
  - 40 on entry and after each call it makes, and the 1 kHz timer samples it
  (`perf:   time profile` in the log, top functions by share of time, idle share).
  About 3% slower; `R3V_PROFILE=0` turns it off.

Under qemu (game thread CPU time, level 1 frames 3100-3450, GX on its own thread): 29.3 s
(round seventeen's code) -> 25.8 s. With the GX work on the game thread
(`R3V_GX_THREAD=0`, frames 3100-3400): GCC build 26.5 s, translator 24.8 s.

## Round twenty: measuring the Vita instead of the model (device log 0e77e40a)

The time profile came back flat. In level 1 (45-60K vertices a frame, 13 fps, game
thread 92% busy) the most used function took 5% of the time and the top 14 together
about 25%; under the qemu instruction model the top 14 take 38%. The floating-point
functions at the top of the model (vertex and matrix work) cost the Vita relatively
less than their instruction counts; the time goes to the many functions below them.
The interrupt-check loop sampler had put a GX state function at 11-15%; the time
profile has it under 0.8% (the sampler only sees loop back-edges).

The device logs over the last rounds, level 1 at 45-60K vertices:

| build | fps | game thread |
|---|---|---|
| PC-built VPK (GCC, December 13) | 22.2 | 94% |
| translator, round 17 (3652276) | 13.2 | 93% |
| translator, round 18 (7f9c680) | 14.3 | 93% |
| translator, round 19 (d0f6f3d) | 13.1 | 92% |

Rounds 17-19 cut the translated code's instructions by roughly a fifth under the model,
and the Vita did not get faster. The intro film's decoder runs at the same speed in
both builds (about 20 ms a frame); in the level the translated build needs about 72 ms
a frame against 45 ms. So instruction counts, which is what the qemu model measures, are
not what limits the Vita, and the per-frame code footprint does not explain it either:
translated level 1 touches about 800 KB of code lines a frame, and an estimate of the
GCC build's (from its line tables, joined with the same profile) is no smaller.

This build measures instead of guessing:
- The game thread's Cortex-A9 performance counters, through the system's ScePerf
  library (`perf:   cpu counters N`): cycles, instructions, I- and D-cache misses,
  TLB misses, mispredicted branches, the stall counts, pipeline use and coherent
  linefills from other cores, six events at a time, a new group every 5 seconds.
  `R3V_PMU=0` turns them off; the log says so if the library is not available.
- Each thread's real run time, preemptions and moves between cores from the kernel
  (`perf:   threads`). The game's busy share in the log counts time the game thread
  was ready but not running.
- The time profile is now opt-in (`R3V_PROFILE=1`) and charges the runtime's own work
  on the game thread to categories (interrupt checks, pipe flushes, hardware
  registers, indirect call lookups) instead of the translated function that called.

Changes that should only help:
- The game's main thread ran unpinned (its default CPU mask), while every other guest
  thread is on core 0. It is now pinned to core 0, away from the GX thread (core 1) and
  the sound and vertex threads (core 2); `R3V_PIN_GAME=0` restores the old behaviour.
- The 1 kHz timer thread had no CPU mask either; it is now on core 1, so its wake-ups
  do not preempt the game thread.
- No profile marks in the translated code by default (2 instructions after every
  call).

## Round twenty-one: the game code file (device log f74ed175)

What the measurements of round twenty said:
- ScePerf is not available to homebrew: `sceSysmoduleLoadModule(SCE_SYSMODULE_PERF)`
  returns 805a1000, so there are no CPU counters.
- The game's main thread was already limited to core 0 (mask 10000); pinning it
  changed nothing. The game's work runs on the first guest thread, which really ran
  88-96% of the time in the level, was preempted by no other thread and never moved
  between cores. The translated code is simply slower than the generated C compiled by
  GCC (level 1, 45-60K vertices: 14.6 fps, against 22 fps for the PC-built VPK in
  December).

So the release VPK gets the GCC-compiled code without holding any of it: the player
makes a game code file on a PC from their own disc, and the release VPK loads it at
start-up instead of translating.
- `cmake -DR3V_GEN=<gen> --target r3v_code_file` compiles the generated C (`-fno-pic`,
  no unwind tables, `-fno-common`) with `runtime/src/gc/xl_module_abi.c` (the version
  string) and merges the objects with `gcc -r -nostdlib` into one relocatable ARM ELF
  file; `tools/make_code_file.py` refuses names outside
  `runtime/src/gc/xl_imports.txt`, relocation types the loader does not apply, unwind
  tables, common symbols, and more than 15 MB of code.
- `runtime/src/gc/xl_module.c` (self-translating build): reads the sections it needs,
  places the code in the executable memory block and the data on the heap, links
  undefined names through the table generated from `xl_imports.txt`
  (`tools/xl_imports.py`; calls go through 8-byte Thumb veneers `ldr.w pc, [pc]` after
  the code), applies ABS32, REL32, Thumb and ARM call/jump/MOVW/MOVT relocations, then
  takes `gk_func_table`, the image and REL tables from the file. The version string is
  the first 16 hex digits of the SHA-1 of `gekko.h`, plus `-ff` with fast float
  conversions. A missing, damaged or mismatched file is reported in the log and the
  game is translated as before. `R3V_CODE_FILE=0` ignores the file; `R3V_CODE_FILE=path`
  reads another one.
- Builders: `scripts/build_game.sh --code-file`, `build_vpk_linux.sh --code`,
  `build_code_windows.bat`. The build artifact now carries the Windows builder.
- CI builds a code file with VitaSDK from `tests/codefile`, a hand-written tree in the
  shape of the generated code (nothing from the game), so the Vita toolchain's side
  is checked on every push.

Level 1's generated code makes a 14.6 MB file with 12.4 MB of code, 176K relocations
and 47 runtime names. Under qemu-arm (ARM Linux cross compiler) it loads in 29 ms, and
frames 0-1050 are the same as the GCC build's except the fades at 850 and 950, which
depend on real time (they also differ between two runs of the same build).

## Round twenty-two: the code file on the Vita (device log 772369c9)

The code file loaded (13010 KB of code, 179145 relocations, 45 runtime links, 4.9 s
from the memory card) and ran. Per game frame, against the PC-built VPK of December 13
(log ca670548):

| scene | build | fps | game thread | GX thread |
|---|---|---|---|---|
| menu, ~1000 vertices | December, PC-built | 28.7 | 24 ms | 11 ms |
| | code file | 29.4 | 21 ms | 11 ms |
| level 1, 45-60K vertices | December, PC-built | 22.7 | 43 ms | 34 ms |
| | code file | 17.8 | 54 ms | 46 ms |
| | translator (f74ed175) | 14.6 | 64 ms | 44 ms |

The level rows are not the same scenes: this session drew 27% more primitives and 21%
more draw calls a frame (326 against 256, 185 against 153), and both threads' costs
grew with them. Rows of similar size (about 55K vertices, 290 primitives, 160 draw
calls) give 17.7 fps against 20.5. All three cores are busy: the game thread really ran
95% of the time, the GX thread 80-93%, and core 2 (sound and vertex worker) about 60%.

The translator's time profile was flat, so there are no few functions to replace that
would make the game much faster; and the code compiled by GCC has no profile at all.
The generator now writes profile marks (`GK_PM(n)`: the function's index in
`gk_func_table`, stored at guest RAM base - 40 at each entry and after each call that
returns; two instructions) and `gk_gen_marks` in the table; with them, a code file or a
personal build turns the time profile on (`gc_prof_enable`), and names come from
`gk_func_table`. The loop samples name the code file's functions (`xl_module.c` keeps
its `f_XXXXXXXX` symbols by address). Marks change only the generated code, not
`gekko.h`, so files made before keep loading, without a profile.

## Round twenty-three: 60 copies a frame (device log ded33a7a)

This session went past the area of the earlier logs, into one where the game makes
about 60 copies of 16x16 parts of the picture to textures every frame (none in any
earlier log, none in level 1 under qemu). There it ran at 7-9 fps: the GX thread was
busy 95% (110 ms per frame) with only 37-54K vertices, its GL calls 16% of that, and
the game thread spent 55-63% of its time in `[hardware registers]`, which is the PE
token read: the game waits for draw-sync tokens, and the wait sleeps while the GX
thread is busy. So the game was waiting for the GX thread, and the GX thread for the
copies.

On the Vita's GPU a copy of the EFB is three scenes: the EFB's scene ends (its colour
and depth go out to memory), a scene draws the copy, and a new EFB scene reads colour
and depth back in. And vitaGL gives the framebuffers' render targets one scene per
frame, so each new scene on a target waited for the GPU to finish the one before: the
GX thread and the GPU took turns. Two changes:

- **Copies made later** (`R3V_DEFER_COPIES`, default 1). A copy of at most 128x128
  that does not clear the EFB is remembered; the waiting copies are all made together
  before a draw that uses one of them as a texture, before a draw that could draw over
  the area they copy (its viewport and scissor rectangle), before a copy from an area
  that overlaps one of theirs, before any other copy or clear, and before the copy to
  the XFB (which ends the EFB's scene anyway). That gives the same pictures as copies
  made at once. `R3V_DEFER_COPIES=2` also lets them wait past draws over their area:
  faster when the game draws between copies, but a copy can then contain what was
  drawn after it. `0` makes every copy at once, as before. The log says how the copies
  were grouped: `small copies made later: N per frame, in G groups (...)`.
- **Scenes per frame** (`R3V_RT_SCENES`, default 8, vitaGL's maximum; 1 is vitaGL's
  default): `vglSetupRenderTargetScenesNum(1, n)` before `vglInitExtended`.

`tests/gxcopies` checks the first: a made-up GX stream (`make_stream.py`, nothing from
the game) with a copy drawn with afterwards, the same corner of the EFB drawn and
copied three times, and a copy nothing uses, replayed by the desktop GL build with
each setting (`run.py build/r3vita_headless`). 0 and 1 give the same frames; 2 gives
the corner's first copy the last colour drawn there, as expected. In that stream every
draw covers the whole screen, so with 1 every copy is made on its own; how the game's
copies group will show in the next log.

**Performance mods: what the level data allows.** Desktop analysis builds now have
`R3V_RAM_DUMP=frame[+count]:file` (main RAM after a frame), `R3V_DRAW_LOG=frame:file`
(one line per draw: primitive, vertex format, count, position array, texture) and
`R3V_PROJ_LOG=1` (near and far of each perspective projection).

- Level of detail: OpenSpace's visual sets can hold several models with switch
  distances (Raymap: count at +4, distances at +8, models at +12). A scan of level 1's
  memory under qemu found none with more than one: this game's level 1 has no lower
  detail models to switch to, so a "LOD bias" setting has nothing to act on.
- Draw distance: the perspective projection's far plane is 10000 (near 0.25); objects
  are not dropped by the far plane, so lowering it would not draw less. What the game
  draws is chosen by its own visibility (sectors and their lists of visible
  neighbours, object by object), which is where a draw-distance or culling setting
  would have to act.
- One level 1 frame (desktop run): 149 draws, 43.7K vertices from 28 position arrays.
  Two arrays in the level's static data give about 7K; the rest come from arrays in
  the heap (characters and objects, several drawn in 6 or 30 parts), the largest two
  draws being 7409 and 5514 vertices.

## Round twenty-four: the swamp (device logs 75d8dc50 and 7f11ee62)

Both settings in the swamp level (`R3V_DEFER_COPIES=1` and `=2`): 10.1-11.0 fps, the
GX thread 95% busy, 60 small copies a frame. Against round 23's 7.4-8.7 fps in the
same place, the render targets' 8 scenes per frame helped by about a third, but the
copies were still made one group at a time: 57 groups for 60 copies. The reasons the
log gave per frame:

| setting | for a draw over their area | for a draw that used one | for a copy from the same area |
|---|---|---|---|
| 1 | 23-28 | 0-4 | 30 |
| 2 | 0 | 27 | 30 |

So the game copies each area twice in a row (30 pairs a frame), with nothing drawn in
between, and draws with the copy right after. The second copy of a pair made the first
one at once (the rule for a corner of the EFB used over and over). With setting 1 that
rule is not needed: any draw that could have changed the area has already made the
waiting copies, so both copies of a pair see the same picture and now wait together.
With setting 2 the rule applies only when there were draws since the waiting copy.
That should halve the groups in the swamp.

Also:
- **The last frame was shown again in every swamp frame** (`56 frames shown again` per
  5 s): the safety limit of 48 copies without a presented frame. It exists because
  vitaGL frees memory only when a frame is presented and keeps at most 128 render
  targets to free per frame; but copies reuse a framebuffer per size, so only new
  sizes make render targets. The limit now counts those (48), plus 1024 copies of any
  kind for loading screens that copy without presenting.
- **`R3V_COPY_EVERY=n`** (default 1): a small copy that repeats the one before to the
  same place (same size, format and source area, within the last n frames) is made only
  every n-th frame, spread over the frames by address; in between, its texture keeps
  the last copy. A trade of the effect's update rate for speed.
- The log line now says how many copies were left out and how long copies took on the
  GX thread (`copies took X ms per frame`).
- **The fourth core.** It belongs to the system: an application's threads can't run
  there, so PSVshell shows it at the system's 10-15%. The CapUnlocker and
  CoreUnlocker80000H kernel plugins (GrapheneCt) open it to applications. The runtime
  now tries to make a thread on it (`CPU_MASK_CORE3`, 0x80000) and logs `fourth core:
  open` or `closed`; when open, a second vertex worker runs there. `R3V_CORE3=0`
  leaves it alone.

`tests/gxcopies` gained the game's pattern (one area copied twice in a row, both drawn
with) and a run with `R3V_COPY_EVERY=2`: with setting 1 the 14 copies of the two
frames are made in 12 groups and the frames are the same as with copies made at once;
with every 2, 7 of them are left out on the second frame and its picture is the same
(the copied areas don't change in that stream).

## Round twenty-five: the swamp at 15 fps, and the fourth core (logs 3c2bd235, be3cbfc9)

In the swamp, with round 24's build:

| setting | groups per frame | copies took | fps |
|---|---|---|---|
| default (every copy made) | 27 (was 57) | 33-38 ms per frame | 10.5-12.1 |
| `R3V_COPY_EVERY=2` | 17, 27 copies left out | 5-6.5 ms per frame | 13.9-15.6 |

With every other repeated copy left out, the GX thread's GL calls went from 15% to
33-41%: part of the wait moved from the copies into the draws, which is what a GPU
that is behind looks like (the GX thread's real run time is 65-71% of the time while
it counts as 93% busy). The player found `R3V_COPY_EVERY=2` better overall, so it is
the default now (`R3V_COPY_EVERY=1` makes every copy).

**The fourth core.** With CapUnlocker installed the runtime said `fourth core: open`
and made the second vertex worker with core 3's mask, but the thread report showed it
running on core 2 (`core3 helper ran 3-12% (core 2)`), and PSVshell kept core 4 at the
system's 14-17%. The cause was in the worker itself: on start, every worker pinned
itself to core 2 whenever the GX thread was on, which undid the mask it was made with.
Each worker now pins itself to the core it was made for (`host_thread_pin(3)` uses the
system core's mask, `SCE_KERNEL_CPU_MASK_SYSTEM`). CapUnlocker only makes the
kernel accept that mask (it patches the thread manager's "illegal affinity" check), so
the test at start now has its thread pin itself there and report the core it runs on;
the core is used only if that is 3.

The user's own save with every level open is kept outside the repository, for
reproducing the swamp on the desktop later.

## Round twenty-six: freezes, saves, and getting ready for a release (log e779a549)

With round 25's build the fourth core worked (both vertex workers 40-76% busy) and the
game thread was the bottleneck in levels (94-98% busy, 15-29 fps). The log showed where
the short freezes came from: rows with `game thread blocked reading 8.4%` (nine disc
reads, about 420 ms in all) and sound skips at the same time, and at start-up `memory
card A: a directory or allocation table copy was half written ... restored`, a save cut
short.

**Disc reads off the game thread.** A DI read command used to read the file on the game
thread and raise the interrupt at once. Now it goes to an I/O thread (core 3 when open,
else core 2): the drive stays busy, the game goes on (it polls the DI registers or
waits for the interrupt, as on the GameCube), and the game thread finishes the command
and raises the interrupt when the read is done. A command that comes while a read is
running waits for it. `R3V_DISC_ASYNC=0` brings the old way back. The log now says how
long the game thread waited for the drive (`disc: ... game thread waited for the disc
N%`) and the longest read.

**Memory card writes off the game thread.** Card writes were flushed to
`MemoryCardA.raw` on the game thread. Now the changed range is copied and written by
the same I/O thread; a new flush waits for the one before. The PS button is blocked
from the first change of a save until the card has been quiet for 2 seconds and
everything is written, so a save can't be cut by the Vita's own menu or by closing the
game from it. Reads and writes of a file that fail (the Vita going to sleep closes
them) open the file again and try once more. The user's uploaded card checks out
(header, both directory and allocation table copies, one save of 8 blocks): the
message at start-up was the runtime repairing a copy from an earlier cut save, which
is what it is for.

**Hitch report.** Each perf block now has `hitches: longest frame X ms, N frames over 50
ms, N over 100 ms; N shader programs made (X ms)` and the longest memory card write, so
the next log says which of disc, card and shader compiles the remaining stutters are.

**Widescreen follows the game.** `R3V_WIDESCREEN=game` (the default) follows the game's
own 16:9 option (the flag at 0x805D873C): choosing 16:9 in the game's menu switches the
port's picture and the widescreen scale fix together; 4:3 restores the game's scale
factors. `1` and `0` still force it. A config.txt from before this version is
rewritten (saved as `config_old.txt`), keeping every value but this one.

**Release preparation.**
- `config.txt` is a clean, versioned file (`# Rayman 3 Vita settings, version 2`) with
  the player settings explained. A config without the version line is rewritten from
  the template; values the player set are carried over, other active settings go
  under `# Other settings`.
- `R3V_LOG=0` by default: no `log.txt` unless asked for. The last 96 lines are kept in
  memory, so turning it on or a fatal error still gets the start of the log.
- The disc image is found by content: every `.iso`/`.gcm` in `ux0:data/r3vita/` is
  checked for the game ID `GRHP41`. Other versions, NKit, compressed formats and short
  files are listed with the reason.
- Start-up screens: no disc image (an error), no `libshacccg.suprx` (an error that can
  be skipped), no CapUnlocker (the same), no `r3v_code.bin` and a refused `r3v_code.bin`
  (warnings; the game is then translated at start-up).
- README: a step-by-step install guide.

**Indirect calls.** Each indirect call site in the generated code now keeps its last
two targets (`gk_call` in `gekko.h`), so a site that calls the same function again
skips the lookup. In level 1 on the desktop about 27% of indirect calls are found there
(1,500 of 5,500 a frame); the rest go through the lookup as before. This changes
`gekko.h`, so code files from round 25 are refused (with the new warning): make
`r3v_code.bin` again.

`R3V_REG_STATS=1` adds the most used hardware registers to the perf report. In level 1
on the desktop it is the DSP mailboxes (sound, about 60%), the interrupt cause and mask
registers and the pad status registers, a few hundred accesses a frame, which their
handlers serve without waiting. The 3% of game-thread time the Vita's profile puts in
`[hardware registers]` is more than those handlers should cost, so the next device log
with `R3V_REG_STATS=1` should show what it is.

## The code file builder as one file

`r3v_code.bin` used to need WSL on Windows, which stopped people (issues 1 and 3). The
builder is now one Python file, `Rayman3Vita_code_builder.py`: `build_code.py` with the
tools it needs inside (`tools/pack_code_builder.py`). Double-clicked, it asks for the
disc image (it used to look in its own folder first), checks it (the same reasons as the start-up
screen: other version, compressed, NKit), downloads the Arm GNU Toolchain once (SHA-256
checked against the values in the script), and compiles. After a failure it leaves
`Rayman3Vita_builder_log.txt`.

Arm's Windows package has no top folder in its zip, unlike the Linux and macOS ones; the
first Python builder expected one and could not have worked on Windows. The workflow
`code-builder.yml` now runs the whole build on Windows, Linux and macOS with a made-up disc
(`tests/codebuilder`), from a folder with spaces and accents in its name. The three
systems make the same file, byte for byte.

`build_code_windows.bat` is gone.

**The Microsoft Store's Python.** On a player's PC the downloaded compiler stopped with
`cannot execute 'cc1': CreateProcess: No such file or directory`. What that Python writes in
AppData goes to a private folder (`AppData\Local\Packages\...\LocalCache`), and the programs
it starts don't see it: Python found gcc, gcc didn't find the rest of itself. The builder's
folder is now `Rayman3Vita_builder` in the user folder, after a check that another program
sees a file written there; a package already downloaded to the old place is kept, and the rest
of the old folder is deleted. The workflow has a job with the Store's Python 3.13, which gave
the same error before and passes now.

## Shadows, brightness and the film decoder

**Everything was too dark, and characters had no shadow** (issues 2 and 3; one bug).
The game counts shadows in the EFB's alpha (`dst_alpha_const` in `gx_gl.inc` has the
details): alpha starts at 127, the front faces of the shadow volumes add 4, the back
faces subtract 4, a full-screen quad does `alpha = alpha AND 128`, and another darkens
the picture by that alpha. Two features were missing. The constant alpha
(`GXSetDstAlpha`, BP 0x42) was ignored, and the AND was drawn as a plain write, so alpha
was 128 everywhere: every pixel lost half its brightness, in and out of the shadows alike.
Both renderers now do both. OpenGL ES has no logic operations, so the GL renderer makes
the AND from blending: subtract 124, double six times, halve. Only the first pass covers
the screen, the others the box around the shadows; without shadows it is one cheap
pass, and the darkening is skipped.

Found by running the same places in Dolphin with a log of every draw added to it: the
registers and vertex data were the same as ours, so the difference had to be in
what the renderer did with them. `tests/gxshadow` draws the whole sequence with
made-up data and checks both renderers. `R3V_GXREPLAY_N=n` replays a frame dump n times,
because a frame depends on the alpha the one before left.

`R3V_DRAW_LOG=frame:file` also writes the lighting, blending, TEV and fog registers of
each draw, and `R3V_COLOR_LOG=1` the average colours. Light attenuation and signed diffuse
light are implemented too; the scenes looked at only use factors that make them 1.

**Films.** The decoder of the HVQM4 films ran as recompiled code: 80-95 ms a picture
on the Vita, where a film needs 67 (15 pictures a second). `hle_vid.c` now has the
picture decoder itself: `hle_vid_pb_pic` (0x801F13E4, predicted pictures) and
`hle_vid_i_plane` (0x801EF098, a plane of a picture coded on its own). The Huffman trees
become lookup tables, blocks are done with NEON, and the three planes of a predicted
picture are decoded at the same time, the two colour planes on the helper threads. A
picture can refer to itself, and then the colour blocks' patterns come from brightness that is
half made: the brightness side keeps a copy of those samples at the right moment.
- Checked with `R3V_VIDCHECK=1` (both decoders on the same input): pixels, block table and
  stream positions are the same for the whole intro film, on the desktop and with the NEON
  code under qemu; 593 film frames hash the same as with the old build.
- ARM instructions per predicted picture, counted under qemu: 10.2 million before, now 2.8
  million on the game thread and 1.0 million on the helpers.
- The film line of the perf report has the decoding time per picture.

**Older code files get new hooks.** A code file made before one of these hooks existed
calls the recompiled function. `xl_module.c` now points those calls at the host version
(functions hooked with their original at hand), so `r3v_code.bin` need not be made again.

## A crash right after the first film: setjmp and d8-d15

A code file made by the Python builder stopped the game on a Vita after the first film:
`unresolved call to 01000000 (lr=80192490)`. 0x01000000 is the word at guest address 8: a
virtual call through an object pointer that had become garbage. The function (0x8019240C) had
just loaded a file, so its thread had slept and been resumed.

The guest threads (`threads.c`) resume with `longjmp`. The Vita's C library (newlib) saves only the
core registers in `setjmp`, but the ARM calling convention has d8-d15 kept across calls as
well. After an interrupt or a thread switch they held what the abandoned functions had left. Old
compilers put only floating-point values there; from GCC 12 on, -O2 also keeps pairs of integers
in them, here the function's `this` pointer. The builder's compiler is GCC 14.2; earlier
code files that worked came from GCC 10. The emulated tests never failed because glibc's `setjmp` does
save d8-d15.

With a `setjmp` like newlib's in the emulated build, the same code file stops at the same
place, and about a third of the 12000 switches before that would have lost one of these
registers. The runtime now has its own pair, `r3v_setjmp` and `r3v_longjmp`
(`runtime/include/r3v_setjmp.h`), and gives the first to the code file under the name `setjmp`,
so existing files work without being made again. `tests/setjmp/run.sh` checks every register.
Floating-point values of the game could be lost the same way with any compiler, so small
oddities in movement may have had this cause too.

`R3V_DISC_DELAY=ms` makes disc reads slow in the tests, as the Vita's memory card is.

## Running the Vita build without a Vita (Vita3K)

The release VPK runs in the Vita3K emulator on a PC, with a software Vulkan driver too: the
real program, VitaSDK's C library, vitaGL and the shader compiler (each user's own
`libshacccg.suprx` in `ur0:data/`), the translated code and the code file. It showed in minutes
what desktop builds had hidden. Its timing says nothing about a Vita. What helps:

- `R3V_CORE3=0` in `config.txt` (the fourth core and its plugin don't exist there).
- `R3V_PAD_SCRIPT=@ux0:data/r3vita/pad.txt`: buttons from a file, as in the headless build.
- `R3V_GXREPLAY=ux0:data/r3vita/frame.gxd`: draws one frame dump over and over
  (`R3V_DUMP_FRAME=n` makes one), to compare the same frame with the desktop.
- `R3V_VCHECK=1` with it: every vertex of the fast path against the reference.
- `R3V_GOTO=frame:Level[,frame:Level]` (every build): asks the engine for another level.

Three differences between the desktop and the Vita came out of it:

- **No shadows on the Vita.** vitaGL's `glClear` ignores `glColorMask`, so the clear of the
  colour after each frame also wiped the alpha the game counts shadows with. The counter
  is now in the stencil buffer (`shadow_op` in `gx_gl.inc`): the shadow volumes run without a pixel
  shader, and the 8 passes over the screen that stood for the AND are gone. They had covered the whole
  picture, not only the shadows, and took the GPU's time: the game waited 11% of the time for it
  on average, up to 59%, against 0% before them.
- **Second layers with holes or missing** (the label of the detergent cans). A surface drawn twice needs
  the same depth to the last bit both times. Lights with attenuation had been sent to the reference vertex
  code, whose positions differ in the last bits. The fast path does them now, and every vertex path computes
  positions with the same operations.
- **Films at two thirds of their speed, and broken sound.** The decoder was no longer what held them
  back. The player shows every picture for two fields and waits for each to be drawn; the first of the
  two took 30 ms (convert to 4x4 tiles, untile, copy to a texture). The conversion now writes into the GL texture
  itself, from its own thread (`film_convert`, `gx_film_buffer`), and pictures are decoded on
  the fourth core while the player's other threads run. The colour tables of the module are roundings of
  simple products, checked against them at the start. 1494 pictures of the first film are the same as before.

The log's own writes to the memory card froze the game for 150 to 200 ms every five seconds with
`R3V_LOG=1`; they come from a thread now.

