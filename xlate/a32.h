/* ARM (A32) instruction encoders for the on-device translator.
 * ARMv7-A, Cortex-A9: no hardware divide, VFPv3-D32 and NEON. */
#pragma once
#include <stdint.h>

enum { R0, R1, R2, R3, R4, R5, R6, R7, R8, R9, R10, R11, R12, SP, LR, PC };
enum { C_EQ, C_NE, C_CS, C_CC, C_MI, C_PL, C_VS, C_VC, C_HI, C_LS, C_GE, C_LT, C_GT, C_LE, C_AL };
enum { DP_AND, DP_EOR, DP_SUB, DP_RSB, DP_ADD, DP_ADC, DP_SBC, DP_RSC,
       DP_TST, DP_TEQ, DP_CMP, DP_CMN, DP_ORR, DP_MOV, DP_BIC, DP_MVN };
enum { SH_LSL, SH_LSR, SH_ASR, SH_ROR };

/* ARM "modified immediate": an 8-bit value rotated right by an even amount.
 * Returns the 12-bit field, or -1 if v cannot be encoded. */
static inline int a32_imm(uint32_t v) {
    for (int r = 0; r < 16; r++) {
        uint32_t x = r ? (v << (2 * r)) | (v >> (32 - 2 * r)) : v;
        if (x <= 0xFF) return (r << 8) | (int)x;
    }
    return -1;
}

