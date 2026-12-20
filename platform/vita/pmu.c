/* CPU performance counters of the game thread (Cortex-A9 PMU, through the
 * system's ScePerf library). Every 5 seconds the game thread reads six
 * counters, logs them ("perf:   cpu counters") and moves to the next group of
 * events, so a minute of play shows where the processor loses its cycles:
 * instruction cache misses, data cache misses, TLB misses, mispredicted
 * branches, stalls. Off with R3V_PMU=0; if the library is not available the
 * log says so once and nothing else happens. */
#include "../host.h"
#include <psp2/kernel/threadmgr.h>
#include <psp2/sysmodule.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#ifdef R3V_PERF
#include <psp2/perf.h>

#define NGROUP 6
static const uint8_t s_ev[NGROUP][6] = {
    { 0x11, 0x68, 0x01, 0x03, 0x10, 0x02 },
    { 0x11, 0x60, 0x61, 0x62, 0x67, 0x66 },
    { 0x11, 0x05, 0x04, 0x12, 0x0D, 0x81 },
    { 0x11, 0x82, 0x83, 0x84, 0x85, 0x65 },
    { 0x11, 0x70, 0x71, 0x72, 0x73, 0x0F },
    { 0x11, 0x50, 0x51, 0x86, 0x93, 0x6E },
};
static const char *s_name[NGROUP][6] = {
    { "cycles", "instructions", "icache misses", "dcache misses", "branch mispredicts", "itlb misses" },
    { "cycles", "icache stall", "dcache stall", "main tlb stall", "issue empty", "issue no dispatch" },
    { "cycles", "dtlb misses", "dcache accesses", "predictable branches", "immediate branches", "write stall" },
    { "cycles", "inst main tlb stall", "data main tlb stall", "inst utlb stall", "data utlb stall", "data evictions" },
    { "cycles", "main pipe", "second pipe", "load/store pipe", "fpu renames", "unaligned" },
    { "cycles", "linefills from other cores' misses", "linefills from other cores", "dmb stall", "interrupts", "predicted returns" },
};
static int s_state = -1;           /* -1 not started, 0 off, 1 counting */
static SceUID s_tid;
static int s_group;
static uint64_t s_t0;

static int start_group(void) {
    int e = scePerfArmPmonReset(SCE_PERF_ARM_PMON_THREAD_ID_SELF);
    for (int k = 0; k < 6 && e >= 0; k++) e = scePerfArmPmonSelectEvent(SCE_PERF_ARM_PMON_THREAD_ID_SELF, (SceUInt32)k, s_ev[s_group][k]);
    for (int k = 0; k < 6 && e >= 0; k++) e = scePerfArmPmonSetCounterValue(SCE_PERF_ARM_PMON_THREAD_ID_SELF, (SceUInt32)k, 0);
    if (e >= 0) e = scePerfArmPmonStart(SCE_PERF_ARM_PMON_THREAD_ID_SELF);
    return e;
}

void host_pmu_tick(uint64_t now) {
    if (s_state == 0) return;
    if (s_state < 0) {
        if (now < 20000000) return;                       /* after the boot */
        const char *v = getenv("R3V_PMU");
        if (v && atoi(v) == 0) { s_state = 0; return; }
        int e = sceSysmoduleLoadModule(SCE_SYSMODULE_PERF);
        if (e < 0) { host_log("cpu counters: not available (perf module %08x)", (unsigned)e); s_state = 0; return; }
        s_tid = sceKernelGetThreadId();
        e = start_group();
        if (e < 0) { host_log("cpu counters: not available (%08x)", (unsigned)e); s_state = 0; return; }
        host_log("cpu counters: on (game thread, a new group of events every 5 s)");
        s_t0 = now; s_state = 1;
        return;
    }
    if (sceKernelGetThreadId() != s_tid || now - s_t0 < 5000000) return;
    scePerfArmPmonStop(SCE_PERF_ARM_PMON_THREAD_ID_SELF);
    SceUInt32 v[6] = { 0 };
    for (int k = 0; k < 6; k++) scePerfArmPmonGetCounterValue(SCE_PERF_ARM_PMON_THREAD_ID_SELF, (SceUInt32)k, &v[k]);
    char line[400];
    int o = snprintf(line, sizeof line, "perf:   cpu counters %d (%.1f s):", s_group, (double)(now - s_t0) / 1e6);
    for (int k = 0; k < 6; k++) o += snprintf(line + o, sizeof line - (size_t)o, "%s %s %.2fM", k ? ";" : "", s_name[s_group][k], (double)v[k] / 1e6);
    host_log("%s", line);
    s_group = (s_group + 1) % NGROUP;
    if (start_group() < 0) { host_log("cpu counters: stopped"); s_state = 0; }
    s_t0 = now;
}
#else
void host_pmu_tick(uint64_t now) {
    static int said;
    if (!said && now > 20000000) { said = 1; host_log("cpu counters: not in this build (no ScePerf stubs)"); }
}
#endif
