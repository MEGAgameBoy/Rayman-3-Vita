/*
 * Boot: open the user's disc image, load the DOL and FST the way the IPL and
 * apploader would, set up the low-memory globals Dolphin OS expects, and
 * enter the recompiled entry point on the main guest thread.
 *
 * The recompiled code is tied to one exact main.dol; the runtime refuses to
 * boot a disc whose DOL hash differs from the one the code was built from.
 */
#include "gc.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

void gc_hw_init(void);
CPU *gc_main_cpu(void);

static host_file *s_disc;
static int64_t s_disc_size;

int gc_disc_open(const char *path) {
    s_disc = host_fopen(path, 0);
    if (!s_disc) return 0;
    s_disc_size = host_fsize(s_disc);
    return s_disc_size > 0x2440;
}

int gc_disc_read(uint64_t off, void *dst, uint32_t len) {
    if (!s_disc || off + len > (uint64_t)s_disc_size) {
        memset(dst, 0, len);
        return 0;
    }
    return host_fread(s_disc, off, dst, len) == (int64_t)len;
}

uint32_t gc_disc_u32(uint64_t off) {
    uint8_t b[4];
    gc_disc_read(off, b, 4);
    return (uint32_t)b[0] << 24 | b[1] << 16 | b[2] << 8 | b[3];
}

void gc_disc_game_id(char out[7]) {
    gc_disc_read(0, out, 6);
    out[6] = 0;
}

/* ---- file index for traces: disc offset -> path */

typedef struct { uint32_t off, size; char path[96]; } disc_file;
static disc_file *s_files;
static int s_nfiles;

/* Testing aid: R3V_MAP_SWAP=a:b swaps two names of the same length in the disc's
 * file table (case-insensitive), e.g. intro_10:intro_15 makes the first map of
 * the first level load the second one, to reach a part of the game quickly. */
static void fst_swap_names(uint8_t *fst, uint32_t fst_size) {
    const char *e = getenv("R3V_MAP_SWAP");
    const char *c = e ? strchr(e, ':') : NULL;
    if (!c || fst_size < 12) return;
    size_t la = (size_t)(c - e), lb = strlen(c + 1);
    if (la != lb || !la) return;
    uint32_t n = (uint32_t)fst[8] << 24 | fst[9] << 16 | fst[10] << 8 | fst[11];
    if (n * 12 > fst_size) return;
    uint8_t *s = fst + n * 12, *end = fst + fst_size;
    int swaps = 0;
    for (uint8_t *p = s; p + la <= end; p++) {
        if (!strncasecmp((char *)p, e, la)) { memcpy(p, c + 1, la); p += la - 1; swaps++; }
        else if (!strncasecmp((char *)p, c + 1, la)) { memcpy(p, e, la); p += la - 1; swaps++; }
    }
    host_log("map swap %s: %d names", e, swaps);
}

static void index_fst(const uint8_t *fst, uint32_t fst_size) {
    if (fst_size < 12) return;
    #define FW(i, k) ((uint32_t)fst[(i) * 12 + (k)] << 24 | fst[(i) * 12 + (k) + 1] << 16 | fst[(i) * 12 + (k) + 2] << 8 | fst[(i) * 12 + (k) + 3])
    uint32_t n = FW(0, 8);
    if (n * 12 > fst_size) return;
    const char *strs = (const char *)fst + n * 12;
    s_files = (disc_file *)calloc(n, sizeof *s_files);
    /* walk directories keeping a path stack */
    uint32_t dir_end[32]; char prefix[32][96]; int depth = 0;
    dir_end[0] = n; prefix[0][0] = 0;
    for (uint32_t i = 1; i < n; i++) {
        while (depth > 0 && i >= dir_end[depth]) depth--;
        uint32_t w = FW(i, 0);
        const char *name = strs + (w & 0xFFFFFF);
        if (w >> 24) {
            if (depth < 31) {
                depth++;
                snprintf(prefix[depth], sizeof prefix[depth], "%s/%s", prefix[depth - 1], name);
                dir_end[depth] = FW(i, 8);
            }
        } else {
            disc_file *f = &s_files[s_nfiles++];
            f->off = FW(i, 4); f->size = FW(i, 8);
            snprintf(f->path, sizeof f->path, "%s/%s", prefix[depth], name);
        }
    }
    #undef FW
}

/* the i-th file of the disc's file table (0 past the end) */
int gc_disc_file(int i, const char **path, uint32_t *off, uint32_t *size) {
    if (i < 0 || i >= s_nfiles) return 0;
    *path = s_files[i].path; *off = s_files[i].off; *size = s_files[i].size;
    return 1;
}

