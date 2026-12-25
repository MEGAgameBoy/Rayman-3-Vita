/* POSIX pieces shared by the desktop (SDL) and headless hosts. */
#define _GNU_SOURCE
#include "host.h"
#include <pthread.h>
#include <semaphore.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/* R3V_TIME_SCALE=k slows the guest's clock down k times (headless runs under
 * an emulator such as qemu, so that the game sees the same amount of work per
 * frame as on a fast machine and scripted input lands at the same moments) */
static double s_time_scale = -1;
static double time_scale(void) {
    if (s_time_scale < 0) { const char *e = getenv("R3V_TIME_SCALE"); s_time_scale = e && atof(e) > 0 ? atof(e) : 1.0; }
    return s_time_scale;
}
uint64_t host_time_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    uint64_t t = (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)ts.tv_nsec / 1000u;
    return time_scale() == 1.0 ? t : (uint64_t)((double)t / s_time_scale);
}

void host_sleep_us(uint32_t us) { usleep(us); }

void host_log(const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    fprintf(stderr, "[r3vita] ");
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
}

void host_fatal(const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    fprintf(stderr, "[r3vita] FATAL: ");
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
    exit(1);
}

struct host_file { FILE *f; };

host_file *host_fopen(const char *path, int write) {
    FILE *f = fopen(path, write ? "r+b" : "rb");
    if (!f && write) f = fopen(path, "w+b");
    if (!f) return NULL;
    host_file *h = malloc(sizeof *h);
    h->f = f;
    return h;
}
int64_t host_fsize(host_file *h) { fseeko(h->f, 0, SEEK_END); return ftello(h->f); }
int64_t host_fread(host_file *h, uint64_t off, void *buf, uint32_t len) {
    if (fseeko(h->f, (off_t)off, SEEK_SET)) return -1;
    return (int64_t)fread(buf, 1, len, h->f);
}
int64_t host_fwrite(host_file *h, uint64_t off, const void *buf, uint32_t len) {
    if (fseeko(h->f, (off_t)off, SEEK_SET)) return -1;
    return (int64_t)fwrite(buf, 1, len, h->f);
}
void host_fclose(host_file *h) { fclose(h->f); free(h); }

struct host_thread { pthread_t t; void (*fn)(void *); void *arg; };
struct host_sema { sem_t s; };

static void *thread_tramp(void *p) {
    host_thread *t = p;
    t->fn(t->arg);
    return NULL;
}

host_thread *host_thread_create(void (*fn)(void *), void *arg, uint32_t stack_size) {
    host_thread *t = calloc(1, sizeof *t);
    t->fn = fn; t->arg = arg;
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setstacksize(&at, stack_size < 1024 * 1024 ? 1024 * 1024 : stack_size);
    if (pthread_create(&t->t, &at, thread_tramp, t)) host_fatal("pthread_create failed");
    pthread_attr_destroy(&at);
    return t;
}

host_sema *host_sema_create(int initial) {
    host_sema *s = malloc(sizeof *s);
    sem_init(&s->s, 0, (unsigned)initial);
    return s;
}
void host_sema_wait(host_sema *s) { while (sem_wait(&s->s)) {} }
void host_sema_post(host_sema *s) { sem_post(&s->s); }

typedef struct { void (*fn)(void *); void *arg; uint32_t period; } timer_args;
static void *timer_thread(void *p) {
    timer_args *a = p;
    for (;;) { usleep((useconds_t)(a->period * time_scale())); a->fn(a->arg); }
    return NULL;
}
void host_timer_start(void (*fn)(void *), void *arg, uint32_t period_us) {
    timer_args *a = malloc(sizeof *a);
    a->fn = fn; a->arg = arg; a->period = period_us;
    pthread_t t;
    pthread_create(&t, NULL, timer_thread, a);
    pthread_detach(t);
}

void host_idle_wait(void) { struct timespec ts = { 0, 100000 }; nanosleep(&ts, NULL); }

void host_thread_pin(int core) { (void)core; }

host_thread *host_helper_create(void (*fn)(void *), void *arg, uint32_t stack_size, int core) {
    (void)core;
    return host_thread_create(fn, arg, stack_size);
}

int host_core3_open(void) { return 0; }
int host_log_on(void) { return 1; }
void host_warning_screen(const char *const *lines) { for (int i = 0; lines[i]; i++) if (*lines[i]) host_log("%s", lines[i]); }
host_thread *host_helper_create_hi(void (*fn)(void *), void *arg, uint32_t stack_size, int core) {
    return host_helper_create(fn, arg, stack_size, core);
}

void *host_alloc_guest_ram(uint32_t size) { return calloc(1, size); }

/* Executable memory for the translator (ARM hosts: a Linux ARM build under
 * qemu-arm runs the self-translating runtime for tests) */
#include <sys/mman.h>
void *host_exec_alloc(size_t size) {
    void *p = mmap(NULL, size ? size : 1, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    return p == MAP_FAILED ? NULL : p;
}
void host_exec_copy(void *dst, const void *src, size_t size) {
    memcpy(dst, src, size);
    __builtin___clear_cache((char *)dst, (char *)dst + size);
}

void host_membench(void) { }
void host_pmu_tick(uint64_t now_us) { (void)now_us; }
void host_game_thread_setup(void) { }
void host_sched_report(void) { }
