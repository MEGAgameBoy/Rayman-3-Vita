/* r3v_setjmp / r3v_longjmp (runtime/src/gc/threads.c) keep every register a caller
 * may count on: r4-r11, sp, and d8-d15, which newlib's setjmp forgets.
 *
 *   arm-linux-gnueabihf-gcc -static -O2 -mthumb -march=armv7-a -mfpu=neon -Iruntime/include \
 *       tests/setjmp/test_setjmp.c -o /tmp/test_setjmp && qemu-arm /tmp/test_setjmp */
#include <setjmp.h>
#include <stdio.h>
#include <string.h>
#include "r3v_setjmp.h"

/* the two functions, straight from the runtime's source (see the #include in run.sh) */
#include JUMP_SOURCE

static r3v_jmp_buf jb;

/* what an abandoned function leaves behind */
__attribute__((naked, noinline)) static void trash_and_jump(void *b, int v) {
    __asm__("vmov.i32 q4, #0xff\n\tvmov.i32 q5, #0xff\n\tvmov.i32 q6, #0xff\n\tvmov.i32 q7, #0xff\n\t"
            "mov.w r4, #-1\n\tmov r5, r4\n\tmov r6, r4\n\tmov r7, r4\n\tmov r8, r4\n\tmov r9, r4\n\tmov r10, r4\n\tmov r11, r4\n\t"
            "sub sp, #64\n\tb r3v_longjmp");
}
__attribute__((noinline)) static int jump(int v) {
    int r = r3v_setjmp(jb);
    if (!r) trash_and_jump(jb, v);
    return r;
}

/* fills d8-d15 and r4-r11, calls fn(v), stores them: returns fn's result */
__attribute__((naked, noinline)) static int around(int v, int (*fn)(int), const void *in, void *out) {
    __asm__("push {r4-r11, lr}\n\tsub sp, #4\n\tvpush {d8-d15}\n\tpush {r2, r3}\n\t"
            "vldmia r2!, {d8-d15}\n\tmov ip, r1\n\tldmia r2, {r4-r11}\n\tblx ip\n\t"
            "pop {r2, r3}\n\tvstmia r3!, {d8-d15}\n\tstmia r3, {r4-r11}\n\t"
            "vpop {d8-d15}\n\tadd sp, #4\n\tpop {r4-r11, pc}");
}

int main(void) {
    unsigned in[24], out[24];
    int bad = 0;
    for (int i = 0; i < 24; i++) in[i] = 0x1234567u * (unsigned)(i + 3);
    static const int v[4] = { 1, 7, 0, -5 }, want[4] = { 1, 7, 1, -5 };        /* longjmp(b, 0) returns 1 */
    for (int k = 0; k < 4; k++) {
        memset(out, 0, sizeof out);
        int r = around(v[k], jump, in, out);
        if (r != want[k]) { printf("FAIL: longjmp %d returned %d\n", v[k], r); bad++; }
        for (int i = 0; i < 24; i++) if (in[i] != out[i]) { printf("FAIL: %s%d: %08x, want %08x\n", i < 16 ? "s" : "r", i < 16 ? 16 + i : i - 12, out[i], in[i]); bad++; }
    }
    puts(bad ? "FAILED" : "ok");
    return bad != 0;
}