#define A32_COND(c) ((uint32_t)(c) << 28)
/* data processing, register operand with immediate shift */
static inline uint32_t a32_dp_r(int cond, int op, int s, int rd, int rn, int rm, int sht, int shn) {
    return A32_COND(cond) | (uint32_t)op << 21 | (uint32_t)s << 20 | (uint32_t)rn << 16 | (uint32_t)rd << 12 |
           (uint32_t)(shn & 31) << 7 | (uint32_t)sht << 5 | (uint32_t)rm;
}
/* data processing, register operand shifted by a register */
static inline uint32_t a32_dp_rs(int cond, int op, int s, int rd, int rn, int rm, int sht, int rs) {
    return A32_COND(cond) | (uint32_t)op << 21 | (uint32_t)s << 20 | (uint32_t)rn << 16 | (uint32_t)rd << 12 |
           (uint32_t)rs << 8 | (uint32_t)sht << 5 | 0x10u | (uint32_t)rm;
}
/* data processing, encoded immediate (from a32_imm) */
static inline uint32_t a32_dp_i(int cond, int op, int s, int rd, int rn, int imm12) {
    return A32_COND(cond) | 1u << 25 | (uint32_t)op << 21 | (uint32_t)s << 20 | (uint32_t)rn << 16 |
           (uint32_t)rd << 12 | (uint32_t)imm12;
}
static inline uint32_t a32_movw(int cond, int rd, uint32_t v) {
    return A32_COND(cond) | 0x03000000u | ((v >> 12) & 0xF) << 16 | (uint32_t)rd << 12 | (v & 0xFFF);
}
static inline uint32_t a32_movt(int cond, int rd, uint32_t v) {
    return A32_COND(cond) | 0x03400000u | ((v >> 12) & 0xF) << 16 | (uint32_t)rd << 12 | (v & 0xFFF);
}
/* ldr/str (word or byte) with a 12-bit immediate offset, pre-indexed, no writeback */
static inline uint32_t a32_ldst_i(int cond, int load, int byte, int rd, int rn, int32_t off) {
    uint32_t u = off >= 0, a = (uint32_t)(off >= 0 ? off : -off);
    return A32_COND(cond) | 0x05000000u | u << 23 | (uint32_t)byte << 22 | (uint32_t)load << 20 |
           (uint32_t)rn << 16 | (uint32_t)rd << 12 | (a & 0xFFF);
}
/* ldr/str (word or byte) with a register offset */
static inline uint32_t a32_ldst_r(int cond, int load, int byte, int rd, int rn, int rm) {
    return A32_COND(cond) | 0x07800000u | (uint32_t)byte << 22 | (uint32_t)load << 20 |
           (uint32_t)rn << 16 | (uint32_t)rd << 12 | (uint32_t)rm;
}
/* ldr/str (word or byte) with a shifted register offset: [rn, rm, sht #shn] */
static inline uint32_t a32_ldst_rs(int cond, int load, int byte, int rd, int rn, int rm, int sht, int shn) {
    return a32_ldst_r(cond, load, byte, rd, rn, rm) | (uint32_t)(shn & 31) << 7 | (uint32_t)sht << 5;
}
/* halfword / signed loads: kind 0xB = h (ldrh/strh), 0xF = sh (ldrsh), 0xD = sb (ldrsb) */
static inline uint32_t a32_ldsth_r(int cond, int load, int kind, int rd, int rn, int rm) {
    return A32_COND(cond) | 0x01800000u | (uint32_t)load << 20 | (uint32_t)rn << 16 | (uint32_t)rd << 12 |
           (uint32_t)kind << 4 | (uint32_t)rm;
}
static inline uint32_t a32_ldsth_i(int cond, int load, int kind, int rd, int rn, int32_t off) {
    uint32_t u = off >= 0, a = (uint32_t)(off >= 0 ? off : -off);
    return A32_COND(cond) | 0x01400000u | u << 23 | (uint32_t)load << 20 | (uint32_t)rn << 16 |
           (uint32_t)rd << 12 | (a & 0xF0) << 4 | (uint32_t)kind << 4 | (a & 0xF);
}
static inline uint32_t a32_rev(int cond, int rd, int rm)   { return A32_COND(cond) | 0x06BF0F30u | (uint32_t)rd << 12 | (uint32_t)rm; }
static inline uint32_t a32_rev16(int cond, int rd, int rm) { return A32_COND(cond) | 0x06BF0FB0u | (uint32_t)rd << 12 | (uint32_t)rm; }
static inline uint32_t a32_revsh(int cond, int rd, int rm) { return A32_COND(cond) | 0x06FF0FB0u | (uint32_t)rd << 12 | (uint32_t)rm; }
static inline uint32_t a32_sxth(int cond, int rd, int rm)  { return A32_COND(cond) | 0x06BF0070u | (uint32_t)rd << 12 | (uint32_t)rm; }
static inline uint32_t a32_sxtb(int cond, int rd, int rm)  { return A32_COND(cond) | 0x06AF0070u | (uint32_t)rd << 12 | (uint32_t)rm; }
static inline uint32_t a32_uxth(int cond, int rd, int rm)  { return A32_COND(cond) | 0x06FF0070u | (uint32_t)rd << 12 | (uint32_t)rm; }
static inline uint32_t a32_clz(int cond, int rd, int rm)   { return A32_COND(cond) | 0x016F0F10u | (uint32_t)rd << 12 | (uint32_t)rm; }
static inline uint32_t a32_mul(int cond, int rd, int rm, int rs) {
    return A32_COND(cond) | 0x00000090u | (uint32_t)rd << 16 | (uint32_t)rs << 8 | (uint32_t)rm;
}
static inline uint32_t a32_smull(int cond, int lo, int hi, int rm, int rs) {
    return A32_COND(cond) | 0x00C00090u | (uint32_t)hi << 16 | (uint32_t)lo << 12 | (uint32_t)rs << 8 | (uint32_t)rm;
}
static inline uint32_t a32_umull(int cond, int lo, int hi, int rm, int rs) {
    return A32_COND(cond) | 0x00800090u | (uint32_t)hi << 16 | (uint32_t)lo << 12 | (uint32_t)rs << 8 | (uint32_t)rm;
}
static inline uint32_t a32_ubfx(int cond, int rd, int rn, int lsb, int width) {
    return A32_COND(cond) | 0x07E00050u | (uint32_t)(width - 1) << 16 | (uint32_t)rd << 12 | (uint32_t)lsb << 7 | (uint32_t)rn;
}
static inline uint32_t a32_bfi(int cond, int rd, int rn, int lsb, int width) {
    return A32_COND(cond) | 0x07C00010u | (uint32_t)(lsb + width - 1) << 16 | (uint32_t)rd << 12 | (uint32_t)lsb << 7 | (uint32_t)rn;
}
static inline uint32_t a32_b(int cond, int32_t words) { return A32_COND(cond) | 0x0A000000u | ((uint32_t)words & 0xFFFFFF); }
static inline uint32_t a32_bl(int cond, int32_t words) { return A32_COND(cond) | 0x0B000000u | ((uint32_t)words & 0xFFFFFF); }
static inline uint32_t a32_blx_r(int cond, int rm) { return A32_COND(cond) | 0x012FFF30u | (uint32_t)rm; }
static inline uint32_t a32_bx(int cond, int rm) { return A32_COND(cond) | 0x012FFF10u | (uint32_t)rm; }
static inline uint32_t a32_push(uint16_t regs) { return A32_COND(C_AL) | 0x092D0000u | regs; }
static inline uint32_t a32_pop(uint16_t regs) { return A32_COND(C_AL) | 0x08BD0000u | regs; }

