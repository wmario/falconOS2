/*
 * ttram.c - Fast RAM ("TT-RAM") detection on the Falcon030.
 *
 * Fast RAM, when fitted, starts at 0x01000000. Without it, a Falcon may
 * either raise a bus error or decode only 24 address bits, in which case
 * 0x01xxxxxx aliases ST-RAM at 0x00xxxxxx. Both cases are handled:
 *   1. presence: write through the 0x01000000 window at the alias of a
 *      scratch variable and check the scratch variable did not change;
 *   2. size: walk 1 MiB blocks until a bus error, a read-back mismatch
 *      or a wrap-around onto the first block.
 * Every touched long is restored (TOS may already use this memory).
 * The data cache is disabled during the probe so read-backs hit the bus.
 */
#include "kernel.h"

#define MAGIC_SCRATCH 0xA5A5A5A5u
#define MAGIC_PROBE   0x5A5A1234u
#define MAGIC_BASE    0xC0DE0001u
#define MAGIC_BLOCK   0x7EA70000u

static volatile uint32_t probe_scratch;

uint32_t ttram_probe(void)
{
    uint16_t sr = irq_save();
    uint32_t cacr = get_cacr();
    uint32_t size = 0;
    uint32_t off = (uint32_t)&probe_scratch & 0x00FFFFFFu;
    volatile uint32_t *cand = (volatile uint32_t *)(TTRAM_BASE + off);
    uint32_t saved_scratch = probe_scratch;
    uint32_t saved_cand, v;
    int present = 0;

    set_cacr((cacr & ~CACR_ED) | CACR_CD);

    probe_scratch = MAGIC_SCRATCH;
    if (probe_read32(cand, &saved_cand) == 0 &&
        probe_write32(cand, MAGIC_PROBE) == 0) {
        if (probe_scratch == MAGIC_SCRATCH &&
            probe_read32(cand, &v) == 0 && v == MAGIC_PROBE)
            present = 1;
        probe_write32(cand, saved_cand);
    }
    probe_scratch = saved_scratch;

    if (present) {
        volatile uint32_t *b0 = (volatile uint32_t *)TTRAM_BASE;
        uint32_t save0 = *b0;

        *b0 = MAGIC_BASE;
        size = 1u << 20;
        while (size < TTRAM_MAX) {
            volatile uint32_t *p = (volatile uint32_t *)(TTRAM_BASE + size);
            uint32_t old, chk, tag = MAGIC_BLOCK | (size >> 20);
            int bad;

            if (probe_read32(p, &old) || probe_write32(p, tag))
                break;
            bad = probe_read32(p, &chk) || chk != tag || *b0 != MAGIC_BASE;
            probe_write32(p, old);
            if (bad)
                break;
            size += 1u << 20;
        }
        *b0 = save0;
    }

    set_cacr(cacr | CACR_CD);
    irq_restore(sr);

    if (off >= (1u << 20))
        klog("ttram: warning, probe offset %x >= 1 MiB, small Fast RAM may be missed", off);
    return size;
}
