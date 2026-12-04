/*
 * mmu.c - 68030 PMMU setup: single address space, identity mapping,
 * one supervisor tree and one user tree per address space (task or
 * group of threads).
 *
 * Translation control (TC):
 *   SRE=1 (supervisor accesses use SRP, user accesses use CRP),
 *   page size 8 KiB, IS=0, TIA=8, TIB=6, TIC=5  (13+8+6+5 = 32 bits)
 *   level A: 256 entries x 16 MiB
 *   level B:  64 entries x 256 KiB  (early-termination page descriptors)
 *   level C:  32 entries x 8 KiB    (only where page granularity is needed)
 *
 * Supervisor tree (SRP): maps everything the kernel and TOS may touch.
 *
 * User trees (CRP, one per task): the root pointer uses an upper LIMIT of 0,
 * so only level-A index 0 (the first 16 MiB) is reachable and the level-A
 * table of a user tree is a single descriptor. Every user tree holds the
 * shared user ranges (mmu_user_share) plus its own private pages
 * (mmu_utree_map). Anything else faults in user mode.
 *
 * The I/O area 0xFF000000-0xFFFFFFFF is covered by TT0 for supervisor
 * function codes only (cache inhibited, no ATC entry).
 *
 * Logical == physical everywhere: DMA addresses need no translation, and a
 * tree switch never changes what an address means, only who may use it.
 */
#include "kernel.h"

#define TC_VALUE      0x82D08650u   /* E, SRE, PS=8K, IS=0, TIA=8 TIB=6 TIC=5 */
#define TT0_IO        0xFF008543u   /* 0xFFxxxxxx, E, CI, RWM, FC 4-7 only */
#define RP_NOLIMIT    0x80000002u   /* lower limit 0: all level-A indices */
#define RP_LIMIT0     0x00000002u   /* upper limit 0: level-A index 0 only */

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
#define MAX_SHARED    4

/* Supervisor tree + up to MAX_UTREES user trees (4-long level A, one
 * level-B table each) + a pool of level-C tables. */
#define POOL_LONGS    (LA_ENTRIES + (1 + TT_TABLES) * LB_ENTRIES + \
                       MAX_UTREES * (4 + LB_ENTRIES) + 4 + \
                       LC_POOL * LC_ENTRIES)

/* +4 longs of slack: tables must be 16-byte aligned, and the PRG loader
 * only guarantees an even load address, so alignment is done at runtime.
 * Every allocation is a multiple of 4 longs, so carving keeps alignment. */
static uint32_t pool_raw[POOL_LONGS + 4];
static uint32_t *pool_next, *pool_end;
static uint32_t *s_lb0;
static uint32_t srp[2];
static struct utree null_tree;

static struct {
    uint32_t start, end;
    int writable;
} shared[MAX_SHARED];
static int n_shared;

/* Root pointer of the user tree currently loaded in CRP (used by start.S). */
uint32_t *mmu_cur_root;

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

static uint32_t *pool_alloc(uint32_t nlongs)
{
    uint32_t *p = pool_next;

    if (pool_next + nlongs > pool_end)
        return NULL;
    pool_next += nlongs;
    return p;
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
    lc = pool_alloc(LC_ENTRIES);
    if (!lc)
        return NULL;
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

static int utree_alloc(struct utree *t)
{
    t->la = pool_alloc(4);
    t->lb0 = pool_alloc(LB_ENTRIES);
    if (!t->la || !t->lb0)
        return -1;
    for (int i = 0; i < 4; i++)
        t->la[i] = DT_INVALID;
    for (int i = 0; i < LB_ENTRIES; i++)
        t->lb0[i] = DT_INVALID;
    t->root[0] = RP_LIMIT0;
    t->root[1] = (uint32_t)t->la;
    return 0;
}

int mmu_build(uint32_t phystop, uint32_t ttram_size)
{
    uint32_t *s_la, *lbtt;
    uint32_t i;

    pool_next = (uint32_t *)(((uint32_t)pool_raw + 15u) & ~15u);
    pool_end = pool_next + POOL_LONGS;
    n_shared = 0;

    s_la = pool_alloc(LA_ENTRIES);
    s_lb0 = pool_alloc(LB_ENTRIES);
    lbtt = pool_alloc(TT_TABLES * LB_ENTRIES);

    phystop = (phystop + (1u << LB_SHIFT) - 1) & ~((1u << LB_SHIFT) - 1);

    for (i = 0; i < LA_ENTRIES; i++)
        s_la[i] = DT_INVALID;

    /* 0x00000000-0x00FFFFFF: ST-RAM, ROM, 24-bit I/O alias. */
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
    }
    s_la[0] = (uint32_t)s_lb0 | DT_TABLE;

    /* Fast RAM: one level-B table per 16 MiB chunk. */
    for (uint32_t c = 0; c * (1u << 24) < ttram_size; c++) {
        uint32_t *lb = lbtt + c * LB_ENTRIES;
        for (i = 0; i < LB_ENTRIES; i++) {
            uint32_t rel = (c << 24) + (i << LB_SHIFT);
            lb[i] = rel < ttram_size ? (TTRAM_BASE + rel) | DT_PAGE : DT_INVALID;
        }
        s_la[1 + c] = (uint32_t)lb | DT_TABLE;
    }

    /* Top 16 MiB (I/O): normally hit by TT0 first. */
    s_la[LA_ENTRIES - 1] = 0xFF000000u | D_CI | DT_PAGE;

    srp[0] = RP_NOLIMIT;
    srp[1] = (uint32_t)s_la;

    /* Empty user tree, loaded when no task runs: every user access faults. */
    return utree_alloc(&null_tree);
}

int mmu_kernel_protect(uint32_t start, uint32_t end)
{
    return map_pages(s_lb0, start, end, D_WP);
}

/* Register a range mapped in every user tree created afterwards. */
int mmu_user_share(uint32_t start, uint32_t end, int writable)
{
    if (n_shared == MAX_SHARED)
        return -1;
    shared[n_shared].start = start;
    shared[n_shared].end = end;
    shared[n_shared].writable = writable;
    n_shared++;
    return 0;
}

/* Create a user tree holding the shared ranges. */
int mmu_utree_init(struct utree *t)
{
    if (utree_alloc(t))
        return -1;
    t->la[0] = (uint32_t)t->lb0 | DT_TABLE;
    for (int i = 0; i < n_shared; i++)
        if (map_pages(t->lb0, shared[i].start, shared[i].end,
                      shared[i].writable ? 0u : D_WP))
            return -1;
    return 0;
}

/* Grant a range to one user tree only. Must be done before the tree is
 * loaded, or followed by an ATC flush. */
int mmu_utree_map(struct utree *t, uint32_t start, uint32_t end, int writable)
{
    return map_pages(t->lb0, start, end, writable ? 0u : D_WP);
}

uint32_t mmu_pool_free_bytes(void)
{
    return (uint32_t)(pool_end - pool_next) * 4u;
}

void mmu_install(void)
{
    uint16_t sr = irq_save();

    mmu_set_tc(0);
    mmu_set_tt0(TT0_IO);
    mmu_set_tt1(0);
    mmu_set_srp(srp);
    mmu_set_crp(null_tree.root);
    mmu_cur_root = null_tree.root;
    mmu_set_tc(TC_VALUE);
    mmu_flush();
    set_cacr(get_cacr() | CACR_CI | CACR_CD);
    irq_restore(sr);
}
