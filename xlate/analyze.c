/* Function discovery: a C port of tools/gekkorecomp/analyze.py. The quirks of
 * the Python version (which decoded forms count as writing a register, which
 * stores are skipped when looking for a definition, ...) are reproduced on
 * purpose: the result must match it function for function. */
#include "analyze.h"
#include "ppc.h"
#include <stdlib.h>
#include <string.h>

#define MAX_ITERS 400

typedef struct { uint32_t *v; int n, cap; } vec;
static void vpush(vec *a, uint32_t x) {
    if (a->n == a->cap) { a->cap = a->cap ? a->cap * 2 : 16; a->v = realloc(a->v, (size_t)a->cap * 4); }
    a->v[a->n++] = x;
}
static int cmp_u32(const void *a, const void *b) { uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b; return x < y ? -1 : x > y; }
/* ascending: insertion sort for short arrays, else a byte-wise radix sort
 * (qsort's comparator calls were most of the analysis time) */
static void sort_u32(uint32_t *v, int n) {
    if (n < 48) {
        for (int i = 1; i < n; i++) { uint32_t x = v[i]; int j = i; while (j > 0 && v[j - 1] > x) { v[j] = v[j - 1]; j--; } v[j] = x; }
        return;
    }
    uint32_t *tmp = malloc((size_t)n * 4), *src = v, *dst = tmp;
    for (int shift = 0; shift < 32; shift += 8) {
        int cnt[257] = { 0 };
        for (int i = 0; i < n; i++) cnt[((src[i] >> shift) & 0xFF) + 1]++;
        if (cnt[((src[0] >> shift) & 0xFF) + 1] == n) continue;   /* all the same byte */
        for (int b = 0; b < 256; b++) cnt[b + 1] += cnt[b];
        for (int i = 0; i < n; i++) dst[cnt[(src[i] >> shift) & 0xFF]++] = src[i];
        uint32_t *t = src; src = dst; dst = t;
    }
    if (src != v) memcpy(v, src, (size_t)n * 4);
    free(tmp);
}
static void vsort_unique(vec *a) {
    if (a->n < 2) return;
    sort_u32(a->v, a->n);
    int k = 1;
    for (int i = 1; i < a->n; i++) if (a->v[i] != a->v[k - 1]) a->v[k++] = a->v[i];
    a->n = k;
}
static int vhas_sorted(const vec *a, uint32_t x) {
    int lo = 0, hi = a->n - 1;
    while (lo <= hi) { int m = (lo + hi) >> 1; if (a->v[m] == x) return 1; if (a->v[m] < x) lo = m + 1; else hi = m - 1; }
    return 0;
}

typedef struct { uint32_t lo, hi; } range;
typedef struct { range *v; int n, cap; } rvec;

typedef struct {
    const xa_input *in;
    int csec[32], ncsec;          /* code sections, in address order */
    uint32_t cbase[32];           /* first word index of each code section */
    uint32_t nwords;
    uint8_t *start_bm, *strong_bm, *weak_bm, *dropped_bm, *covered_bm;
    uint32_t *seen_stamp, stamp;
    vec jt_targets;               /* sorted */
    xa_jt *jts; int njts, capjts;
} A;

/* ---- image access */

