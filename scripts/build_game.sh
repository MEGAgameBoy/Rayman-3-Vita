#!/bin/sh
# From YOUR disc image to a Vita VPK (and desktop builds) in one go.
#   usage: scripts/build_game.sh [options] disc.iso [workdir]
#     --vita-only     only the Vita VPK (no desktop build, no smoke test)
#     --art DIR       LiveArea pictures from DIR: icon0.png (128x128), bg.png (840x500),
#                     startup.png (280x158), optional pic0.png (960x544), 8-bit indexed PNGs.
#                     Default: the project's own pictures
#     --title NAME    LiveArea title (default "Rayman 3 Vita")
#     --code-file     instead of a VPK, the game code file r3v_code.bin for the
#                     release VPK (copy it to ux0:data/r3vita/ on the Vita)
# Produces workdir/r3vita.vpk when VITASDK is set (see README, Requirements), plus
# workdir/build/r3vita (SDL, if SDL2 is installed) and workdir/build/r3vita_headless.
# Everything in workdir is derived from your game: keep it to yourself, never share
# the VPK.
set -e
VITA_ONLY=0; ART=; TITLE=; CODE_FILE=0
while [ $# -gt 0 ]; do
  case "$1" in
    --vita-only) VITA_ONLY=1; shift ;;
    --code-file) CODE_FILE=1; VITA_ONLY=1; shift ;;
    --art) ART=${2:?--art needs a folder}; shift 2 ;;
    --title) TITLE=${2:?--title needs a name}; shift 2 ;;
    -h|--help) sed -n '2,15p' "$0"; exit 0 ;;
    -*) echo "unknown option $1" >&2; exit 2 ;;
    *) break ;;
  esac
done
ISO=${1:?usage: scripts/build_game.sh [--vita-only] [--art DIR] [--title NAME] disc.iso [workdir]}
WORK=${2:-work}
ROOT=$(cd "$(dirname "$0")/.." && pwd)
JOBS=$(nproc 2>/dev/null || echo 2)
[ -f "$ISO" ] || { echo "no disc image at $ISO" >&2; exit 1; }
if [ "$VITA_ONLY" = 1 ] && [ -z "$VITASDK" ]; then
  echo "--vita-only needs VitaSDK: set VITASDK (README, Requirements)" >&2; exit 1
fi
if [ -n "$ART" ]; then
  ART=$(cd "$ART" && pwd)
  for f in icon0 bg startup; do [ -f "$ART/$f.png" ] || { echo "$ART/$f.png is missing" >&2; exit 1; }; done
fi
mkdir -p "$WORK"
WORK=$(cd "$WORK" && pwd)

echo "== preparing (main.dol and vid_dll.rel from your disc image)"
python3 "$ROOT/tools/prepare_game.py" "$ISO" "$WORK"

echo "== recompiling"
PYTHONPATH="$ROOT/tools" python3 -m gekkorecomp.recomp "$WORK/main.dol" "$WORK/gen" --config "$WORK/game.toml"
grep -E "^(functions|jump tables|illegal|warnings)" "$WORK/gen/report.txt"

if [ "$VITA_ONLY" = 0 ]; then
  echo "== desktop build"
  cmake -S "$ROOT" -B "$WORK/build" -G Ninja -DR3V_GEN="$WORK/gen" > /dev/null
  ninja -j"$JOBS" -C "$WORK/build"
fi

if [ "$CODE_FILE" = 1 ]; then
  echo "== game code file (the generated code is large: this takes a while)"
  cmake -S "$ROOT" -B "$WORK/build-vita" -G Ninja -DCMAKE_TOOLCHAIN_FILE="$VITASDK/share/vita.toolchain.cmake" \
        -DR3V_GEN="$WORK/gen" > /dev/null
  ninja -j"$JOBS" -C "$WORK/build-vita" r3v_code_file
  cp "$WORK/build-vita/r3v_code.bin" "$WORK/r3v_code.bin"
  echo
  echo "Game code file: $WORK/r3v_code.bin (for you only: it is code made from your game)"
  exit 0
fi

if [ -n "$VITASDK" ]; then
  echo "== Vita build (the generated code is large: this takes a while)"
  set -- -DR3V_GEN="$WORK/gen" -DR3V_LIVEAREA_DIR="$ART"
  [ -n "$TITLE" ] && set -- "$@" -DR3V_TITLE="$TITLE"
  cmake -S "$ROOT" -B "$WORK/build-vita" -G Ninja -DCMAKE_TOOLCHAIN_FILE="$VITASDK/share/vita.toolchain.cmake" "$@" > /dev/null
  ninja -j"$JOBS" -C "$WORK/build-vita"
  cp "$WORK/build-vita/r3vita.vpk" "$WORK/r3vita.vpk"
  echo
  echo "VPK: $WORK/r3vita.vpk (for you only: it contains code made from your game)"
  echo "On the Vita: install it with VitaShell and copy your disc image to"
  echo "  ux0:data/r3vita/disc.iso"
  echo "The GPU renderer also needs ur0:data/libshacccg.suprx from your own console (README)."
else
  echo "(VITASDK is not set: no VPK)"
fi

[ "$VITA_ONLY" = 1 ] && exit 0
echo "== headless smoke test (300 frames, 120 s max)"
mkdir -p "$WORK/frames"
if R3V_FRAMES=300 R3V_OUT="$WORK/frames" timeout 120 "$WORK/build/r3vita_headless" "$ISO" > "$WORK/smoke.log" 2>&1; then
  echo "ok: $(grep -c presented "$WORK/smoke.log") frames, see $WORK/frames and $WORK/smoke.log"
else
  echo "stopped (rc $?) after $(grep -c presented "$WORK/smoke.log") frames; last log lines:"
  tail -5 "$WORK/smoke.log"
fi
