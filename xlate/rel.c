/* DOL sections and REL linking: C ports of tools/gekkorecomp/binfile.py. */
#include "rel.h"
#include <stdlib.h>
#include <string.h>

static uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }
static void wr32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }
static void wr16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }

int xl_dol_sections(const uint8_t *d, size_t size, xa_input *in, uint32_t *bss_addr, uint32_t *bss_size) {
    if (size < 0x100) return -1;
    for (int i = 0; i < 18; i++) {
        uint32_t off = rd32(d + 4 * i), addr = rd32(d + 0x48 + 4 * i), sz = rd32(d + 0x90 + 4 * i);
        if (!sz) continue;
        if ((uint64_t)off + sz > size || in->nsec >= 32) return -1;
        in->sec[in->nsec++] = (xa_section){ addr, sz, d + off, i < 7 };
    }
    if (bss_addr) *bss_addr = rd32(d + 0xD8);
    if (bss_size) *bss_size = rd32(d + 0xDC);
    in->entry = rd32(d + 0xE0);
    return 0;
}

enum { R_PPC_ADDR32 = 1, R_PPC_ADDR24, R_PPC_ADDR16, R_PPC_ADDR16_LO, R_PPC_ADDR16_HI, R_PPC_ADDR16_HA,
       R_PPC_ADDR14, R_PPC_ADDR14_BRTAKEN, R_PPC_ADDR14_BRNTAKEN, R_PPC_REL24, R_PPC_REL14,
       R_DOLPHIN_NOP = 201, R_DOLPHIN_SECTION, R_DOLPHIN_END };

int xl_link_rel(const uint8_t *raw, size_t size, uint32_t base, uint32_t bss, xl_rel *o) {
    memset(o, 0, sizeof *o);
    if (size < 0x40) { o->error = "too small for a REL header"; return -1; }
    uint32_t mid = rd32(raw), nsec = rd32(raw + 12), sinfo = rd32(raw + 16), version = rd32(raw + 28);
    uint32_t bss_size = rd32(raw + 32), imp_off = rd32(raw + 40), imp_size = rd32(raw + 44);
    uint8_t ps = raw[0x30], es = raw[0x31], us = raw[0x32];
    uint32_t pro = rd32(raw + 0x34), epi = rd32(raw + 0x38), unr = rd32(raw + 0x3C);
    if (version >= 2 && size >= 0x48) {
        uint32_t align = rd32(raw + 0x40), bss_align = rd32(raw + 0x44);
        if ((align && base % align) || (bss_align && bss % bss_align)) { o->error = "base or bss not aligned"; return -1; }
    }
    if (nsec > 64 || sinfo + 8u * nsec > size) { o->error = "bad section table"; return -1; }
    uint32_t sec_addr[64];
    for (uint32_t i = 0; i < nsec; i++) {
        uint32_t off = rd32(raw + sinfo + 8 * i), sz = rd32(raw + sinfo + 8 * i + 4);
        sec_addr[i] = (off & ~1u) ? base + (off & ~1u) : sz ? bss : 0;
    }
    uint8_t *img = malloc(size);
    memcpy(img, raw, size);
    for (uint32_t k = 0; k < imp_size / 8; k++) {
        uint32_t imp_id = rd32(raw + imp_off + 8 * k), off = rd32(raw + imp_off + 8 * k + 4);
        if (imp_id != 0 && imp_id != mid) { o->error = "imports from another module"; free(img); return -1; }
        uint32_t p = 0;
        for (;;) {
            if (off + 8 > size) { o->error = "relocations past the end"; free(img); return -1; }
            uint16_t dlt = rd16(raw + off);
            uint8_t typ = raw[off + 2], sec = raw[off + 3];
            uint32_t addend = rd32(raw + off + 4);
            off += 8;
            p += dlt;
            if (typ == R_DOLPHIN_END) break;
            if (typ == R_DOLPHIN_SECTION) { p = sec < nsec ? sec_addr[sec] : 0; continue; }
            if (typ == 0 || typ == R_DOLPHIN_NOP) continue;
            uint32_t x = imp_id == 0 ? addend : (sec < nsec ? sec_addr[sec] : 0) + addend;
            if (p < base || p - base + 4 > size) { o->error = "relocation outside the module"; free(img); return -1; }
            uint8_t *q = img + (p - base);
            switch (typ) {
            case R_PPC_ADDR32: wr32(q, x); break;
            case R_PPC_ADDR24: wr32(q, (rd32(q) & ~0x03FFFFFCu) | (x & 0x03FFFFFCu)); break;
            case R_PPC_ADDR16: case R_PPC_ADDR16_LO: wr16(q, x); break;
            case R_PPC_ADDR16_HI: wr16(q, x >> 16); break;
            case R_PPC_ADDR16_HA: wr16(q, (x >> 16) + ((x & 0x8000) ? 1 : 0)); break;
            case R_PPC_ADDR14: case R_PPC_ADDR14_BRTAKEN: case R_PPC_ADDR14_BRNTAKEN:
                wr32(q, (rd32(q) & ~0xFFFCu) | (x & 0xFFFCu)); break;
            case R_PPC_REL24: wr32(q, (rd32(q) & ~0x03FFFFFCu) | ((x - p) & 0x03FFFFFCu)); break;
            case R_PPC_REL14: wr32(q, (rd32(q) & ~0xFFFCu) | ((x - p) & 0xFFFCu)); break;
            default: o->error = "unknown relocation type"; free(img); return -1;
            }
        }
    }
    uint8_t ss[3] = { ps, es, us };
    uint32_t vv[3] = { pro, epi, unr };
    for (int k = 0; k < 3; k++) o->entries[k] = (vv[k] || ss[k]) ? (ss[k] < nsec ? sec_addr[ss[k]] : 0) + vv[k] : 0;
    static const uint8_t zeros[1] = { 0 };
    (void)zeros;
    for (uint32_t i = 0; i < nsec && o->nsec < 16; i++) {
        uint32_t off = rd32(raw + sinfo + 8 * i), sz = rd32(raw + sinfo + 8 * i + 4);
        if (!sz) continue;
        if (off & ~1u) o->sec[o->nsec++] = (xa_section){ base + (off & ~1u), sz, img + (off & ~1u), (int)(off & 1) };
        else o->sec[o->nsec++] = (xa_section){ bss, sz, NULL, 0 };          /* bss: zeros (data filled by the caller) */
    }
    o->id = mid; o->base = base; o->bss = bss; o->size = (uint32_t)size; o->bss_size = bss_size;
    o->linked = img;
    return 0;
}

void xl_rel_free(xl_rel *r) { free(r->linked); memset(r, 0, sizeof *r); }