static const xa_section *find_sec(const A *a, uint32_t addr) {
    for (int k = 0; k < a->in->nsec; k++) {
        const xa_section *s = &a->in->sec[k];
        if (addr >= s->addr && addr - s->addr < s->size) return s;
    }
    return NULL;
}
static uint32_t section_end(const A *a, uint32_t addr) {
    const xa_section *s = find_sec(a, addr);
    return s ? s->addr + s->size : addr + 4;
}
/* word index of a code address, or -1 (Python: a in self.insns) */
static long widx(const A *a, uint32_t addr) {
    if (addr & 3) return -1;
    static int last;                                /* the section of the previous lookup first */
    if (last < a->ncsec) {
        const xa_section *s = &a->in->sec[a->csec[last]];
        if (addr >= s->addr && addr - s->addr < (s->size & ~3u)) return (long)(a->cbase[last] + ((addr - s->addr) >> 2));
    }
    for (int k = 0; k < a->ncsec; k++) {
        const xa_section *s = &a->in->sec[a->csec[k]];
        if (addr >= s->addr && addr - s->addr < (s->size & ~3u)) { last = k; return (long)(a->cbase[k] + ((addr - s->addr) >> 2)); }
    }
    return -1;
}
static int is_code(const A *a, uint32_t addr) { return widx(a, addr) >= 0; }
static uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
/* decodes the instruction at a code address; 0 if not code */
static int ins(const A *a, uint32_t addr, ppc_insn *o) {
    if (addr & 3) return 0;
    for (int k = 0; k < a->ncsec; k++) {
        const xa_section *s = &a->in->sec[a->csec[k]];
        if (addr >= s->addr && addr - s->addr < (s->size & ~3u)) { ppc_decode(rd32(s->data + (addr - s->addr)), addr, o); return 1; }
    }
    return 0;
}
/* img.read32: any section, None past its end */
static int read32(const A *a, uint32_t addr, uint32_t *v) {
    const xa_section *s = find_sec(a, addr);
    if (!s || addr - s->addr + 4 > s->size) return 0;
    *v = s->data ? rd32(s->data + (addr - s->addr)) : 0;        /* a REL bss: zeros */
    return 1;
}
static int bm_get(const uint8_t *bm, long i) { return i >= 0 && (bm[i >> 3] >> (i & 7) & 1); }
static void bm_set(uint8_t *bm, long i) { if (i >= 0) bm[i >> 3] |= (uint8_t)(1u << (i & 7)); }
static void bm_clr(uint8_t *bm, long i) { if (i >= 0) bm[i >> 3] &= (uint8_t)~(1u << (i & 7)); }
static int in_starts(const A *a, uint32_t addr) { return bm_get(a->start_bm, widx(a, addr)); }

static int pc_idiom(const ppc_insn *i) {
    return (i->op == OP_b || i->op == OP_bc) && i->lk && i->target == i->addr + 4 && (i->op == OP_b || ppc_bo_always(i->bo));
}

/* ---- the Python decoder's field sets */

/* f.get('d'): ops whose decoded fields include d */
static int has_d(int op) {
    switch (op) {
    case OP_b: case OP_bc: case OP_bclr: case OP_bcctr: case OP_mcrf: case OP_rfi: case OP_isync:
    case OP_crnor: case OP_crandc: case OP_crxor: case OP_crnand: case OP_crand: case OP_creqv: case OP_crorc: case OP_cror:
    case OP_cmpli: case OP_cmpi: case OP_twi: case OP_sc:
    case OP_ori: case OP_oris: case OP_xori: case OP_xoris: case OP_andi: case OP_andis:
    case OP_rlwimi: case OP_rlwinm: case OP_rlwnm:
    case OP_cmp: case OP_cmpl: case OP_mtcrf: case OP_mcrxr: case OP_srawi:
    case OP_and: case OP_andc: case OP_or: case OP_orc: case OP_xor: case OP_nand: case OP_nor: case OP_eqv:
    case OP_slw: case OP_srw: case OP_sraw: case OP_cntlzw: case OP_extsb: case OP_extsh:
    case OP_fcmpu: case OP_fcmpo: case OP_mcrfs: case OP_mtfsf: case OP_mtfsfi: case OP_mtfsb0: case OP_mtfsb1:
    case OP_ps_cmpu0: case OP_ps_cmpo0: case OP_ps_cmpu1: case OP_ps_cmpo1:
    case OP_illegal:
        return 0;
    default:
        return 1;
    }
}
static int name_starts_f_or_ps_or_cmp(int op) {
    const char *n = ppc_op_name(op);
    return n[0] == 'f' || (n[0] == 'p' && n[1] == 's') || !strncmp(n, "cmp", 3);
}

/* _find_def: the last write to reg before `start`; returns its address or 0 */
static uint32_t find_def(const A *a, uint32_t start, int reg, ppc_insn *out) {
    uint32_t at = start - 4;
    for (int k = 0; k < 24; k++) {
        ppc_insn i;
        if (!ins(a, at, &i)) return 0;
        if (i.op == OP_b && at != start - 4) return 0;
        int dst = -1;
        switch (i.op) {
        case OP_stw: case OP_stwu: case OP_stb: case OP_stbu: case OP_sth: case OP_sthu:
        case OP_stwx: case OP_stbx: case OP_sthx: case OP_stfs: case OP_stfd:
            break;
        default:
            if (has_d(i.op)) dst = i.d;
        }
        switch (i.op) {
        case OP_rlwinm: case OP_ori: case OP_oris: case OP_andi: case OP_andis: case OP_xori: case OP_xoris:
        case OP_and: case OP_or: case OP_xor: case OP_slw: case OP_srw: case OP_srawi: case OP_extsb: case OP_extsh:
            dst = i.a; break;
        default: break;
        }
        if (name_starts_f_or_ps_or_cmp(i.op)) dst = -1;
        if (dst == reg) { *out = i; return at; }
        at -= 4;
    }
    return 0;
}

