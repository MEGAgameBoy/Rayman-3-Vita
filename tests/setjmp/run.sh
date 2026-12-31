#!/bin/bash
# Checks the runtime's setjmp and longjmp for the guest threads (test_setjmp.c) under
# qemu. Needs gcc-arm-linux-gnueabihf and qemu-user.
set -e
cd "$(dirname "$0")/../.."
W=$(mktemp -d); trap 'rm -rf "$W"' EXIT
sed -n '/^#if defined(__arm__)$/,/^#endif$/p' runtime/src/gc/threads.c > "$W/jump.inc"
grep -q r3v_longjmp "$W/jump.inc"
${CC:-arm-linux-gnueabihf-gcc} -static -O2 -Wall -mthumb -march=armv7-a -mfpu=neon -mfloat-abi=hard -Iruntime/include \
    -DJUMP_SOURCE="\"$W/jump.inc\"" tests/setjmp/test_setjmp.c -o "$W/t"
qemu-arm "$W/t"
