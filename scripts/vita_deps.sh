#!/bin/bash
# VitaSDK and the libraries the Vita build needs, at the versions this port is
# tested with. Installs VitaSDK into $VITASDK (default ~/vitasdk) the first
# time, then builds vitaShaRK and vitaGL from source once each (marker files
# in the SDK record what is installed). Used by build_vpk_linux.sh and by the
# release build (scripts/build_release_vpk.sh, .github/workflows).
set -e
export VITASDK=${VITASDK:-$HOME/vitasdk}
export PATH="$VITASDK/bin:$PATH"
export VDPM_NONINTERACTIVE=1          # no "Proceed with installation?" (CI has no terminal)
VDPM="$HOME/.r3vita-vdpm"
if [ ! -x "$VITASDK/bin/arm-vita-eabi-gcc" ]; then
  echo "== installing VitaSDK into $VITASDK (once)"
  rm -rf "$VDPM"
  git clone --depth 1 https://github.com/vitasdk/vdpm "$VDPM"
  (cd "$VDPM" && ./bootstrap-vitasdk.sh)
fi
if [ ! -f "$VITASDK/arm-vita-eabi/lib/libmathneon.a" ] || [ ! -f "$VITASDK/arm-vita-eabi/lib/libSceShaccCgExt.a" ]; then
  echo "== installing the libraries vitaGL needs (once)"
  [ -d "$VDPM" ] || git clone --depth 1 https://github.com/vitasdk/vdpm "$VDPM"
  (cd "$VDPM" && ./vdpm SceShaccCgExt libmathneon taihen)
fi
# kubridge's stubs (optional: with the plugin loaded on the Vita, the
# translated code can run from an ordinary RX block); the build goes on
# without them
if [ ! -f "$VITASDK/arm-vita-eabi/lib/libkubridge_stub_weak.a" ]; then
  echo "== installing kubridge's stubs (once)"
  [ -d "$VDPM" ] || git clone --depth 1 https://github.com/vitasdk/vdpm "$VDPM"
  (cd "$VDPM" && ./vdpm kubridge) || echo "kubridge stubs not installed: building without them"
fi
# vitaShaRK and vitaGL are built from source, at the versions and with the
# options this port is tested with (the packaged vitaGL can be older)
build_lib() {   # name, repository, commit, make options
  local name=$1 url=$2 sha=$3; shift 3
  local mark="$VITASDK/arm-vita-eabi/lib/.r3vita-$name-$sha"
  [ -f "$mark" ] && return 0
  echo "== building $name ${sha:0:7} (once)"
  local d="$HOME/.r3vita-src/$name"
  rm -rf "$d"; mkdir -p "$d"
  git -C "$d" init -q
  git -C "$d" fetch -q --depth 1 "$url" "$sha"
  git -C "$d" checkout -q FETCH_HEAD
  make -C "$d" -j"$(nproc)" "$@"
  make -C "$d" "$@" install
  touch "$mark"
}
build_lib vitaShaRK https://github.com/Rinnegatamante/vitaShaRK df24065e65098b2d1ac533760109ad4367573f28
build_lib vitaGL https://github.com/Rinnegatamante/vitaGL a226645aa83088ec6824b3e2c695c9bdf5b51217 \
  NO_SPLASHSCREEN=1 HAVE_SHADER_CACHE=1 NO_DEBUG=1