/* _const: a register's value from lis/addi/ori chains */
static int konst(const A *a, uint32_t at, int reg, int depth, uint32_t *v) {
    if (depth > 4) return 0;
    ppc_insn d;
    uint32_t da = find_def(a, at, reg, &d);
    if (!da) return 0;
    if (d.op == OP_addis && d.a == 0) { *v = (uint32_t)d.imm << 16; return 1; }
    if (d.op == OP_addi) {
        if (d.a == 0) { *v = (uint32_t)d.imm; return 1; }
        uint32_t hi;
        if (!konst(a, da, d.a, depth + 1, &hi)) return 0;
        *v = hi + (uint32_t)d.imm;
        return 1;
    }
    if (d.op == OP_ori) {
        uint32_t hi;
        if (!konst(a, da, d.d, depth + 1, &hi)) return 0;     /* d holds s */
        *v = hi | (uint32_t)d.imm;
        return 1;
    }
    return 0;
}

static void add_jt(A *a, uint32_t bctr, const uint32_t *t, int n) {
    if (a->njts == a->capjts) { a->capjts = a->capjts ? a->capjts * 2 : 64; a->jts = realloc(a->jts, (size_t)a->capjts * sizeof *a->jts); }
    xa_jt *j = &a->jts[a->njts++];
    j->bctr = bctr; j->n = n;
    j->targets = malloc((size_t)(n ? n : 1) * 4);
    memcpy(j->targets, t, (size_t)n * 4);
}

static int detect_jumptable(A *a, uint32_t p) {
    uint32_t at = p - 4, ma = 0;
    ppc_insn mi;
    for (int k = 0; k < 8; k++) {
        if (!ins(a, at, &mi)) return 0;
        if (mi.op == OP_mtspr && mi.spr == 9) { ma = at; break; }
        at -= 4;
    }
    if (!ma) return 0;
    ppc_insn d;
    uint32_t da = find_def(a, ma, mi.d, &d);
    int relative = 0;
    if (da && d.op == OP_add) {
        relative = 1;
        int found = 0;
        int regs[2] = { d.a, d.b };
        for (int r = 0; r < 2; r++) {
            ppc_insn ld;
            uint32_t la = find_def(a, da, regs[r], &ld);
            if (la && ld.op == OP_lwzx) { da = la; d = ld; found = 1; break; }
        }
        if (!found) return 0;
    }
    if (!da || d.op != OP_lwzx) return 0;
    uint32_t lwa = da, base = 0;
    int have_base = 0, idx_reg = 0;
    int pairs[2][2] = { { d.a, d.b }, { d.b, d.a } };
    for (int r = 0; r < 2; r++) {
        if (pairs[r][0] == 0) continue;
        uint32_t v;
        if (konst(a, lwa, pairs[r][0], 0, &v)) { base = v; idx_reg = pairs[r][1]; have_base = 1; break; }
    }
    if (!have_base) return 0;
    long count = -1;
    ppc_insn sdef;
    uint32_t sa = find_def(a, lwa, idx_reg, &sdef);
    int raw_idx = idx_reg;
    if (sa && sdef.op == OP_rlwinm && sdef.sh == 2 && sdef.mb == 0 && sdef.me == 29) raw_idx = sdef.d;
    uint32_t scan = lwa - 4;
    for (int k = 0; k < 32; k++) {
        ppc_insn i;
        if (!ins(a, scan, &i)) break;
        if (i.op == OP_cmpli && (i.a == raw_idx || i.a == idx_reg)) { count = (long)(uint32_t)i.imm + 1; break; }
        scan -= 4;
    }
    if (count < 0) {
        scan = lwa - 4;
        for (int k = 0; k < 10; k++) {
            ppc_insn i, nx;
            if (!ins(a, scan, &i)) break;
            int have_nx = ins(a, scan + 4, &nx);
            if (i.op == OP_cmpli && have_nx && nx.op == OP_bc) { count = (long)(uint32_t)i.imm + 1; break; }
            if (i.op == OP_b || i.op == OP_bclr || i.op == OP_bcctr) break;
            scan -= 4;
        }
    }
    int guessed = count < 0;
    long n = guessed ? 512 : count;
    if (n > 4096) return 0;
    uint32_t *t = malloc((size_t)n * 4 + 4);
    int nt = 0;
    for (long k = 0; k < n; k++) {
        uint32_t w;
        if (!read32(a, base + 4u * (uint32_t)k, &w)) break;
        uint32_t tg = relative ? base + w : w;
        int far = (tg > p ? tg - p : p - tg) > 0x10000;
        if (!is_code(a, tg) || (guessed && far)) {
            if (guessed) break;
            free(t);
            return 0;
        }
        t[nt++] = tg;
    }
    if (!nt) { free(t); return 0; }
    add_jt(a, p, t, nt);
    free(t);
    return 1;
}

