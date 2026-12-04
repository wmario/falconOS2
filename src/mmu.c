/*
 * mmu.c - 68030 PMMU setup: single address space, identity mapping,
 * separate supervisor and user translation trees.
 *
 * Translation control (TC):
 *   SRE=1 (supervisor accesses use SRP, user accesses use CRP),
 *   page size 8 KiB, IS=0, TIA=8, TIB=6, TIC=5  (13+8+6+5 = 32 bits)
 *   level A: 256 entries x 16 MiB
 *   level B:  64 entries x 256 KiB  (early-termination page descriptors)
 *   level C:  32 entries x 8 KiB    (only where page granularity is needed)
 *
 * Supervisor tree (SRP): maps everything the kernel and TOS may touch.
 * User tree (CRP): maps only the pages explicitly granted with
 * mmu_user_map(); everything else faults in user mode.
 *
 * The I/O area 0xFF000000-0xFFFFFFFF is covered by TT0 for supervisor
 * function codes only (cache inhibited, no ATC entry). User accesses to it
 * go through the user tree, where it is invalid.
 *
 * Logical == physical everywhere: the logically-indexed 68030 caches stay
 * valid across task switches and DMA addresses need no translation.
 * The 68030 ATC tags entries with the function code, so supervisor and user
 * translations of the same address coexist.
 */
#include "kernel.h"

#define TC_VALUE      0x82D08650u   /* E, SRE, PS=8K, IS=0, TIA=8 TIB=6 TIC=5 */
#define TT0_IO        0xFF008543u   /* 0xFFxxxxxx, E, CI, RWM, FC 4-7 only */
#define RP_UPPER      0x80000002u   /* no limit, short table descriptors */

#define DT_INVALID    0u
#define DT_PAGE       1u
#define DT_TABLE      2u
#define D_WP          0x04u
#define D_CI          0x40u

#define LA_ENTRIES    256
#define LB_ENTRIES    64
#define LC_ENTRIES    32
#define LB_SHIFT      18            /* 256 KiB */
#define LC_SHIFT      13            /* 8 KiB */
#define PAGE          (1u << LC_SHIFT)
#define TT_TABLES     (TTRAM_MAX >> 24)
#define LC_POOL       8

#define POOL_LONGS    (2 * LA_ENTRIES + (2 + TT_TABLES) * LB_ENTRIES + \
                       LC_POOL * LC_ENTRIES)

/* +4 longs of slack: tables must be 16-byte aligned, and the PRG loader
 * only guarantees an even load address, so alignment is done at runtime.
 * All table sizes are multiples of 16 bytes, so carving keeps alignment. */
static uint32_t pool_raw[POOL_LONGS + 4];
static uint32_t *lc_next, *lc_end;
static uint32_t *s_lb0, *u_lb0;
static uint32_t crp[2], srp[2];

void mmu_save_state(struct mmu_state *s)
{
    s->tc = mmu_get_tc();
    mmu_get_crp(s->crp);
    mmu_get_srp(s->srp);
    s->tt0 = mmu_get_tt0();
    s->tt1 = mmu_get_tt1();
}

void mmu_restore_state(const struct mmu_state *s)
{
    uint16_t sr = irq_save();
    int crp_ok = (s->crp[0] & 3u) != DT_INVALID;
    int srp_ok = (s->srp[0] & 3u) != DT_INVALID;

    mmu_set_tc(0);
    mmu_set_tt0(s->tt0);
    mmu_set_tt1(s->tt1);
    /* Loading a root pointer with DT=0 raises an MMU configuration
     * exception, so only reload the ones that were valid. */
    if (crp_ok)
        mmu_set_crp(s->crp);
    if (srp_ok)
        mmu_set_srp(s->srp);
    if (!(s->tc & 0x80000000u) ||
        (crp_ok && (srp_ok || !(s->tc & 0x02000000u))))
        mmu_set_tc(s->tc);
    mmu_flush();
    set_cacr(get_cacr() | CACR_CI | CACR_CD);
    irq_restore(sr);
}

/* Return the level-C table covering addr, splitting the level-B entry
 * (an early-termination page or an invalid entry) on first use. */
static uint32_t *lc_get(uint32_t *lb0, uint32_t addr)
{
    uint32_t blk = (addr >> LB_SHIFT) & (LB_ENTRIES - 1);
    uint32_t d = lb0[blk], i;
    uint32_t *lc;

    if ((d & 3u) == DT_TABLE)
        return (uint32_t *)(d & ~0xFu);
    if (lc_next + LC_ENTRIES > lc_end)
        return NULL;
    lc = lc_next;
    lc_next += LC_ENTRIES;
    for (i = 0; i < LC_ENTRIES; i++)
        lc[i] = (d & 3u) == DT_PAGE
              ? ((d & ~0xFFu) + (i << LC_SHIFT)) | (d & (D_CI | D_WP | 3u))
              : DT_INVALID;
    lb0[blk] = (uint32_t)lc | DT_TABLE;
    return lc;
}

