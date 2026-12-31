/* setjmp and longjmp for the guest threads (runtime/src/gc/threads.c).
 *
 * The C library of the Vita (newlib) saves the core registers only. The ARM calling
 * convention also has functions keep d8-d15, and a longjmp out of an interrupt or a
 * thread switch leaves whatever the abandoned functions had put there, so a caller
 * further up went on with a wrong value. Newer compilers (GCC 12 and later) keep pairs
 * of integers in them, pointers included: the game then called through garbage right
 * after a disc read. These save both.
 *
 * Include after <setjmp.h>. The game code file refers to setjmp by name; the loader
 * gives it r3v_setjmp (xl_imports.txt). */
#ifndef R3V_SETJMP_H
#define R3V_SETJMP_H
#include <stdint.h>
#if defined(__arm__)
typedef uint64_t r3v_jmp_buf[14];           /* r4-r11, sp, lr, d8-d15 (newlib's jmp_buf is too small) */
int r3v_setjmp(void *) __attribute__((returns_twice));
void r3v_longjmp(void *, int) __attribute__((noreturn));
#undef setjmp
#undef longjmp
#define setjmp(b) r3v_setjmp(b)
#define longjmp(b, v) r3v_longjmp((b), (v))
#else
typedef jmp_buf r3v_jmp_buf;
#endif
#endif
