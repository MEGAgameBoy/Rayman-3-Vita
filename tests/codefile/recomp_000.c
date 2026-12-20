/* made-up test tree, see README.md: the constructs generated code uses */
#include "recomp.h"

void f_80003100(CPU* restrict c) {            /* checked and stack memory, compares, calls */
    GK_ENTER(0x80003100u);
    uint32_t R3 = c->r[3], R4 = c->r[4], R1 = c->r[1];
    uint32_t CR0;
    SMW32(R1 + 8, R3);
    R4 = GMR32(R3 + 4) + GMR16(R3 + 8) + GMR8(R3 + 10);
    GMW32(R3 + 12, R4);
    GMW16(R3 + 16, R4);
    GMW8(R3 + 18, R4);
    CR0 = GK_CMPSV(c, R4, 7);
    c->cr[0] = CR0;
    if (GK_UNLIKELY(gk_irq_flag)) gk_irq(c);
    c->r[3] = R4; c->r[4] = SMR32(R1 + 8);
    f_80003200(c);
    c->r[3] = (int32_t)c->r[3] / (int32_t)(c->r[4] | 1) + c->r[5] / (c->r[6] | 1);
    gk_call(c, c->r[12]);
}

void f_80003200(CPU* restrict c) {            /* floating point, paired singles */
    GK_ENTER(0x80003200u);
    double a = c->f[1].ps0, b = c->f[2].ps0;
    c->f[3].ps0 = GK_FS(GK_FMA(a, b, a));
    c->f[4].ps0 = trunc(a * b);
    c->f[3].ps1 = GK_FS(a - b) * c->f[2].ps1;
    c->f[5].ps0 = GK_U2D(gk_conv_to_double(gk_conv_to_single(GK_D2U(c->f[3].ps0))));
    SMW64(c->r[1] + 16, GK_D2U(c->f[3].ps0));
    c->r[7] = GK_CLZ(c->r[7]);
}

void f_80003300(CPU* restrict c) {            /* jump table, tail call */
    GK_ENTER(0x80003300u);
    switch (c->r[3]) {
    case 0: c->r[4] = 1; break;
    case 1: c->r[4] = 7; break;
    case 2: c->r[4] = 9; break;
    case 3: c->r[4] = 12; break;
    case 4: c->r[4] = 40; break;
    case 5: c->r[4] = 3; break;
    case 6: f_80003100(c); return;
    case 7: c->r[4] = 77; break;
    case 8: gk_mtspr(c, 1008, c->r[5]); break;
    case 9: gk_set_msr(c, c->r[5]); break;
    case 10: gk_set_fpscr(c, c->r[5]); break;
    case 11: gk_sc(c); break;
    case 12: gk_trap(c, 0x80003300u); break;
    case 13: gk_rfi(c); return;
    default: c->r[4] = 0; break;
    }
    f_80003400(c);
}

void f_80003400(CPU* restrict c) {            /* savepoint, cache ops, pipe */
    GK_ENTER(0x80003400u);
    if (GK_SAVEPOINT(c)) return;
    gk_dcbz(c, c->r[3]);
    gk_dcbi(c, c->r[3]);
    GMW32(0xCC008000u, c->r[4]);
    gc_fifo_flush();
    c->r[3] = (uint32_t)gk_get_tb(c);
    gk_idle(c);
}

void f_80003500(CPU* restrict c) { hle_fill_mem(c); }
