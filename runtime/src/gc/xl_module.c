/* The game code file: the game's code compiled on a PC from the player's own
 * disc (scripts/build_game.sh --code-file, build_code.py), loaded by
 * the self-translating program instead of translating at start-up.
 *
 * The file is a relocatable ARM ELF object (the generated C of tools/gekkorecomp,
 * compiled with VitaSDK's GCC and merged with ld -r). Its code goes in the
 * executable memory the translator would use, its data on the heap; the loader
 * applies its relocations and links its calls into the runtime by name, through
 * the table made from xl_imports.txt. Nothing of the game is in the program:
 * the file is made by each player, like the disc image.
 *
 * A file made for another version of the runtime (another gekko.h) or another
 * version of the game is refused, and the program translates the game itself. */
#include "gekko.h"
#include "../../../platform/host.h"
#include "xl_game.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef R3V_GEN_ABI
#define R3V_GEN_ABI "unknown"
#endif

extern const struct { const char *name; void *addr; } xl_imports[];
extern const int xl_nimports;

typedef struct { uint8_t ident[16]; uint16_t type, machine; uint32_t version, entry, phoff, shoff, flags;
                 uint16_t ehsize, phentsize, phnum, shentsize, shnum, shstrndx; } elf_hdr;
typedef struct { uint32_t name, type, flags, addr, offset, size, link, info, addralign, entsize; } elf_shdr;
typedef struct { uint32_t name, value, size; uint8_t info, other; uint16_t shndx; } elf_sym;
typedef struct { uint32_t offset, info; } elf_rel;

enum { SHT_PROGBITS = 1, SHT_SYMTAB = 2, SHT_NOBITS = 8, SHT_REL = 9 };
enum { SHF_ALLOC = 2, SHF_EXECINSTR = 4 };
enum { SHN_UNDEF = 0, SHN_ABS = 0xFFF1, SHN_COMMON = 0xFFF2 };
enum { R_ARM_NONE = 0, R_ARM_ABS32 = 2, R_ARM_REL32 = 3, R_ARM_CALL = 28, R_ARM_JUMP24 = 29, R_ARM_TARGET1 = 38,
       R_ARM_V4BX = 40, R_ARM_MOVW_ABS_NC = 43, R_ARM_MOVT_ABS = 44, R_ARM_THM_MOVW_ABS_NC = 47,
       R_ARM_THM_MOVT_ABS = 48, R_ARM_THM_JUMP19 = 51, R_ARM_THM_CALL = 10, R_ARM_THM_JUMP24 = 30 };

static char s_err[160];

/* Hooks newer than the code file: the file's calls to such a function go to the
 * host version, which gets the file's own function as the original. So a file made
 * with an older builder has them too. */
#define LATE_MAX 4
void *xl_orig_hook(int k, uint32_t *addr);
typedef void (*late_fn)(CPU *restrict, gk_func);
static struct { late_fn fn; gk_func orig; } s_late[LATE_MAX];
#define LATE(n) static void late##n(CPU *restrict c) { s_late[n].fn(c, s_late[n].orig); }
LATE(0) LATE(1) LATE(2) LATE(3)
static const gk_func k_late[LATE_MAX] = { late0, late1, late2, late3 };

/* the file's functions by host address, for the log's loop samples */
static struct fmap { uint32_t host, guest; } *s_fmap;
static int s_nfmap;
static uint32_t s_code_end;
static int fmap_cmp(const void *a, const void *b) {
    uint32_t x = ((const struct fmap *)a)->host, y = ((const struct fmap *)b)->host;
    return x < y ? -1 : x > y;
}
uint32_t xl_module_guest_of_host(uintptr_t pc) {
    if (!s_nfmap || pc < s_fmap[0].host || pc >= s_code_end) return 0;
    int lo = 0, hi = s_nfmap - 1;
    while (lo < hi) { int mid = (lo + hi + 1) / 2; if (s_fmap[mid].host <= pc) lo = mid; else hi = mid - 1; }
    return s_fmap[lo].guest;
}
void gc_prof_enable(int n);
#define FAIL(...) do { snprintf(s_err, sizeof s_err, __VA_ARGS__); goto fail; } while (0)