/* Map every 8 KiB page overlapping [start, end) with the given flags.
 * Only the first 16 MiB (ST-RAM) is supported. */
static int map_pages(uint32_t *lb0, uint32_t start, uint32_t end, uint32_t flags)
{
    if (end <= start || end > 0x01000000u)
        return -1;
    for (uint32_t p = start & ~(PAGE - 1); p < end; p += PAGE) {
        uint32_t *lc = lc_get(lb0, p);
        if (!lc)
            return -1;
        lc[(p >> LC_SHIFT) & (LC_ENTRIES - 1)] = p | flags | DT_PAGE;
    }
    return 0;
}

void mmu_build(uint32_t phystop, uint32_t ttram_size)
{
    uint32_t *pool = (uint32_t *)(((uint32_t)pool_raw + 15u) & ~15u);
    uint32_t *s_la = pool;
    uint32_t *u_la = s_la + LA_ENTRIES;
    uint32_t *lbtt;
    uint32_t i;

    s_lb0 = u_la + LA_ENTRIES;
    u_lb0 = s_lb0 + LB_ENTRIES;
    lbtt = u_lb0 + LB_ENTRIES;
    lc_next = lbtt + TT_TABLES * LB_ENTRIES;
    lc_end = lc_next + LC_POOL * LC_ENTRIES;

    phystop = (phystop + (1u << LB_SHIFT) - 1) & ~((1u << LB_SHIFT) - 1);

    for (i = 0; i < LA_ENTRIES; i++)
        s_la[i] = u_la[i] = DT_INVALID;

    /* Supervisor, 0x00000000-0x00FFFFFF: ST-RAM, ROM, 24-bit I/O alias. */
    for (i = 0; i < LB_ENTRIES; i++) {
        uint32_t a = i << LB_SHIFT;
        if (a < phystop)
            s_lb0[i] = a | DT_PAGE;                 /* ST-RAM */
        else if (a >= 0x00E00000u && a < 0x00F00000u)
            s_lb0[i] = a | D_WP | DT_PAGE;          /* TOS ROM, read-only */
        else if (a >= 0x00F00000u)
            s_lb0[i] = a | D_CI | DT_PAGE;          /* cartridge, I/O */
        else
            s_lb0[i] = DT_INVALID;                  /* hole: bus error */
        u_lb0[i] = DT_INVALID;
    }
    s_la[0] = (uint32_t)s_lb0 | DT_TABLE;
    u_la[0] = (uint32_t)u_lb0 | DT_TABLE;

    /* Supervisor, Fast RAM: one level-B table per 16 MiB chunk. */
    for (uint32_t c = 0; c * (1u << 24) < ttram_size; c++) {
        uint32_t *lb = lbtt + c * LB_ENTRIES;
        for (i = 0; i < LB_ENTRIES; i++) {
            uint32_t rel = (c << 24) + (i << LB_SHIFT);
            lb[i] = rel < ttram_size ? (TTRAM_BASE + rel) | DT_PAGE : DT_INVALID;
        }
        s_la[1 + c] = (uint32_t)lb | DT_TABLE;
    }

    /* Supervisor, top 16 MiB (I/O): normally hit by TT0 first. */
    s_la[LA_ENTRIES - 1] = 0xFF000000u | D_CI | DT_PAGE;

    srp[0] = crp[0] = RP_UPPER;
    srp[1] = (uint32_t)s_la;
    crp[1] = (uint32_t)u_la;
}

int mmu_kernel_protect(uint32_t start, uint32_t end)
{
    return map_pages(s_lb0, start, end, D_WP);
}

int mmu_user_map(uint32_t start, uint32_t end, int writable)
{
    return map_pages(u_lb0, start, end, writable ? 0u : D_WP);
}

void mmu_install(void)
{
    uint16_t sr = irq_save();

    mmu_set_tc(0);
    mmu_set_tt0(TT0_IO);
    mmu_set_tt1(0);
    mmu_set_srp(srp);
    mmu_set_crp(crp);
    mmu_set_tc(TC_VALUE);
    mmu_flush();
    set_cacr(get_cacr() | CACR_CI | CACR_CD);
    irq_restore(sr);
}
