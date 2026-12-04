/*
 * sched.c - round-robin scheduler and MFP Timer A tick.
 *
 * The context switch itself lives in start.S (sw_save/sw_load). Tasks run
 * in user mode, each with its own user stack and kernel (supervisor) stack.
 * A user task that faults is terminated by the bus error handler.
 * The boot context (kmain) is not in the run ring: sched_run() switches
 * from it to the first task, and the scheduler returns to it when the tick
 * budget is exhausted or when every task has exited.
 *
 * Deferred preemption: a tick that interrupts supervisor mode (a TOS
 * interrupt handler or a system call) sets sched_need_resched instead of
 * switching. The switch happens in ret_check, on the next exception return
 * to user mode. TOS interrupt vectors are wrapped so that their rte also
 * goes through ret_check.
 */
#include "kernel.h"

#define KSTACK_SIZE 4096

struct tcb sched_boot;
struct tcb *sched_current = &sched_boot;
volatile uint32_t sched_force_boot;
volatile uint32_t sched_budget;
volatile uint32_t sched_ticks;
volatile uint32_t sched_switches;
volatile uint32_t sched_need_resched;
volatile uint32_t sched_immediate;
volatile uint32_t sched_deferred;
volatile uint32_t sched_coalesced;
volatile uint32_t sched_crp_loads;

/* Vectors wrapped so that their return path goes through ret_check. */
static int wrap_vec[WRAP_COUNT];
static int wrap_n;

static uint8_t kstacks[MAX_TASKS][KSTACK_SIZE];

/* tree: the task's user address space; usp_top: top of its user stack,
 * which must be writable in that tree. */
void task_init(struct tcb *t, int slot, void (*entry)(uint32_t), uint32_t arg,
               struct utree *tree, uint32_t usp_top)
{
    uint32_t *usp = (uint32_t *)(usp_top & ~3u);
    uint16_t *kw = (uint16_t *)(((uint32_t)(kstacks[slot] + KSTACK_SIZE)) & ~3u);
    uint32_t *ksp;
    int i;

    /* User stack: as if entry(arg) had been called from task_exit_stub. */
    *--usp = arg;
    *--usp = (uint32_t)task_exit_stub;

    /* Format $0 exception frame: SR, PC, format/vector word. */
    *--kw = 0x0000;                         /* format 0, vector offset 0 */
    *--kw = (uint16_t)((uint32_t)entry & 0xFFFFu);
    *--kw = (uint16_t)((uint32_t)entry >> 16);
    *--kw = 0x0300;                         /* SR: user mode, IPL 3 (HBL masked, as under TOS) */

    ksp = (uint32_t *)kw;
    for (i = 0; i < 15; i++)                /* d0-d7, a0-a6 */
        *--ksp = 0;
    *--ksp = (uint32_t)usp;                 /* USP */

    t->ksp = (uint32_t)ksp;
    t->id = (uint32_t)slot;
    t->state = TASK_READY;
    t->fault_addr = t->fault_pc = t->fault_ssw = t->fault_fmt = 0;
    t->root = tree->root;
}

void sched_setup(struct tcb *tasks, int n)
{
    for (int i = 0; i < n; i++)
        tasks[i].next = &tasks[(i + 1) % n];
    sched_boot.next = &tasks[0];
    sched_current = &sched_boot;
    sched_force_boot = 0;
}

/* Switch from the boot context to the tasks; returns when the scheduler
 * hands control back. trap #0 preserves all registers. */
void sched_run(void)
{
    __asm__ volatile("trap #0" ::: "memory", "cc");
}

/* Called by trap #4 (task exit): unlink the current task, pick the next. */
struct tcb *sched_exit_pick(void)
{
    struct tcb *cur = sched_current, *p = cur;

    cur->state = TASK_DEAD;
    dsp_task_gone(cur);
    if (cur->next == cur)
        return &sched_boot;
    while (p->next != cur)
        p = p->next;
    p->next = cur->next;
    return cur->next;
}

/* 2.4576 MHz / 64 / 192 = 200 Hz */
void timer_a_start(void)
{
    uint16_t sr = irq_save();
    int vec = (MFP(MFP_VR) & 0xF0) + MFP_TIMER_A_CH;

    MFP(MFP_TACR) = 0;
    *vector_slot(vec) = (void *)timer_a_isr;
    MFP(MFP_TADR) = 192;
    MFP(MFP_TACR) = 5;                      /* delay mode, prescaler 64 */
    MFP(MFP_IERA) |= MFP_TIMER_A_BIT;
    MFP(MFP_IMRA) |= MFP_TIMER_A_BIT;
    irq_restore(sr);
}

void timer_a_stop(void)
{
    uint16_t sr = irq_save();

    MFP(MFP_TACR) = 0;
    MFP(MFP_IERA) &= (uint8_t)~MFP_TIMER_A_BIT;
    MFP(MFP_IMRA) &= (uint8_t)~MFP_TIMER_A_BIT;
    MFP(MFP_IPRA) = (uint8_t)~MFP_TIMER_A_BIT;  /* writing 0 clears a bit */
    MFP(MFP_ISRA) = (uint8_t)~MFP_TIMER_A_BIT;
    irq_restore(sr);
}

/*
 * Wrap the VBL (autovector 4) and every MFP channel except Timer A (ours).
 *
 * Only handlers that do not modify the interrupted frame can be wrapped:
 * the wrapper puts a fake frame on top, so such a modification would hit
 * the fake frame. The TOS HBL handler (autovector 2) raises the stacked
 * IPL to 3 to silence itself; wrapped, it would fire on every scan line.
 * It is left alone, and user tasks start at IPL 3 so it stays masked.
 * Other sources (SCC, DSP) are not enabled by TOS and are not wrapped yet.
 */
void irq_wrap_install(void)
{
    uint16_t sr = irq_save();
    int mfp_base = MFP(MFP_VR) & 0xF0;
    int i;

    wrap_n = 0;
    wrap_vec[wrap_n++] = VEC_AUTOVEC(4);
    for (i = 0; i < 16; i++)
        if (i != MFP_TIMER_A_CH)
            wrap_vec[wrap_n++] = mfp_base + i;
    for (i = 0; i < wrap_n; i++) {
        wrap_orig[i] = *vector_slot(wrap_vec[i]);
        *vector_slot(wrap_vec[i]) = (void *)wrap_table[i];
    }
    irq_restore(sr);
}

void irq_wrap_remove(void)
{
    uint16_t sr = irq_save();

    for (int i = 0; i < wrap_n; i++)
        *vector_slot(wrap_vec[i]) = wrap_orig[i];
    wrap_n = 0;
    irq_restore(sr);
}
