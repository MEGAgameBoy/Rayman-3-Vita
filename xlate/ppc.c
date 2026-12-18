/* Gekko instruction decoder (C port of tools/gekkorecomp/ppc.py). */
#include "ppc.h"
#include <string.h>

static const char *const k_names[OP_COUNT] = {
#define PPC_NAME(n) #n,
    PPC_OPS(PPC_NAME)
#undef PPC_NAME
};
const char *ppc_op_name(int op) { return op >= 0 && op < OP_COUNT ? k_names[op] : "?"; }

static inline int32_t sext(uint32_t v, int bits) { uint32_t m = 1u << (bits - 1); return (int32_t)((v ^ m) - m); }

typedef struct { uint16_t xo, op; } xo_ent;

static const xo_ent k_xo31_arith[] = {
    {8, OP_subfc}, {10, OP_addc}, {11, OP_mulhwu}, {40, OP_subf}, {75, OP_mulhw}, {104, OP_neg},
    {136, OP_subfe}, {138, OP_adde}, {200, OP_subfze}, {202, OP_addze}, {232, OP_subfme},
    {234, OP_addme}, {235, OP_mullw}, {266, OP_add}, {459, OP_divwu}, {491, OP_divw}, {0, 0}};
static const xo_ent k_xo31[] = {
    {0, OP_cmp}, {4, OP_tw}, {19, OP_mfcr}, {20, OP_lwarx}, {23, OP_lwzx}, {24, OP_slw},
    {26, OP_cntlzw}, {28, OP_and}, {32, OP_cmpl}, {54, OP_dcbst}, {55, OP_lwzux}, {60, OP_andc},
    {83, OP_mfmsr}, {86, OP_dcbf}, {87, OP_lbzx}, {119, OP_lbzux}, {124, OP_nor}, {144, OP_mtcrf},
    {146, OP_mtmsr}, {150, OP_stwcx}, {151, OP_stwx}, {183, OP_stwux}, {210, OP_mtsr},
    {215, OP_stbx}, {242, OP_mtsrin}, {246, OP_dcbtst}, {247, OP_stbux}, {278, OP_dcbt},
    {279, OP_lhzx}, {284, OP_eqv}, {306, OP_tlbie}, {310, OP_eciwx}, {311, OP_lhzux},
    {316, OP_xor}, {339, OP_mfspr}, {343, OP_lhax}, {370, OP_tlbia}, {371, OP_mftb},
    {375, OP_lhaux}, {407, OP_sthx}, {412, OP_orc}, {438, OP_ecowx}, {439, OP_sthux},
    {444, OP_or}, {467, OP_mtspr}, {470, OP_dcbi}, {476, OP_nand}, {512, OP_mcrxr},
    {533, OP_lswx}, {534, OP_lwbrx}, {535, OP_lfsx}, {536, OP_srw}, {566, OP_tlbsync},
    {567, OP_lfsux}, {595, OP_mfsr}, {597, OP_lswi}, {598, OP_sync}, {599, OP_lfdx},
    {631, OP_lfdux}, {659, OP_mfsrin}, {661, OP_stswx}, {662, OP_stwbrx}, {663, OP_stfsx},
    {695, OP_stfsux}, {725, OP_stswi}, {727, OP_stfdx}, {759, OP_stfdux}, {790, OP_lhbrx},
    {792, OP_sraw}, {824, OP_srawi}, {854, OP_eieio}, {918, OP_sthbrx}, {922, OP_extsh},
    {954, OP_extsb}, {978, OP_tlbld}, {982, OP_icbi}, {983, OP_stfiwx}, {1010, OP_tlbli},
    {1014, OP_dcbz}, {0, 0}};
static const xo_ent k_xo19[] = {
    {0, OP_mcrf}, {16, OP_bclr}, {50, OP_rfi}, {33, OP_crnor}, {129, OP_crandc}, {150, OP_isync},
    {193, OP_crxor}, {225, OP_crnand}, {257, OP_crand}, {289, OP_creqv}, {417, OP_crorc},
    {449, OP_cror}, {528, OP_bcctr}, {0, 0}};