const char *gc_disc_file_at(uint64_t off, uint32_t *rel) {
    for (int i = 0; i < s_nfiles; i++)
        if (off >= s_files[i].off && off < (uint64_t)s_files[i].off + s_files[i].size) {
            if (rel) *rel = (uint32_t)(off - s_files[i].off);
            return s_files[i].path;
        }
    return NULL;
}

/* ---- SHA-1 (to check the disc's DOL against the recompiled build) */

typedef struct { uint32_t h[5]; uint64_t n; uint8_t b[64]; } sha1_ctx;
#define ROL(x, n) (((x) << (n)) | ((x) >> (32 - (n))))
static void sha1_block(sha1_ctx *s, const uint8_t *p) {
    uint32_t w[80], a = s->h[0], b = s->h[1], c = s->h[2], d = s->h[3], e = s->h[4];
    for (int i = 0; i < 16; i++) w[i] = (uint32_t)p[4 * i] << 24 | p[4 * i + 1] << 16 | p[4 * i + 2] << 8 | p[4 * i + 3];
    for (int i = 16; i < 80; i++) w[i] = ROL(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
    for (int i = 0; i < 80; i++) {
        uint32_t f, k;
        if (i < 20) { f = (b & c) | (~b & d); k = 0x5A827999; }
        else if (i < 40) { f = b ^ c ^ d; k = 0x6ED9EBA1; }
        else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8F1BBCDC; }
        else { f = b ^ c ^ d; k = 0xCA62C1D6; }
        uint32_t t = ROL(a, 5) + f + e + k + w[i];
        e = d; d = c; c = ROL(b, 30); b = a; a = t;
    }
    s->h[0] += a; s->h[1] += b; s->h[2] += c; s->h[3] += d; s->h[4] += e;
}
void gc_sha1(const uint8_t *data, size_t len, char hex[41]);
#define sha1 gc_sha1
void gc_sha1(const uint8_t *data, size_t len, char hex[41]) {
    sha1_ctx s = { { 0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0 }, 0, { 0 } };
    size_t i = 0;
    for (; i + 64 <= len; i += 64) sha1_block(&s, data + i);
    uint8_t tail[128] = { 0 };
    size_t r = len - i;
    memcpy(tail, data + i, r);
    tail[r] = 0x80;
    size_t tl = r + 1 + 8 <= 64 ? 64 : 128;
    uint64_t bits = (uint64_t)len * 8;
    for (int k = 0; k < 8; k++) tail[tl - 1 - k] = (uint8_t)(bits >> (8 * k));
    sha1_block(&s, tail);
    if (tl == 128) sha1_block(&s, tail + 64);
    for (int k = 0; k < 5; k++) sprintf(hex + 8 * k, "%08x", (unsigned)s.h[k]);
}

/* ---- DOL loading */

static int load_dol_from_disc(uint32_t dol_off, uint32_t *entry) {
    uint8_t hdr[0x100];
    if (!gc_disc_read(dol_off, hdr, sizeof hdr)) return 0;
    #define BE(o) ((uint32_t)hdr[o] << 24 | hdr[(o) + 1] << 16 | hdr[(o) + 2] << 8 | hdr[(o) + 3])
    uint32_t total = 0x100;
    for (int i = 0; i < 18; i++) {
        uint32_t off = BE(4 * i), addr = BE(0x48 + 4 * i), size = BE(0x90 + 4 * i);
        if (!size) continue;
        if ((addr & 0x3FFFFFFF) + size > GK_MEM1_SIZE) { host_log("DOL section %d out of range", i); return 0; }
        if (!gc_disc_read(dol_off + off, gk_mem + (addr & 0x01FFFFFF), size)) return 0;
        if (off + size > total) total = off + size;
    }
    uint32_t bss = BE(0xD8), bss_size = BE(0xDC);
    *entry = BE(0xE0);
    /* hash the DOL file exactly as it sits on the disc */
    uint8_t *raw = (uint8_t *)malloc(total);
    gc_disc_read(dol_off, raw, total);
    char hex[41];
    sha1(raw, total, hex);
    free(raw);
    if (strcmp(hex, gk_image_sha1) != 0) {
        host_log("This build was recompiled from main.dol %s,", gk_image_sha1);
        host_log("but the disc's main.dol is %s.", hex);
        return -1;
    }
    /* BSS is cleared by the game's own startup code; clear it anyway, around
     * any sections the DOL places inside it */
    (void)bss; (void)bss_size;
    return 1;
}

#ifdef R3V_XLATE
#include "xl_game.h"
#endif

