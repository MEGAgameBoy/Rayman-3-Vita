#!/bin/bash
# Rayman 3 Vita: makes your VPK from YOUR Rayman 3 GameCube disc image, on
# Ubuntu or Debian (also inside WSL, which is what build_vpk_windows.bat uses).
#   usage: bash build_vpk_linux.sh /path/to/disc.iso [LiveArea pictures folder]
#          bash build_vpk_linux.sh --code /path/to/disc.iso
# With --code it makes the game code file r3v_code.bin instead of a VPK: put it
# in ux0:data/r3vita/ next to the disc image, and the release VPK runs the game
# with this code (compiled on your PC) instead of translating it on the Vita.
# Run it from a copy of the repository, or on its own (downloaded from a
# release): then it fetches the source into ~/rayman-3-vita first and updates
# it on later runs. The first run installs the build tools and VitaSDK (about
# 300 MB), builds vitaShaRK and vitaGL, and takes 20-40 minutes in all.
# Rayman3Vita.vpk is written next to the disc image. It contains code made
# from your game: keep it to yourself.
set -e
REPO_URL=https://github.com/MEGAgameBoy/Rayman-3-Vita
CODE=0
if [ "$1" = "--code" ]; then CODE=1; shift; fi
ISO=$(readlink -f "${1:?usage: bash build_vpk_linux.sh [--code] disc.iso [pictures folder]}")
ART=${2:-}
[ -f "$ISO" ] || { echo "no disc image at $ISO" >&2; exit 1; }
export VITASDK=${VITASDK:-$HOME/vitasdk}
export PATH="$VITASDK/bin:$PATH"

missing=
for t in python3 cmake ninja git curl make bzip2 xz; do command -v $t > /dev/null || missing=1; done
python3 -c 'import sys; sys.exit(sys.version_info >= (3, 11))' 2> /dev/null && ! python3 -c 'import tomli' 2> /dev/null && missing=1
python3 -c 'import elftools' 2> /dev/null || missing=1     # tools/check_vita_elf.py, run after the link
if [ -n "$missing" ]; then
  echo "== installing the build tools (sudo asks for your Linux password)"
  sudo apt-get update
  sudo apt-get install -y python3 python3-pyelftools cmake ninja-build git curl make bzip2 xz-utils ca-certificates
  python3 -c 'import sys; sys.exit(sys.version_info >= (3, 11))' && sudo apt-get install -y python3-tomli
fi

HERE=$(cd "$(dirname "$0")" && pwd)
if [ -f "$HERE/tools/prepare_game.py" ]; then
  ROOT=$HERE
else
  ROOT="$HOME/rayman-3-vita"
  if [ -d "$ROOT/.git" ]; then
    echo "== updating the source in $ROOT"
    git -C "$ROOT" pull --ff-only
  else
    echo "== downloading the source into $ROOT"
    git clone --depth 1 "$REPO_URL" "$ROOT"
  fi
fi

bash "$ROOT/scripts/vita_deps.sh"
# the work folder stays inside Linux: compiling there is much faster than on C:
WORK="$HOME/r3vita-work"
if [ "$CODE" = 1 ]; then
  bash "$ROOT/scripts/build_game.sh" --code-file "$ISO" "$WORK"
  OUT="$(dirname "$ISO")/r3v_code.bin"
  cp "$WORK/r3v_code.bin" "$OUT"
  echo
  echo "Done: $OUT"
  echo "Copy it to ux0:data/r3vita/ on the Vita (next to disc.iso) and start the"
  echo "release VPK made from the same version of the source (log.txt says"
  echo "\"game code: ...\" when it uses the file). It is made from your game: keep it to yourself."
  exit 0
fi
if [ -n "$ART" ]; then
  bash "$ROOT/scripts/build_game.sh" --vita-only --art "$(readlink -f "$ART")" "$ISO" "$WORK"
else
  bash "$ROOT/scripts/build_game.sh" --vita-only "$ISO" "$WORK"
fi
OUT="$(dirname "$ISO")/Rayman3Vita.vpk"
cp "$WORK/r3vita.vpk" "$OUT"
echo
echo "Done: $OUT"
echo "Install it with VitaShell, and put the disc image at ux0:data/r3vita/disc.iso."
echo "The GPU renderer also needs ur0:data/libshacccg.suprx from your own Vita (README)."
echo "The VPK contains code made from your game: keep it to yourself."