static const xo_ent k_a59[] = {
    {18, OP_fdivs}, {20, OP_fsubs}, {21, OP_fadds}, {22, OP_fsqrts}, {24, OP_fres},
    {25, OP_fmuls}, {28, OP_fmsubs}, {29, OP_fmadds}, {30, OP_fnmsubs}, {31, OP_fnmadds}, {0, 0}};
static const xo_ent k_a63[] = {
    {18, OP_fdiv}, {20, OP_fsub}, {21, OP_fadd}, {22, OP_fsqrt}, {23, OP_fsel},
    {25, OP_fmul}, {26, OP_frsqrte}, {28, OP_fmsub}, {29, OP_fmadd}, {30, OP_fnmsub},
    {31, OP_fnmadd}, {0, 0}};
static const xo_ent k_x63[] = {
    {0, OP_fcmpu}, {12, OP_frsp}, {14, OP_fctiw}, {15, OP_fctiwz}, {32, OP_fcmpo},
    {38, OP_mtfsb1}, {40, OP_fneg}, {64, OP_mcrfs}, {70, OP_mtfsb0}, {72, OP_fmr},
    {134, OP_mtfsfi}, {136, OP_fnabs}, {264, OP_fabs}, {583, OP_mffs}, {711, OP_mtfsf}, {0, 0}};
static const xo_ent k_a4[] = {
    {10, OP_ps_sum0}, {11, OP_ps_sum1}, {12, OP_ps_muls0}, {13, OP_ps_muls1},
    {14, OP_ps_madds0}, {15, OP_ps_madds1}, {18, OP_ps_div}, {20, OP_ps_sub},
    {21, OP_ps_add}, {23, OP_ps_sel}, {24, OP_ps_res}, {25, OP_ps_mul},
    {26, OP_ps_rsqrte}, {28, OP_ps_msub}, {29, OP_ps_madd}, {30, OP_ps_nmsub},
    {31, OP_ps_nmadd}, {0, 0}};
static const xo_ent k_x4[] = {
    {0, OP_ps_cmpu0}, {32, OP_ps_cmpo0}, {40, OP_ps_neg}, {64, OP_ps_cmpu1},
    {72, OP_ps_mr}, {96, OP_ps_cmpo1}, {136, OP_ps_nabs}, {264, OP_ps_abs},
    {528, OP_ps_merge00}, {560, OP_ps_merge01}, {592, OP_ps_merge10},
    {624, OP_ps_merge11}, {1014, OP_dcbz_l}, {0, 0}};
static const xo_ent k_x4q[] = {{6, OP_psq_lx}, {7, OP_psq_stx}, {38, OP_psq_lux}, {39, OP_psq_stux}, {0, 0}};

/* xo -> op through a direct map built on first use (the decoder runs on
 * every instruction several times at boot) */
static int lookup(const xo_ent *t, unsigned xo) {
    static struct { const xo_ent *t; uint16_t map[1024]; } maps[12];
    static int nmaps;
    if (xo >= 1024) { for (; t->op; t++) if (t->xo == xo) return t->op; return 0; }
    for (int k = 0; k < nmaps; k++) if (maps[k].t == t) return maps[k].map[xo];
    if (nmaps == (int)(sizeof maps / sizeof maps[0])) { for (; t->op; t++) if (t->xo == xo) return t->op; return 0; }
    int k = nmaps;
    memset(maps[k].map, 0, sizeof maps[k].map);
    for (const xo_ent *e = t; e->op; e++) if (e->xo < 1024 && !maps[k].map[e->xo]) maps[k].map[e->xo] = e->op;
    maps[k].t = t;
    nmaps = k + 1;
    return maps[k].map[xo];
}

