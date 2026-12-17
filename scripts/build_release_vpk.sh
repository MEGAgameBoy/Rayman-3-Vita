#!/bin/bash
# The release VPK: the self-translating build (cmake -DR3V_XLATE=ON). It holds
# no game code and no game data: at first start it translates main.dol from
# the player's own disc image (ux0:data/r3vita/disc.iso) to ARM code. Needs no
# disc to build; VitaSDK and the libraries come from scripts/vita_deps.sh.
#   usage: bash scripts/build_release_vpk.sh [build folder]
# Writes <build folder>/Rayman3Vita.vpk (default folder: build-release).
set -e
ROOT=$(cd "$(dirname "$0")/.." && pwd)
OUT=$(mkdir -p "${1:-$ROOT/build-release}" && cd "${1:-$ROOT/build-release}" && pwd)
export VITASDK=${VITASDK:-$HOME/vitasdk}
export PATH="$VITASDK/bin:$PATH"
bash "$ROOT/scripts/vita_deps.sh"
cmake -S "$ROOT" -B "$OUT" -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE="$VITASDK/share/vita.toolchain.cmake" \
  -DR3V_XLATE=ON -DR3V_GAME=GRHP41
cmake --build "$OUT"
cp "$OUT/r3vita.vpk" "$OUT/Rayman3Vita.vpk"
echo
echo "Done: $OUT/Rayman3Vita.vpk (no game code inside: it can be shared)"