static int plausible_start(const A *a, uint32_t t) {
    ppc_insn i, prev;
    if ((t & 3) || !ins(a, t, &i)) return 0;
    if (i.op == OP_illegal) return 0;
    if (!ins(a, t - 4, &prev)) return 1;
    if (prev.word == 0) return 1;
    if (prev.op == OP_b && !prev.lk) return 1;
    if ((prev.op == OP_bclr || prev.op == OP_bcctr) && ppc_bo_always(prev.bo) && !prev.lk) return 1;
    if (prev.op == OP_rfi) return 1;
    return 0;
}

/* ---- seeds */

static void seeds(A *a) {
    const xa_input *in = a->in;
    bm_set(a->strong_bm, widx(a, in->entry));
    for (int k = 0; k < in->nfunctions; k++) bm_set(a->strong_bm, widx(a, in->functions[k]));
    for (int k = 0; k < a->ncsec; k++) {
        const xa_section *s = &in->sec[a->csec[k]];
        for (uint32_t o = 0; o + 3 < s->size; o += 4) {
            ppc_insn i;
            ppc_decode(rd32(s->data + o), s->addr + o, &i);
            if ((i.op == OP_b || i.op == OP_bc) && i.lk && is_code(a, i.target) && !pc_idiom(&i)) bm_set(a->strong_bm, widx(a, i.target));
        }
    }
    for (int k = 0; k < a->ncsec; k++) {
        const xa_section *s = &in->sec[a->csec[k]];
        for (uint32_t o = 0; o + 3 < s->size; o += 4) {
            uint32_t addr = s->addr + o;
            ppc_insn i;
            ppc_decode(rd32(s->data + o), addr, &i);
            if (i.op != OP_bcctr || i.lk) continue;
            int over = 0;
            for (int j = 0; j < in->njt_override;) {
                uint32_t b = in->jt_override[j], n = in->jt_override[j + 1];
                if (b == addr) { add_jt(a, addr, &in->jt_override[j + 2], (int)n); over = 1; break; }
                j += 2 + (int)n;
            }
            if (!over) detect_jumptable(a, addr);
        }
    }
    for (int k = 0; k < a->njts; k++) for (int j = 0; j < a->jts[k].n; j++) vpush(&a->jt_targets, a->jts[k].targets[j]);
    vsort_unique(&a->jt_targets);
    for (int k = 0; k < in->nsec; k++) {
        const xa_section *s = &in->sec[k];
        if (s->code || !s->data) continue;                            /* zeros are never a start */
        for (uint32_t o = 0; o + 3 < s->size; o += 4) {
            uint32_t w = rd32(s->data + o);
            if (!vhas_sorted(&a->jt_targets, w) && plausible_start(a, w)) bm_set(a->weak_bm, widx(a, w));
        }
    }
    for (int k = 0; k < a->ncsec; k++) {
        const xa_section *s = &in->sec[a->csec[k]];
        for (uint32_t o = 0; o + 3 < s->size; o += 4) {
            ppc_insn i;
            ppc_decode(rd32(s->data + o), s->addr + o, &i);
            uint32_t v;
            if (i.op == OP_addi && i.a != 0 && konst(a, s->addr + o + 4, i.d, 0, &v) &&
                !vhas_sorted(&a->jt_targets, v) && plausible_start(a, v)) bm_set(a->weak_bm, widx(a, v));
        }
    }
    for (uint32_t k = 0; k < (a->nwords + 7) / 8; k++) a->weak_bm[k] &= (uint8_t)~a->strong_bm[k];
    for (int k = 0; k < in->nnot; k++) bm_clr(a->weak_bm, widx(a, in->not_functions[k]));
}