/* ---- Thumb-2 and ARM instruction fields */
static int32_t thm_br_get(uint16_t h1, uint16_t h2) {
    uint32_t s = (h1 >> 10) & 1, j1 = (h2 >> 13) & 1, j2 = (h2 >> 11) & 1;
    uint32_t i1 = !(j1 ^ s), i2 = !(j2 ^ s);
    uint32_t v = s << 24 | i1 << 23 | i2 << 22 | (uint32_t)(h1 & 0x3FF) << 12 | (uint32_t)(h2 & 0x7FF) << 1;
    return (int32_t)(v << 7) >> 7;
}
static void thm_br_set(uint16_t *h1, uint16_t *h2, int32_t off) {
    uint32_t v = (uint32_t)off, s = (v >> 24) & 1, i1 = (v >> 23) & 1, i2 = (v >> 22) & 1;
    uint32_t j1 = !(i1 ^ s), j2 = !(i2 ^ s);
    *h1 = (uint16_t)((*h1 & 0xF800) | s << 10 | ((v >> 12) & 0x3FF));
    *h2 = (uint16_t)((*h2 & 0xD000) | j1 << 13 | j2 << 11 | ((v >> 1) & 0x7FF));
}
static int32_t thm_b19_get(uint16_t h1, uint16_t h2) {
    uint32_t s = (h1 >> 10) & 1, j1 = (h2 >> 13) & 1, j2 = (h2 >> 11) & 1;
    uint32_t v = s << 20 | j2 << 19 | j1 << 18 | (uint32_t)(h1 & 0x3F) << 12 | (uint32_t)(h2 & 0x7FF) << 1;
    return (int32_t)(v << 11) >> 11;
}
static void thm_b19_set(uint16_t *h1, uint16_t *h2, int32_t off) {
    uint32_t v = (uint32_t)off;
    *h1 = (uint16_t)((*h1 & 0xFBC0) | ((v >> 20) & 1) << 10 | ((v >> 12) & 0x3F));
    *h2 = (uint16_t)((*h2 & 0xD000) | ((v >> 18) & 1) << 13 | ((v >> 19) & 1) << 11 | ((v >> 1) & 0x7FF));
}
static uint32_t thm_mov_get(uint16_t h1, uint16_t h2) {
    return (uint32_t)(h1 & 0xF) << 12 | (uint32_t)((h1 >> 10) & 1) << 11 | (uint32_t)((h2 >> 12) & 7) << 8 | (h2 & 0xFF);
}
static void thm_mov_set(uint16_t *h1, uint16_t *h2, uint32_t v) {
    *h1 = (uint16_t)((*h1 & 0xFBF0) | ((v >> 12) & 0xF) | ((v >> 11) & 1) << 10);
    *h2 = (uint16_t)((*h2 & 0x8F00) | ((v >> 8) & 7) << 12 | (v & 0xFF));
}

static void *find_import(const char *name) {
    for (int i = 0; i < xl_nimports; i++)
        if (!strcmp(xl_imports[i].name, name)) return xl_imports[i].addr;
    return NULL;
}