/* ---- VFP (double precision unless noted). D registers 0-31, S registers 0-31. */
#define A32_DD(d) ((uint32_t)((d) & 15) << 12 | (uint32_t)((d) >> 4) << 22)   /* Vd:D for a D register */
#define A32_DN(n) ((uint32_t)((n) & 15) << 16 | (uint32_t)((n) >> 4) << 7)    /* Vn:N */
#define A32_DM(m) ((uint32_t)((m) & 15) | (uint32_t)((m) >> 4) << 5)          /* Vm:M */
#define A32_SD(d) ((uint32_t)((d) >> 1) << 12 | (uint32_t)((d) & 1) << 22)    /* S register: Vd, D = low bit */
#define A32_SN(n) ((uint32_t)((n) >> 1) << 16 | (uint32_t)((n) & 1) << 7)
#define A32_SM(m) ((uint32_t)((m) >> 1) | (uint32_t)((m) & 1) << 5)
/* vldr/vstr Dd, [rn, #off] (off multiple of 4, |off| <= 1020) */
static inline uint32_t a32_vldr_d(int cond, int dd, int rn, int32_t off) {
    uint32_t u = off >= 0, imm = (uint32_t)(off >= 0 ? off : -off) >> 2;
    return A32_COND(cond) | 0x0D100B00u | u << 23 | A32_DD(dd) | (uint32_t)rn << 16 | imm;
}
static inline uint32_t a32_vstr_d(int cond, int dd, int rn, int32_t off) { return a32_vldr_d(cond, dd, rn, off) & ~(1u << 20); }
static inline uint32_t a32_vmov_s_r(int cond, int sn, int rt) { return A32_COND(cond) | 0x0E000A10u | A32_SN(sn) | (uint32_t)rt << 12; }
static inline uint32_t a32_vmov_r_s(int cond, int rt, int sn) { return A32_COND(cond) | 0x0E100A10u | A32_SN(sn) | (uint32_t)rt << 12; }
static inline uint32_t a32_vmov_d_rr(int cond, int dm, int rlo, int rhi) { return A32_COND(cond) | 0x0C400B10u | (uint32_t)rhi << 16 | (uint32_t)rlo << 12 | A32_DM(dm); }
static inline uint32_t a32_vmov_rr_d(int cond, int rlo, int rhi, int dm) { return A32_COND(cond) | 0x0C500B10u | (uint32_t)rhi << 16 | (uint32_t)rlo << 12 | A32_DM(dm); }
static inline uint32_t a32_vdp(int cond, uint32_t base, int dd, int dn, int dm) { return A32_COND(cond) | base | A32_DD(dd) | A32_DN(dn) | A32_DM(dm); }
#define a32_vmul(c, d, n, m) a32_vdp(c, 0x0E200B00u, d, n, m)
#define a32_vadd(c, d, n, m) a32_vdp(c, 0x0E300B00u, d, n, m)
#define a32_vsub(c, d, n, m) a32_vdp(c, 0x0E300B40u, d, n, m)
#define a32_vdiv(c, d, n, m) a32_vdp(c, 0x0E800B00u, d, n, m)
#define a32_vmov(c, d, m)    a32_vdp(c, 0x0EB00B40u, d, 0, m)
#define a32_vabs(c, d, m)    a32_vdp(c, 0x0EB00BC0u, d, 0, m)
#define a32_vneg(c, d, m)    a32_vdp(c, 0x0EB10B40u, d, 0, m)
#define a32_vsqrt(c, d, m)   a32_vdp(c, 0x0EB10BC0u, d, 0, m)
#define a32_vcmp(c, d, m)    a32_vdp(c, 0x0EB40B40u, d, 0, m)
#define a32_vcmp0(c, d)      a32_vdp(c, 0x0EB50B40u, d, 0, 0)
/* vcvt.f64.f32 Dd, Sm / vcvt.f32.f64 Sd, Dm / vcvt.s32.f64 Sd, Dm (round toward zero) */
static inline uint32_t a32_vcvt_d_s(int cond, int dd, int sm) { return A32_COND(cond) | 0x0EB70AC0u | A32_DD(dd) | A32_SM(sm); }
static inline uint32_t a32_vcvt_s_d(int cond, int sd, int dm) { return A32_COND(cond) | 0x0EB70BC0u | A32_SD(sd) | A32_DM(dm); }
static inline uint32_t a32_vcvt_s32_d(int cond, int sd, int dm) { return A32_COND(cond) | 0x0EBD0BC0u | A32_SD(sd) | A32_DM(dm); }
static inline uint32_t a32_vmrs_apsr(int cond) { return A32_COND(cond) | 0x0EF1FA10u; }
/* vpush/vpop {d(first)..d(first+n-1)} (n <= 16) */
static inline uint32_t a32_vpush(int first, int n) { return 0xED2D0B00u | A32_DD(first) | (uint32_t)(2 * n); }
static inline uint32_t a32_vpop(int first, int n) { return 0xECBD0B00u | A32_DD(first) | (uint32_t)(2 * n); }
/* vmov.f64 Dd, #imm (VFP modified immediate; 0x70 = 1.0) */
static inline uint32_t a32_vmov_imm(int cond, int dd, int imm8) { return A32_COND(cond) | 0x0EB00B00u | A32_DD(dd) | (uint32_t)(imm8 >> 4) << 16 | (uint32_t)(imm8 & 15); }
