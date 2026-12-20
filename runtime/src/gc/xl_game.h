/* A game's translator config (R3V_XLATE), generated from config/<game>.toml
 * by tools/xl_gamecfg.py: addresses and names only, nothing from the game. */
#pragma once
#include <stdint.h>

#define XL_MAX_RELS 4

typedef struct { uint32_t addr; const char *name; } xl_hook_cfg;   /* name[@abi|@orig] */

typedef struct {
    const char *game_id, *dol_sha1;
    const xl_hook_cfg *hooks; int nhooks;
    const uint32_t *savepoints; int nsavepoints;
    const uint32_t *functions; int nfunctions;
    const uint32_t *not_functions; int nnot_functions;
    const uint32_t *jt; int njt;            /* bctr, n, n targets, ... */
    /* [speedups]: only with the exact REL module they were made for */
    const char *sp_rel_sha1; uint32_t sp_rel_base;
    const xl_hook_cfg *sp_hooks; int nsp_hooks;
    const uint32_t (*unchecked)[2]; int nunchecked;
    /* [layout] hot: functions to place first, most used first (code layout only) */
    const uint32_t *hot; int nhot;
} xl_game_cfg;

extern const xl_game_cfg xl_cfg;

void xl_boot_prepare(void);
int xl_boot_rels(uint32_t fst_addr);
int xl_boot_translate(uint32_t dol_off);
/* the game code file made on a PC (xl_module.c): 1 when loaded */
int xl_module_load(void);