static int load(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    uint64_t t0 = host_time_us();
    elf_hdr eh;
    elf_shdr *sh = NULL;
    uint32_t *base = NULL;              /* final address of each section */
    uint8_t **buf = NULL;               /* where each loaded section is while relocating */
    elf_sym *sym = NULL;
    char *str = NULL;
    uint32_t *symaddr = NULL;
    uint8_t *text = NULL, *data = NULL, *data_raw = NULL;
    uint32_t nsym = 0;
    if (fread(&eh, sizeof eh, 1, f) != 1 || memcmp(eh.ident, "\177ELF\1\1", 6) || eh.type != 1 || eh.machine != 40 ||
        eh.shentsize != sizeof(elf_shdr) || !eh.shnum)
        FAIL("not an ARM relocatable ELF file");
    sh = (elf_shdr *)calloc(eh.shnum, sizeof *sh);
    base = (uint32_t *)calloc(eh.shnum, 4);
    buf = (uint8_t **)calloc(eh.shnum, sizeof *buf);
    if (!sh || !base || !buf || fseek(f, (long)eh.shoff, SEEK_SET) || fread(sh, sizeof *sh, eh.shnum, f) != eh.shnum)
        FAIL("cannot read the section table");

    /* layout: executable sections one after the other, then the import veneers;
     * the other loaded sections in one heap block */
    uint32_t tsize = 0, dsize = 0;
    int symtab = -1;
    for (int i = 0; i < eh.shnum; i++) {
        uint32_t al = sh[i].addralign ? sh[i].addralign : 1;
        if (sh[i].type == SHT_SYMTAB) symtab = i;
        if (!(sh[i].flags & SHF_ALLOC) || !sh[i].size) continue;
        if (sh[i].flags & SHF_EXECINSTR) { tsize = (tsize + al - 1) & ~(al - 1); base[i] = tsize; tsize += sh[i].size; }
        else { dsize = (dsize + al - 1) & ~(al - 1); base[i] = dsize; dsize += sh[i].size; }
    }
    if (symtab < 0) FAIL("no symbol table");
    nsym = sh[symtab].size / sizeof(elf_sym);
    sym = (elf_sym *)malloc(sh[symtab].size);
    str = (char *)malloc(sh[sh[symtab].link].size + 1);
    symaddr = (uint32_t *)calloc(nsym + 1, 4);
    if (!sym || !str || !symaddr) FAIL("out of memory");
    if (fseek(f, (long)sh[symtab].offset, SEEK_SET) || fread(sym, 1, sh[symtab].size, f) != sh[symtab].size ||
        fseek(f, (long)sh[sh[symtab].link].offset, SEEK_SET) ||
        fread(str, 1, sh[sh[symtab].link].size, f) != sh[sh[symtab].link].size)
        FAIL("cannot read the symbols");
    str[sh[sh[symtab].link].size] = 0;
    uint32_t nimp = 0;
    for (uint32_t k = 1; k < nsym; k++) if (sym[k].shndx == SHN_UNDEF && sym[k].name) nimp++;
    tsize = (tsize + 7) & ~7u;
    uint32_t veneers = tsize;
    tsize += 8 * (nimp + LATE_MAX);

    uint8_t *code = (uint8_t *)host_exec_alloc(tsize);
    if (!code) FAIL("%u KB of executable memory not available", (unsigned)(tsize >> 10));
    text = (uint8_t *)calloc(1, tsize);
    data_raw = (uint8_t *)calloc(1, dsize + 128);
    if (!text || !data_raw) FAIL("out of memory");
    data = (uint8_t *)(((uintptr_t)data_raw + 63) & ~(uintptr_t)63);
    for (int i = 0; i < eh.shnum; i++) {
        if (!(sh[i].flags & SHF_ALLOC) || !sh[i].size) continue;
        int x = (sh[i].flags & SHF_EXECINSTR) != 0;
        buf[i] = (x ? text : data) + base[i];
        base[i] += (uint32_t)(uintptr_t)(x ? code : data);
        if (sh[i].type == SHT_NOBITS) continue;
        if (fseek(f, (long)sh[i].offset, SEEK_SET) || fread(buf[i], 1, sh[i].size, f) != sh[i].size) FAIL("cannot read a section");
    }

    /* symbols: sections of the file, or the runtime (calls through a veneer) */
    uint32_t vn = 0;
    uint32_t *vaddr = (uint32_t *)calloc(nsym + 1, 4);     /* veneer of an import, for branches */
    if (!vaddr) FAIL("out of memory");
    for (uint32_t k = 1; k < nsym; k++) {
        const elf_sym *s = &sym[k];
        if (s->shndx == SHN_UNDEF) {
            if (!s->name) continue;
            void *a = find_import(str + s->name);
            if (!a) { free(vaddr); FAIL("it needs %s, which this program does not have", str + s->name); }
            symaddr[k] = (uint32_t)(uintptr_t)a;
            uint16_t *v = (uint16_t *)(text + veneers + 8 * vn);
            v[0] = 0xF8DF; v[1] = 0xF000;                        /* ldr.w pc, [pc, #0] */
            memcpy(v + 2, &symaddr[k], 4);
            vaddr[k] = (uint32_t)(uintptr_t)code + veneers + 8 * vn + 1;
            vn++;
        } else if (s->shndx == SHN_ABS) symaddr[k] = s->value;
        else if (s->shndx == SHN_COMMON) { free(vaddr); FAIL("common symbol %s (build with -fno-common)", str + s->name); }
        else if (s->shndx < eh.shnum) symaddr[k] = base[s->shndx] + s->value;
    }

    int nlate = 0;
    uint32_t la;
    void *lf;
    for (int k = 0; nlate < LATE_MAX && (lf = xl_orig_hook(k, &la)) != NULL; k++) {
        if (!la) continue;
        char want[16];
        uint32_t at = 0;
        snprintf(want, sizeof want, "f_%08X", (unsigned)la);
        for (uint32_t j = 1; j < nsym; j++) {
            const char *n = str + sym[j].name;
            if (strncmp(n, want, 10)) continue;
            if (!strcmp(n + 10, "_orig")) { at = 0; break; }                      /* the file has this hook */
            if (!n[10] && sym[j].shndx != SHN_UNDEF && sym[j].shndx < eh.shnum && (sym[j].info >> 4) == 1) at = j;
        }
        if (!at) continue;
        s_late[nlate].fn = (late_fn)lf;
        s_late[nlate].orig = (gk_func)(uintptr_t)(symaddr[at] | 1);
        symaddr[at] = (uint32_t)(uintptr_t)k_late[nlate];
        uint16_t *v = (uint16_t *)(text + veneers + 8 * vn);
        v[0] = 0xF8DF; v[1] = 0xF000;
        memcpy(v + 2, &symaddr[at], 4);
        vaddr[at] = (uint32_t)(uintptr_t)code + veneers + 8 * vn + 1;
        vn++; nlate++;
    }
    if (nlate) host_log("game code: %d function%s replaced that the file was made without (an older builder)", nlate, nlate == 1 ? "" : "s");

    /* relocations */
    uint32_t nrel = 0;
    for (int i = 0; i < eh.shnum; i++) {
        if (sh[i].type != SHT_REL || sh[i].info >= eh.shnum || !buf[sh[i].info]) continue;
        int t = (int)sh[i].info;
        elf_rel *rel = (elf_rel *)malloc(sh[i].size);
        if (!rel || fseek(f, (long)sh[i].offset, SEEK_SET) || fread(rel, 1, sh[i].size, f) != sh[i].size) {
            free(rel); free(vaddr); FAIL("cannot read relocations");
        }
        for (uint32_t r = 0; r < sh[i].size / sizeof *rel; r++) {
            uint32_t type = rel[r].info & 0xFF, si = rel[r].info >> 8;
            if (si >= nsym || rel[r].offset + 4 > sh[t].size) { free(rel); free(vaddr); FAIL("bad relocation"); }
            uint8_t *p = buf[t] + rel[r].offset;
            uint32_t P = base[t] + rel[r].offset, S = symaddr[si];
            int thumb_fn = (sym[si].info & 0xF) == 2 && (S & 1);   /* STT_FUNC, Thumb */
            uint16_t h[2]; uint32_t w;
            memcpy(h, p, 4); memcpy(&w, p, 4);
            switch (type) {
            case R_ARM_NONE: case R_ARM_V4BX: break;
            case R_ARM_ABS32: case R_ARM_TARGET1: w = S + w; memcpy(p, &w, 4); break;
            case R_ARM_REL32: w = S + w - P; memcpy(p, &w, 4); break;
            case R_ARM_THM_CALL: case R_ARM_THM_JUMP24: case R_ARM_THM_JUMP19: {
                uint32_t to = vaddr[si] ? vaddr[si] : S;
                /* a code section's own symbol: the generated code is all Thumb */
                if ((sym[si].info & 0xF) == 3 && sym[si].shndx < eh.shnum && (sh[sym[si].shndx].flags & SHF_EXECINSTR)) to |= 1;
                if (!(to & 1) && type != R_ARM_THM_CALL) { free(rel); free(vaddr); FAIL("Thumb branch to ARM code (%s)", str + sym[si].name); }
                int32_t a = type == R_ARM_THM_JUMP19 ? thm_b19_get(h[0], h[1]) : thm_br_get(h[0], h[1]);
                int32_t off;
                if (to & 1) off = (int32_t)((to & ~1u) + (uint32_t)a - P);
                else { off = (int32_t)(to + (uint32_t)a - (P & ~3u)); h[1] &= (uint16_t)~0x1000; }   /* blx to ARM */
                int32_t lim = type == R_ARM_THM_JUMP19 ? (1 << 20) : (1 << 24);
                if (off < -lim || off >= lim) { free(rel); free(vaddr); FAIL("branch out of range (%s)", str + sym[si].name); }
                if (type == R_ARM_THM_JUMP19) thm_b19_set(&h[0], &h[1], off); else thm_br_set(&h[0], &h[1], off);
                memcpy(p, h, 4);
                break;
            }
            case R_ARM_THM_MOVW_ABS_NC: case R_ARM_THM_MOVT_ABS: {
                int32_t a = (int16_t)thm_mov_get(h[0], h[1]);
                uint32_t v = S + (uint32_t)a;
                thm_mov_set(&h[0], &h[1], type == R_ARM_THM_MOVT_ABS ? v >> 16 : (v | (thumb_fn ? 1u : 0u)) & 0xFFFF);
                memcpy(p, h, 4);
                break;
            }
            case R_ARM_MOVW_ABS_NC: case R_ARM_MOVT_ABS: {
                int32_t a = (int16_t)((w >> 4 & 0xF000) | (w & 0xFFF));
                uint32_t v = S + (uint32_t)a;
                v = type == R_ARM_MOVT_ABS ? v >> 16 : v & 0xFFFF;
                w = (w & 0xFFF0F000) | (v & 0xF000) << 4 | (v & 0xFFF);
                memcpy(p, &w, 4);
                break;
            }
            case R_ARM_CALL: case R_ARM_JUMP24: {
                uint32_t to = vaddr[si] ? vaddr[si] : S;
                int32_t a = (int32_t)(w << 8) >> 6;
                int32_t off = (int32_t)((to & ~1u) + (uint32_t)a - P);
                if (off < -(1 << 25) || off >= (1 << 25)) { free(rel); free(vaddr); FAIL("branch out of range (%s)", str + sym[si].name); }
                if (to & 1) {
                    if (type != R_ARM_CALL) { free(rel); free(vaddr); FAIL("ARM branch to Thumb code (%s)", str + sym[si].name); }
                    w = 0xFA000000u | ((uint32_t)(off >> 1) & 1) << 24 | ((uint32_t)(off >> 2) & 0xFFFFFF);
                } else w = (w & 0xFF000000u) | ((uint32_t)(off >> 2) & 0xFFFFFF);
                memcpy(p, &w, 4);
                break;
            }
            default: free(rel); free(vaddr); FAIL("relocation type %u is not supported", (unsigned)type);
            }
            nrel++;
        }
        free(rel);
    }
    free(vaddr);
    fclose(f); f = NULL;

    /* the file's own tables */
    const void *tab = NULL, *cnt = NULL, *abi = NULL, *sha = NULL, *entry = NULL, *bssa = NULL, *bsss = NULL, *rc = NULL, *rt = NULL;
    const void *marks = NULL;
    for (uint32_t k = 1; k < nsym; k++) {
        if (!sym[k].name || sym[k].shndx == SHN_UNDEF || sym[k].shndx >= eh.shnum || !buf[sym[k].shndx]) continue;
        const char *n = str + sym[k].name;
        const void *at = buf[sym[k].shndx] + (sym[k].value & ~1u);
        if (!strcmp(n, "gk_func_table")) tab = at;
        else if (!strcmp(n, "gk_func_count")) cnt = at;
        else if (!strcmp(n, "r3v_gen_abi")) abi = at;
        else if (!strcmp(n, "gk_image_sha1")) sha = at;
        else if (!strcmp(n, "gk_image_entry")) entry = at;
        else if (!strcmp(n, "gk_image_bss_addr")) bssa = at;
        else if (!strcmp(n, "gk_image_bss_size")) bsss = at;
        else if (!strcmp(n, "gk_rel_count")) rc = at;
        else if (!strcmp(n, "gk_rel_table")) rt = at;
        else if (!strcmp(n, "gk_gen_marks")) marks = at;
    }
    if (!tab || !cnt || !sha || !entry || !bssa || !bsss || !rc || !rt) FAIL("its tables are missing");
    if (!abi || strcmp((const char *)abi, R3V_GEN_ABI))
        FAIL("it was made for another version of the program (%s, this one %s): make it again with the same version",
             abi ? (const char *)abi : "none", R3V_GEN_ABI);
    if (xl_cfg.dol_sha1 && strcmp((const char *)sha, xl_cfg.dol_sha1)) FAIL("it was made from another version of the game");
    uint32_t n_fn, n_rel;
    memcpy(&n_fn, cnt, 4); memcpy(&n_rel, rc, 4);
    if (n_rel > XL_MAX_RELS) FAIL("too many REL modules");

    host_exec_copy(code, text, tsize);
    free(text); text = NULL;
    /* function names for the log: f_XXXXXXXX (and the _orig bodies of hooked ones) */
    s_fmap = (struct fmap *)malloc(sizeof *s_fmap * nsym);
    s_nfmap = 0;
    for (uint32_t k = 1; s_fmap && k < nsym; k++) {
        const char *n = str + sym[k].name;
        if ((sym[k].info & 0xF) != 2 || sym[k].shndx >= eh.shnum || !(sh[sym[k].shndx].flags & SHF_EXECINSTR) ||
            n[0] != 'f' || n[1] != '_' || strspn(n + 2, "0123456789ABCDEF") != 8 || (n[10] && strcmp(n + 10, "_orig")))
            continue;
        s_fmap[s_nfmap].host = symaddr[k] & ~1u;
        s_fmap[s_nfmap].guest = (uint32_t)strtoul(n + 2, NULL, 16);
        s_nfmap++;
    }
    if (s_nfmap) qsort(s_fmap, (size_t)s_nfmap, sizeof *s_fmap, fmap_cmp);
    s_code_end = (uint32_t)(uintptr_t)code + veneers;
    gk_func_table = (gk_func_entry *)(uintptr_t)tab;      /* stays: the data block is never freed */
    gk_func_count = n_fn;
    memcpy(&gk_image_entry, entry, 4);
    memcpy(&gk_image_bss_addr, bssa, 4);
    memcpy(&gk_image_bss_size, bsss, 4);
    snprintf(gk_image_sha1, 41, "%s", (const char *)sha);
    gk_rel_count = n_rel;
    memcpy(gk_rel_table, rt, sizeof(gk_rel_entry) * n_rel);
    {   uint32_t m = 0;
        if (marks) { memcpy(&m, marks, 4); if (m) gc_prof_enable((int)n_fn); }
        host_log("game code: %s, %u functions, %u KB of code, %u relocations, %u runtime links (%u ms)%s", path,
                 (unsigned)n_fn, (unsigned)((veneers) >> 10), (unsigned)nrel, (unsigned)nimp,
                 (unsigned)((host_time_us() - t0) / 1000), m ? "; time profile in the log" : "");
    }
    free(sh); free(base); free(buf); free(sym); free(str); free(symaddr);
    return 1;
fail:
    if (f) fclose(f);
    free(sh); free(base); free(buf); free(sym); free(str); free(symaddr); free(text); free(data_raw);
    host_log("game code: %s not used: %s; translating the game instead", path, s_err);
    {   /* the file is there but cannot be used: say so on screen, the game would
         * otherwise only start slower and run slower without a word */
        static char why[3][64];
        const char *l[16]; int n = 0;
        l[n++] = "WARNING: THE GAME CODE FILE CANNOT BE USED.";
        l[n++] = "";
        l[n++] = "r3v_code.bin was refused:";
        for (int i = 0, o = 0, len = (int)strlen(s_err); i < 3 && o < len; i++) {
            int k = len - o > 60 ? 60 : len - o;
            if (len - o > 60) while (k > 20 && s_err[o + k] != ' ') k--;
            snprintf(why[i], sizeof why[i], " %.*s", k, s_err + o);
            l[n++] = why[i];
            o += k;
            while (s_err[o] == ' ') o++;
        }
        l[n++] = "";
        l[n++] = "The game is translated instead: a longer start and a slower";
        l[n++] = "game. Make the file again on your PC with the";
        l[n++] = "Rayman3Vita_code_builder.py of the same version as this VPK,";
        l[n++] = "then copy it into ux0:data/r3vita/.";
        l[n] = NULL;
        host_warning_screen(l);
    }
    return 0;
}

/* 1 when the game code file is loaded (the translator is not needed) */
int xl_module_load(void) {
    const char *e = getenv("R3V_CODE_FILE");
    if (e && !strcmp(e, "0")) { host_log("game code: file not used (R3V_CODE_FILE=0)"); return 0; }
    char path[512];
    if (e && *e) snprintf(path, sizeof path, "%s", e);
    else snprintf(path, sizeof path, "%s/r3v_code.bin", host_save_dir() ? host_save_dir() : ".");
    int r = load(path);
    if (r < 0) { host_log("game code: no %s, translating the game at start-up", path); return 0; }
    return r;
}
