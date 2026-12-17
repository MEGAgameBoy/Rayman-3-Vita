/* Gekko (PowerPC 750CL) instruction decoder for the on-device translator.
 * A C port of tools/gekkorecomp/ppc.py: same mnemonics, same fields. */
#pragma once
#include <stdint.h>

#define PPC_OPS(X) \
    X(illegal) X(b) X(bc) X(bclr) X(bcctr) X(mcrf) X(rfi) X(isync) \
    X(crnor) X(crandc) X(crxor) X(crnand) X(crand) X(creqv) X(crorc) X(cror) \
    X(addi) X(addis) X(mulli) X(subfic) X(addic) X(cmpli) X(cmpi) X(twi) X(sc) \
    X(ori) X(oris) X(xori) X(xoris) X(andi) X(andis) X(rlwimi) X(rlwinm) X(rlwnm) \
    X(lwz) X(lwzu) X(lbz) X(lbzu) X(stw) X(stwu) X(stb) X(stbu) X(lhz) X(lhzu) \
    X(lha) X(lhau) X(sth) X(sthu) X(lmw) X(stmw) X(lfs) X(lfsu) X(lfd) X(lfdu) \
    X(stfs) X(stfsu) X(stfd) X(stfdu) X(psq_l) X(psq_lu) X(psq_st) X(psq_stu) \
    X(subfc) X(addc) X(mulhwu) X(subf) X(mulhw) X(neg) X(subfe) X(adde) X(subfze) \
    X(addze) X(subfme) X(addme) X(mullw) X(add) X(divwu) X(divw) \
    X(cmp) X(tw) X(mfcr) X(lwarx) X(lwzx) X(slw) X(cntlzw) X(and) X(cmpl) X(dcbst) \
    X(lwzux) X(andc) X(mfmsr) X(dcbf) X(lbzx) X(lbzux) X(nor) X(mtcrf) X(mtmsr) \
    X(stwcx) X(stwx) X(stwux) X(mtsr) X(stbx) X(mtsrin) X(dcbtst) X(stbux) X(dcbt) \
    X(lhzx) X(eqv) X(tlbie) X(eciwx) X(lhzux) X(xor) X(mfspr) X(lhax) X(tlbia) \
    X(mftb) X(lhaux) X(sthx) X(orc) X(ecowx) X(sthux) X(or) X(mtspr) X(dcbi) X(nand) \
    X(mcrxr) X(lswx) X(lwbrx) X(lfsx) X(srw) X(tlbsync) X(lfsux) X(mfsr) X(lswi) \
    X(sync) X(lfdx) X(lfdux) X(mfsrin) X(stswx) X(stwbrx) X(stfsx) X(stfsux) X(stswi) \
    X(stfdx) X(stfdux) X(lhbrx) X(sraw) X(srawi) X(eieio) X(sthbrx) X(extsh) X(extsb) \
    X(tlbld) X(icbi) X(stfiwx) X(tlbli) X(dcbz) \
    X(fdivs) X(fsubs) X(fadds) X(fsqrts) X(fres) X(fmuls) X(fmsubs) X(fmadds) \
    X(fnmsubs) X(fnmadds) X(fdiv) X(fsub) X(fadd) X(fsqrt) X(fsel) X(fmul) X(frsqrte) \
    X(fmsub) X(fmadd) X(fnmsub) X(fnmadd) X(fcmpu) X(frsp) X(fctiw) X(fctiwz) X(fcmpo) \
    X(mtfsb1) X(fneg) X(mcrfs) X(mtfsb0) X(fmr) X(mtfsfi) X(fnabs) X(fabs) X(mffs) X(mtfsf) \
    X(ps_sum0) X(ps_sum1) X(ps_muls0) X(ps_muls1) X(ps_madds0) X(ps_madds1) X(ps_div) \
    X(ps_sub) X(ps_add) X(ps_sel) X(ps_res) X(ps_mul) X(ps_rsqrte) X(ps_msub) X(ps_madd) \
    X(ps_nmsub) X(ps_nmadd) X(ps_cmpu0) X(ps_cmpo0) X(ps_neg) X(ps_cmpu1) X(ps_mr) \
    X(ps_cmpo1) X(ps_nabs) X(ps_abs) X(ps_merge00) X(ps_merge01) X(ps_merge10) \
    X(ps_merge11) X(dcbz_l) X(psq_lx) X(psq_stx) X(psq_lux) X(psq_stux)

enum ppc_op {
#define PPC_ENUM(n) OP_##n,
    PPC_OPS(PPC_ENUM)
#undef PPC_ENUM
    OP_COUNT
};

typedef struct {
    uint32_t addr, word;
    uint16_t op;              /* enum ppc_op */
    uint8_t  rc, oe;
    uint8_t  d, a, b, c;      /* d doubles as s (source) for logical/store forms */
    int32_t  imm;             /* sign- or zero-extended as the op defines */
    uint8_t  sh, mb, me;
    uint8_t  crfd, crfs, l;
    uint8_t  bo, bi, lk, aa;
    uint8_t  bt, ba, bb;
    uint8_t  w, i, nb, to;
    uint8_t  crm, fm;
    uint16_t spr;
    uint32_t target;          /* branch target (b, bc) */
} ppc_insn;

void ppc_decode(uint32_t word, uint32_t addr, ppc_insn *out);
const char *ppc_op_name(int op);
static inline int ppc_bo_always(int bo) { return (bo & 0x14) == 0x14; }