void ppc_decode(uint32_t w, uint32_t addr, ppc_insn *o) {
    memset(o, 0, sizeof *o);
    o->addr = addr; o->word = w;
    unsigned opcd = w >> 26, D = (w >> 21) & 31, A = (w >> 16) & 31, B = (w >> 11) & 31, C = (w >> 6) & 31;
    int rc = w & 1;
    int32_t simm = sext(w & 0xFFFF, 16);
    uint32_t uimm = w & 0xFFFF;
    o->d = D; o->a = A; o->b = B; o->c = C;
    int op = OP_illegal;

    switch (opcd) {
    case 18: {
        int32_t li = sext(w & 0x03FFFFFC, 26);
        o->aa = (w >> 1) & 1; o->lk = w & 1;
        o->target = o->aa ? (uint32_t)li : addr + (uint32_t)li;
        op = OP_b; break;
    }
    case 16: {
        int32_t bd = sext(w & 0xFFFC, 16);
        o->aa = (w >> 1) & 1; o->lk = w & 1; o->bo = D; o->bi = A;
        o->target = o->aa ? (uint32_t)bd : addr + (uint32_t)bd;
        op = OP_bc; break;
    }
    case 19: {
        unsigned xo = (w >> 1) & 0x3FF;
        op = lookup(k_xo19, xo);
        if (op == OP_bclr || op == OP_bcctr) { o->bo = D; o->bi = A; o->lk = w & 1; }
        else if (op == OP_mcrf) { o->crfd = D >> 2; o->crfs = A >> 2; }
        else if (op && op != OP_rfi && op != OP_isync) { o->bt = D; o->ba = A; o->bb = B; }
        if (!op) op = OP_illegal;
        break;
    }
    case 14: op = OP_addi; o->imm = simm; break;
    case 15: op = OP_addis; o->imm = simm; break;
    case 7: op = OP_mulli; o->imm = simm; break;
    case 8: op = OP_subfic; o->imm = simm; break;
    case 12: op = OP_addic; o->imm = simm; break;
    case 13: op = OP_addic; o->imm = simm; o->rc = 1; break;
    case 10: op = OP_cmpli; o->crfd = D >> 2; o->l = D & 1; o->imm = (int32_t)uimm; break;
    case 11: op = OP_cmpi; o->crfd = D >> 2; o->l = D & 1; o->imm = simm; break;
    case 3: op = OP_twi; o->to = D; o->imm = simm; break;
    case 17: op = OP_sc; break;
    case 24: op = OP_ori; o->imm = (int32_t)uimm; break;
    case 25: op = OP_oris; o->imm = (int32_t)uimm; break;
    case 26: op = OP_xori; o->imm = (int32_t)uimm; break;
    case 27: op = OP_xoris; o->imm = (int32_t)uimm; break;
    case 28: op = OP_andi; o->imm = (int32_t)uimm; o->rc = 1; break;
    case 29: op = OP_andis; o->imm = (int32_t)uimm; o->rc = 1; break;
    case 20: op = OP_rlwimi; o->rc = rc; o->sh = B; o->mb = C; o->me = (w >> 1) & 31; break;
    case 21: op = OP_rlwinm; o->rc = rc; o->sh = B; o->mb = C; o->me = (w >> 1) & 31; break;
    case 23: op = OP_rlwnm; o->rc = rc; o->mb = C; o->me = (w >> 1) & 31; break;
    case 32: op = OP_lwz; break;   case 33: op = OP_lwzu; break;
    case 34: op = OP_lbz; break;   case 35: op = OP_lbzu; break;
    case 36: op = OP_stw; break;   case 37: op = OP_stwu; break;
    case 38: op = OP_stb; break;   case 39: op = OP_stbu; break;
    case 40: op = OP_lhz; break;   case 41: op = OP_lhzu; break;
    case 42: op = OP_lha; break;   case 43: op = OP_lhau; break;
    case 44: op = OP_sth; break;   case 45: op = OP_sthu; break;
    case 46: op = OP_lmw; break;   case 47: op = OP_stmw; break;
    case 48: op = OP_lfs; break;   case 49: op = OP_lfsu; break;
    case 50: op = OP_lfd; break;   case 51: op = OP_lfdu; break;
    case 52: op = OP_stfs; break;  case 53: op = OP_stfsu; break;
    case 54: op = OP_stfd; break;  case 55: op = OP_stfdu; break;
    case 56: case 57: case 60: case 61:
        op = opcd == 56 ? OP_psq_l : opcd == 57 ? OP_psq_lu : opcd == 60 ? OP_psq_st : OP_psq_stu;
        o->w = (w >> 15) & 1; o->i = (w >> 12) & 7; o->imm = sext(w & 0xFFF, 12);
        break;
    case 31: {
        unsigned xo = (w >> 1) & 0x3FF;
        int ar = lookup(k_xo31_arith, xo & 0x1FF);
        if (ar) { op = ar; o->rc = rc; o->oe = (xo & 0x200) != 0; break; }
        op = lookup(k_xo31, xo);
        if (!op) { op = OP_illegal; break; }
        switch (op) {
        case OP_cmp: case OP_cmpl: o->crfd = D >> 2; o->l = D & 1; break;
        case OP_mfspr: case OP_mtspr: case OP_mftb: o->spr = (uint16_t)(A | (B << 5)); break;
        case OP_mtcrf: o->crm = (w >> 12) & 0xFF; break;
        case OP_mcrxr: o->crfd = D >> 2; break;
        case OP_srawi: o->rc = rc; o->sh = B; break;
        case OP_mtsr: case OP_mfsr: o->a = A & 15; break;
        case OP_lswi: case OP_stswi: o->nb = B; break;
        case OP_stwcx: o->rc = 1; break;
        case OP_and: case OP_andc: case OP_or: case OP_orc: case OP_xor: case OP_nand: case OP_nor:
        case OP_eqv: case OP_slw: case OP_srw: case OP_sraw: case OP_cntlzw: case OP_extsb: case OP_extsh:
            o->rc = rc; break;
        default: break;
        }
        break;
    }
    case 59: {
        op = lookup(k_a59, (w >> 1) & 31);
        if (op) o->rc = rc; else op = OP_illegal;
        break;
    }
    case 63: {
        unsigned xo5 = (w >> 1) & 31, xo10 = (w >> 1) & 0x3FF;
        if (xo5 >= 18 && (op = lookup(k_a63, xo5))) { o->rc = rc; break; }
        op = lookup(k_x63, xo10);
        if (!op) { op = OP_illegal; break; }
        switch (op) {
        case OP_fcmpu: case OP_fcmpo: o->crfd = D >> 2; break;
        case OP_mcrfs: o->crfd = D >> 2; o->crfs = A >> 2; break;
        case OP_mtfsf: o->rc = rc; o->fm = (w >> 17) & 0xFF; break;
        case OP_mtfsfi: o->rc = rc; o->crfd = D >> 2; o->imm = (w >> 12) & 15; break;
        case OP_mtfsb0: case OP_mtfsb1: o->rc = rc; o->bt = D; break;
        default: o->rc = rc; break;
        }
        break;
    }
    case 4: {
        unsigned xo6 = (w >> 1) & 0x3F, xo5 = (w >> 1) & 31, xo10 = (w >> 1) & 0x3FF;
        if ((op = lookup(k_x4q, xo6))) { o->w = (w >> 10) & 1; o->i = (w >> 7) & 7; break; }
        if ((op = lookup(k_a4, xo5))) { o->rc = rc; break; }
        op = lookup(k_x4, xo10);
        if (!op) { op = OP_illegal; break; }
        if (op == OP_ps_cmpu0 || op == OP_ps_cmpo0 || op == OP_ps_cmpu1 || op == OP_ps_cmpo1) o->crfd = D >> 2;
        else o->rc = rc;
        break;
    }
    default: break;
    }
    if (op >= OP_lwz && op <= OP_stfdu) o->imm = simm;
    o->op = (uint16_t)op;
}