/* ---- extents */

typedef struct { vec seen, labels, escapes; } walk_out;

static int inside(const range *r, int nr, uint32_t t) {
    for (int k = 0; k < nr; k++) if (t >= r[k].lo && t < r[k].hi) return 1;
    return 0;
}

static const xa_jt *jt_at(const A *a, uint32_t bctr) {
    for (int k = 0; k < a->njts; k++) if (a->jts[k].bctr == bctr) return &a->jts[k];
    return NULL;
}

static void walk(A *a, uint32_t start, uint32_t end, const rvec *chunks, walk_out *o) {
    range rs[64]; int nr = 0;
    rs[nr++] = (range){ start, end };
    for (int k = 0; k < chunks->n && nr < 64; k++) rs[nr++] = chunks->v[k];
    o->seen.n = o->labels.n = o->escapes.n = 0;
    a->stamp++;
    vec work = { 0 };
    vpush(&work, start);
    for (int k = 0; k < chunks->n; k++) { vpush(&work, chunks->v[k].lo); vpush(&o->labels, chunks->v[k].lo); }
    while (work.n) {
        uint32_t at = work.v[--work.n];
        for (;;) {
            long wi = widx(a, at);
            int in_r = inside(rs, nr, at);
            int was_seen = wi >= 0 && a->seen_stamp[wi] == a->stamp;
            if (!in_r || was_seen) break;
            if (at != start && in_starts(a, at)) break;               /* fell into another function */
            ppc_insn i;
            if (!ins(a, at, &i)) break;
            a->seen_stamp[wi] = a->stamp;
            vpush(&o->seen, at);
            if (i.op == OP_illegal) break;
            int stop = 0;
            if (pc_idiom(&i)) {
            } else if (i.op == OP_b || i.op == OP_bc) {
                uint32_t t = i.target;
                int uncond = i.op == OP_b || (ppc_bo_always(i.bo) && !i.lk);
                if (i.lk) { }
                else if (t != start && inside(rs, nr, t) && !in_starts(a, t)) { vpush(&o->labels, t); vpush(&work, t); }
                else if (in_starts(a, t)) { }
                else vpush(&o->escapes, t);
                if (uncond && !i.lk) stop = 1;
            } else if (i.op == OP_bclr) {
                if (ppc_bo_always(i.bo) && !i.lk) stop = 1;
            } else if (i.op == OP_bcctr) {
                if (!i.lk) {
                    const xa_jt *jt = jt_at(a, at);
                    if (jt) for (int k = 0; k < jt->n; k++) {
                        uint32_t t = jt->targets[k];
                        if (inside(rs, nr, t) && !in_starts(a, t) && t != start) { vpush(&o->labels, t); vpush(&work, t); }
                        else if (in_starts(a, t)) { }
                        else vpush(&o->escapes, t);
                    }
                    if (ppc_bo_always(i.bo)) stop = 1;                /* bctrl falls through */
                }
            } else if (i.op == OP_rfi) stop = 1;
            if (stop) break;
            at += 4;
        }
    }
    free(work.v);
    vsort_unique(&o->seen);
    vsort_unique(&o->labels);
    vsort_unique(&o->escapes);
}

typedef struct { uint32_t t, owner; } claim;
static int cmp_claim(const void *x, const void *y) {
    const claim *a = x, *b = y;
    if (a->t != b->t) return a->t < b->t ? -1 : 1;
    return a->owner < b->owner ? -1 : a->owner > b->owner;
}

/* all starts in address order */
static void collect_starts(const A *a, vec *order) {
    order->n = 0;
    for (int k = 0; k < a->ncsec; k++) {
        const xa_section *s = &a->in->sec[a->csec[k]];
        uint32_t n = s->size >> 2;
        for (uint32_t j = 0; j < n; j++) if (bm_get(a->start_bm, (long)(a->cbase[k] + j))) vpush(order, s->addr + 4 * j);
    }
}
static uint32_t next_start_after(const A *a, const vec *order, uint32_t t) {
    int lo = 0, hi = order->n;                        /* bisect_right */
    while (lo < hi) { int m = (lo + hi) >> 1; if (order->v[m] <= t) lo = m + 1; else hi = m; }
    uint32_t se = section_end(a, t);
    uint32_t nx = lo < order->n ? order->v[lo] : se;
    return nx < se ? nx : se;
}

