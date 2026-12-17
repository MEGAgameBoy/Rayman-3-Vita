#!/bin/sh
# Differential test of the translator against the generated C, under qemu-arm.
#   xlate/test/run_tests.sh MAIN_DOL GAME_TOML [states] [only-addr [-v]]
# Generates the reference C from the player's own main.dol (without the ABI
# call summaries, so every call spills and reloads the registers it uses),
# renames each function to ref_*, and makes every guest function a logging
# stub (harness.c), so a function is tested on its own. Work files go to
# $WORK (default /tmp/xt) and stay out of the repository. Needs
# arm-linux-gnueabihf-gcc and qemu-arm.
set -e
DOL=$1; TOML=$2; STATES=${3:-8}
if [ $# -ge 3 ]; then shift 3; else shift $#; fi
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/../.." && pwd)
WORK=${WORK:-/tmp/xt}
GEN=$WORK/gen_t
CC="arm-linux-gnueabihf-gcc -march=armv7-a -mfpu=neon -mthumb"
mkdir -p "$WORK/refobj"

if [ ! -f "$GEN/functions.txt" ] || [ "$GEN/functions.txt" -ot "$DOL" ] || [ "$GEN/functions.txt" -ot "$ROOT/tools/gekkorecomp/codegen.py" ]; then
    echo "generating the reference C"
    rm -rf "$GEN"
    (cd "$ROOT" && GK_NO_ABI_RELOAD=1 python3 -m tools.gekkorecomp.recomp "$DOL" "$GEN" --config "$TOML" --quiet)
    sed -i 's/^void f_\([0-9A-F]\{8\}\)(CPU\* restrict c) {/void ref_\1(CPU* restrict c) {/' "$GEN"/recomp_[0-9]*.c
    rm -f "$WORK"/refobj/*.o
fi

# the reference objects, built as the Vita build builds the generated code
ls "$GEN"/recomp_[0-9]*.c | while read -r src; do
    o="$WORK/refobj/$(basename "$src" .c).o"
    [ -f "$o" ] || echo "$src"
done | xargs -r -P "$(nproc)" -I{} sh -c 'echo "compiling $(basename {})"; '"$CC"' -O2 -w -fno-strict-aliasing -ffunction-sections -DGK_FAST_FP -DGK_NO_FUSED_FMA -I"'"$ROOT"'/runtime/include" -I"'"$GEN"'" -c {} -o "'"$WORK"'/refobj/$(basename {} .c).o"'

python3 - "$GEN/functions.txt" "$TOML" "$GEN/jumptables.txt" > "$WORK/tests.c" <<'EOF'
import re, sys
rows, allf = [], []
for line in open(sys.argv[1]):
    s, e, n, ch, unc, hook = line.split()
    s, e, n = int(s, 16), int(e, 16), int(n)
    allf.append(s)
    if int(hook):
        continue
    rows.append((s, e, int(unc)))
sp = []
m = re.search(r'savepoints\s*=\s*\[([^\]]*)\]', open(sys.argv[2]).read())
if m:
    sp = [int(x, 0) for x in m.group(1).replace(',', ' ').split()]
print('#include "gekko.h"')
print('void xt_stub(CPU *c, uint32_t target);')
for s in allf:
    print(f'void f_{s:08X}(CPU *c) {{ xt_stub(c, 0x{s:08X}u); }}')
for s, e, u in rows:
    print(f'void ref_{s:08X}(CPU *);')
print('typedef struct { uint32_t start, end; int unchecked; void (*ref)(CPU *); } test_fn;')
print('const test_fn xt_tests[] = {')
for s, e, u in rows:
    print(f'    {{0x{s:08X}u, 0x{e:08X}u, {u}, ref_{s:08X}}},')
print('};')
print(f'const int xt_ntests = {len(rows)};')
print('typedef struct { uint32_t addr; void (*fn)(CPU *); } stub_ent;')
print('const stub_ent xt_stubs[] = {')
for s in sorted(allf):
    print(f'    {{0x{s:08X}u, f_{s:08X}}},')
print('};')
print(f'const int xt_nstubs = {len(allf)};')
print('const uint32_t xt_savepoints[] = {' + ''.join(f'0x{a:08X}u, ' for a in sp) + '0};')
jts = []
for line in open(sys.argv[3]):
    w = [int(x, 16) for x in line.split()]
    jts.append((w[0], sorted(set(w[1:]))))
flat = [t for b, ts in jts for t in ts]
print('const uint32_t xt_jt_targets[] = {' + ', '.join(f'0x{t:08X}u' for t in flat) + (', ' if flat else '') + '0};')
print('typedef struct { uint32_t bctr, n, first; } jt_ent;')
print('const jt_ent xt_jts[] = {')
k = 0
for b, ts in jts:
    print(f'    {{0x{b:08X}u, {len(ts)}, {k}}},')
    k += len(ts)
print('    {0, 0, 0}};')
EOF

$CC -O2 -Wall -I"$ROOT/runtime/include" -I"$ROOT/xlate" -I"$HERE" \
    "$HERE/harness.c" "$ROOT/xlate/xlate.c" "$ROOT/xlate/ppc.c" "$ROOT/xlate/analyze.c" "$ROOT/xlate/rel.c" "$ROOT/xlate/summary.c" "$WORK/tests.c" "$WORK"/refobj/*.o \
    -static -Wl,--unresolved-symbols=ignore-all -lm -o "$WORK/harness"
# REL modules the config lists (linked by the harness at their bases)
XT_REL=$(python3 - "$DOL" "$TOML" <<'EOF'
import os, re, sys
dol, toml = sys.argv[1:3]
txt = open(toml).read()
out = []
for m in re.finditer(r'\[\[rel\]\]\s*file\s*=\s*"([^"]+)"\s*base\s*=\s*(\w+)\s*bss\s*=\s*(\w+)', txt):
    path = os.path.join(os.path.dirname(os.path.abspath(dol)), os.path.basename(m.group(1)))
    if os.path.exists(path):
        out.append(f'{path},{int(m.group(2), 0):X},{int(m.group(3), 0):X}')
print(';'.join(out))
EOF
)
export XT_REL
[ -n "$NORUN" ] && { echo "XT_REL=$XT_REL"; exit 0; }
exec qemu-arm "$WORK/harness" "$DOL" "$STATES" "$@"