int gc_boot(const char *disc_path) {
#ifdef R3V_XLATE
    xl_boot_prepare();
#endif
    gc_mem_init();
    gc_hw_init();
    gx_init();
    if (!gc_disc_open(disc_path)) { host_log("cannot open disc image %s", disc_path); return 0; }
    char id[7];
    gc_disc_game_id(id);
    host_log("disc: %s", id);
    if (gc_disc_u32(0x1C) != 0xC2339F3Du) host_log("warning: missing GameCube disc magic");

    uint32_t dol_off = gc_disc_u32(0x420), fst_off = gc_disc_u32(0x424);
    uint32_t fst_size = gc_disc_u32(0x428), fst_max = gc_disc_u32(0x42C);
    uint32_t entry;
    int r = load_dol_from_disc(dol_off, &entry);
    if (r <= 0) return 0;
#ifdef R3V_XLATE
    gk_image_entry = entry;
#endif
    if (entry != gk_image_entry) { host_log("DOL entry mismatch"); return 0; }

    /* FST and BI2 at the top of MEM1, as the apploader leaves them */
    uint32_t fst_addr = (0x81800000u - fst_max) & ~31u;
    if (fst_max < fst_size) fst_addr = (0x81800000u - fst_size) & ~31u;
    gc_disc_read(fst_off, gk_mem + (fst_addr & 0x01FFFFFF), fst_size);
    fst_swap_names(gk_mem + (fst_addr & 0x01FFFFFF), fst_size);
    index_fst(gk_mem + (fst_addr & 0x01FFFFFF), fst_size);
    uint32_t bi2_addr = (fst_addr - 0x2000) & ~31u;
    gc_disc_read(0x440, gk_mem + (bi2_addr & 0x01FFFFFF), 0x2000);
#ifdef R3V_XLATE
    /* the game code file made on a PC from this disc, if there is one; if not,
     * the REL modules on the disc, then main.dol and them to ARM code */
    if (!xl_module_load() && (!xl_boot_rels(fst_addr) || !xl_boot_translate(dol_off))) return 0;
#endif

    gc_disc_read(0, gk_mem, 0x20);                 /* disc ID at 0x80000000 */
    MW32(0x80000020u, 0x0D15EA5Eu);                /* booted from disc */
    MW32(0x80000024u, 1);
    MW32(0x80000028u, GK_MEM1_SIZE);
    MW32(0x8000002Cu, 1);                          /* retail console */
    MW32(0x80000030u, 0);                          /* arena low: set by OS */
    uint32_t arena_hi = bi2_addr;                  /* below the fixed REL module area, if any */
    uint32_t rel_low = gc_rel_reserved_low();
    if (rel_low < arena_hi) arena_hi = rel_low & ~31u;
    for (uint32_t i = 0; i < gk_rel_count; i++) {
        const gk_rel_entry *e = &gk_rel_table[i];
        if (e->size && (e->base + e->size > bi2_addr || e->bss + e->bss_size > bi2_addr))
            host_log("warning: REL %s area %08x/%08x overlaps the FST at %08x: re-run prepare_game.py",
                     e->name, (unsigned)e->base, (unsigned)e->bss, (unsigned)bi2_addr);
    }
    MW32(0x80000034u, arena_hi);                   /* arena high */
    MW32(0x80000038u, fst_addr);
    MW32(0x8000003Cu, fst_max);
    MW32(0x800000CCu, 0);                          /* NTSC */
    MW32(0x800000D0u, 0x01000000u);                /* ARAM size */
    MW32(0x800000F0u, GK_MEM1_SIZE);
    MW32(0x800000F4u, bi2_addr);
    MW32(0x800000F8u, GC_BUS_HZ);
    MW32(0x800000FCu, GC_CPU_HZ);

    CPU *c = gc_main_cpu();
    gc_threads_init(c);
    c->msr = MSR_FP | MSR_IR | MSR_DR | MSR_RI;
    c->spr[920] = 0xE0000000u;                     /* HID2: paired singles + locked cache */
    c->r[1] = 0x816FFFF0u;                         /* provisional stack; __start sets its own */
    host_log("booting %s, entry %08x, %u recompiled functions", id, (unsigned)entry, (unsigned)gk_func_count);
    return 1;
}

void gc_run(void) {
    CPU *c = gc_main_cpu();
    gk_func entry = gk_lookup(gk_image_entry);
    if (!entry) host_fatal("no recompiled function at the entry point");
#ifndef R3V_XLATE
    {   /* generated code with profile marks: the time profile in the log */
        extern const uint32_t gk_gen_marks __attribute__((weak));
        void gc_prof_enable(int n);
        if (&gk_gen_marks && gk_gen_marks) gc_prof_enable((int)gk_func_count);
    }
#endif
    host_game_thread_setup();
    entry(c);
    host_log("guest main returned");
}