int xa_run(const xa_input *in, xa_result *out) {
    A a;
    memset(&a, 0, sizeof a);
    memset(out, 0, sizeof *out);
    a.in = in;
    /* code sections in address order */
    for (int k = 0; k < in->nsec; k++) if (in->sec[k].code) a.csec[a.ncsec++] = k;
    for (int i = 0; i < a.ncsec; i++) for (int j = i + 1; j < a.ncsec; j++)
        if (in->sec[a.csec[j]].addr < in->sec[a.csec[i]].addr) { int t = a.csec[i]; a.csec[i] = a.csec[j]; a.csec[j] = t; }
    for (int k = 0; k < a.ncsec; k++) { a.cbase[k] = a.nwords; a.nwords += in->sec[a.csec[k]].size >> 2; }
    size_t bmn = (a.nwords + 7) / 8 + 1;
    a.start_bm = calloc(bmn, 1); a.strong_bm = calloc(bmn, 1); a.weak_bm = calloc(bmn, 1);
    a.dropped_bm = calloc(bmn, 1); a.covered_bm = calloc(bmn, 1);
    a.seen_stamp = calloc(a.nwords + 1, 4);

    seeds(&a);
    for (size_t k = 0; k < bmn; k++) a.start_bm[k] = a.strong_bm[k] | a.weak_bm[k];

    /* chunks per start: kept in a parallel table indexed by word */
    rvec *chunks = calloc(a.nwords + 1, sizeof *chunks);
    vec order = { 0 };
    walk_out *wo = NULL;
    int nwo = 0;
    int converged = 0, it;
    for (it = 0; it < MAX_ITERS; it++) {
        collect_starts(&a, &order);
        if (order.n > nwo) {
            wo = realloc(wo, (size_t)order.n * sizeof *wo);
            memset(wo + nwo, 0, (size_t)(order.n - nwo) * sizeof *wo);
            nwo = order.n;
        }
        memset(a.covered_bm, 0, bmn);
        for (int k = 0; k < order.n; k++) {
            uint32_t s = order.v[k];
            uint32_t se = section_end(&a, s);
            uint32_t nx = k + 1 < order.n ? order.v[k + 1] : se;
            uint32_t e = nx < se ? nx : se;
            walk(&a, s, e, &chunks[widx(&a, s)], &wo[k]);
            for (int j = 0; j < wo[k].seen.n; j++) bm_set(a.covered_bm, widx(&a, wo[k].seen.v[j]));
        }
        int changed = 0;
        claim *cl = NULL; int ncl = 0, capcl = 0;
        vec newstarts = { 0 };
        for (int k = 0; k < order.n; k++) {
            for (int j = 0; j < wo[k].escapes.n; j++) {
                uint32_t t = wo[k].escapes.v[j];
                long wi = widx(&a, t);
                if (wi < 0) continue;                                 /* branch to non-code: a warning in Python */
                if (!bm_get(a.covered_bm, wi)) {
                    if (ncl == capcl) { capcl = capcl ? capcl * 2 : 64; cl = realloc(cl, (size_t)capcl * sizeof *cl); }
                    cl[ncl++] = (claim){ t, order.v[k] };
                } else if (!bm_get(a.start_bm, wi)) vpush(&newstarts, t);
            }
        }
        for (int j = 0; j < newstarts.n; j++) if (!in_starts(&a, newstarts.v[j])) { bm_set(a.start_bm, widx(&a, newstarts.v[j])); changed = 1; }
        free(newstarts.v);
        qsort(cl, (size_t)ncl, sizeof *cl, cmp_claim);
        for (int j = 0; j < ncl;) {
            int e = j, owners = 0;
            uint32_t last = 0;
            while (e < ncl && cl[e].t == cl[j].t) { if (e == j || cl[e].owner != last) owners++; last = cl[e].owner; e++; }
            uint32_t t = cl[j].t;
            if (owners == 1) {
                rvec *ch = &chunks[widx(&a, cl[j].owner)];
                range r = { t, next_start_after(&a, &order, t) };
                int have = 0;
                for (int q = 0; q < ch->n; q++) if (ch->v[q].lo == r.lo && ch->v[q].hi == r.hi) have = 1;
                if (!have) {
                    if (ch->n == ch->cap) { ch->cap = ch->cap ? ch->cap * 2 : 4; ch->v = realloc(ch->v, (size_t)ch->cap * sizeof *ch->v); }
                    ch->v[ch->n++] = r;
                    changed = 1;
                }
            } else if (!in_starts(&a, t)) { bm_set(a.start_bm, widx(&a, t)); changed = 1; }
            j = e;
        }
        free(cl);
        /* chunks whose start became a function start are dropped */
        for (uint32_t w = 0; w < a.nwords; w++) {
            rvec *ch = &chunks[w];
            int kept = 0;
            for (int q = 0; q < ch->n; q++) if (!in_starts(&a, ch->v[q].lo)) ch->v[kept++] = ch->v[q];
            if (kept != ch->n) { ch->n = kept; changed = 1; }
        }
        /* weak starts whose code reaches an invalid instruction are data */
        for (int k = 0; k < order.n; k++) {
            uint32_t s0 = order.v[k];
            long wi = widx(&a, s0);
            if (!bm_get(a.weak_bm, wi) || !bm_get(a.start_bm, wi)) continue;
            for (int j = 0; j < wo[k].seen.n; j++) {
                ppc_insn i;
                ins(&a, wo[k].seen.v[j], &i);
                if (i.op == OP_illegal) { bm_clr(a.start_bm, wi); bm_set(a.dropped_bm, wi); changed = 1; break; }
            }
        }
        if (!changed) { converged = 1; break; }
    }
    /* the functions of the last walk (Python keeps `funcs` from that pass) */
    out->funcs = calloc((size_t)(order.n ? order.n : 1), sizeof *out->funcs);
    for (int k = 0; k < order.n; k++) {
        if (!wo[k].seen.n) continue;
        uint32_t s = order.v[k];
        uint32_t se = section_end(&a, s);
        uint32_t nx = k + 1 < order.n ? order.v[k + 1] : se;
        xa_func *f = &out->funcs[out->nfuncs++];
        f->start = s;
        f->end = nx < se ? nx : se;
        f->naddrs = wo[k].seen.n;
        f->addrs = malloc((size_t)f->naddrs * 4);
        memcpy(f->addrs, wo[k].seen.v, (size_t)f->naddrs * 4);
        f->nchunks = chunks[widx(&a, s)].n;
    }
    out->jts = a.jts; out->njts = a.njts;
    for (int i = 0; i < out->njts; i++) for (int j = i + 1; j < out->njts; j++)
        if (out->jts[j].bctr < out->jts[i].bctr) { xa_jt t = out->jts[i]; out->jts[i] = out->jts[j]; out->jts[j] = t; }
    out->iterations = it + (converged ? 1 : 0);
    out->converged = converged;

    for (int k = 0; k < nwo; k++) { free(wo[k].seen.v); free(wo[k].labels.v); free(wo[k].escapes.v); }
    free(wo); free(order.v);
    for (uint32_t w = 0; w < a.nwords; w++) free(chunks[w].v);
    free(chunks);
    free(a.start_bm); free(a.strong_bm); free(a.weak_bm); free(a.dropped_bm); free(a.covered_bm);
    free(a.seen_stamp); free(a.jt_targets.v);
    return 0;
}

void xa_free(xa_result *r) {
    for (int k = 0; k < r->nfuncs; k++) free(r->funcs[k].addrs);
    for (int k = 0; k < r->njts; k++) free(r->jts[k].targets);
    free(r->funcs); free(r->jts);
    memset(r, 0, sizeof *r);
}

const xa_jt *xa_jumptable(const xa_result *r, uint32_t bctr) {
    int lo = 0, hi = r->njts - 1;
    while (lo <= hi) { int m = (lo + hi) >> 1; if (r->jts[m].bctr == bctr) return &r->jts[m]; if (r->jts[m].bctr < bctr) lo = m + 1; else hi = m - 1; }
    return NULL;
}
const xa_func *xa_find(const xa_result *r, uint32_t start) {
    int lo = 0, hi = r->nfuncs - 1;
    while (lo <= hi) { int m = (lo + hi) >> 1; if (r->funcs[m].start == start) return &r->funcs[m]; if (r->funcs[m].start < start) lo = m + 1; else hi = m - 1; }
    return NULL;
}
