/*
 * kmain.c - kernel skeleton entry (supervisor mode, entered via Supexec).
 *
 * Steps:
 *   1. check the machine (cookies), save the TOS CPU/MMU state;
 *   2. detect Fast RAM;
 *   3. build the supervisor tree and one user tree per task, install them;
 *   4. kernel-side protection tests (supervisor tree);
 *   5. user-side isolation tests, kernel and other tasks: one user task per
 *      access, a task that faults is killed and its fault is reported;
 *   6. measure: raw trap cost, switch cost between processes (separate
 *      trees) and threads (shared tree), preemptive runs;
 *   7. restore everything and return to TOS.
 */
#include "kernel.h"
#include "dsp_mac.h"

#define N_NULL_TRAPS    100000u
#define N_YIELDS        50000u      /* per task */
#define PREEMPT_TICKS   400u        /* 2 s at 200 Hz */
#define PAGE_SIZE       8192u

#define ID(a, b, c, d)  (((uint32_t)(a) << 24) | ((uint32_t)(b) << 16) | \
                         ((uint32_t)(c) << 8) | (uint32_t)(d))

uint32_t vbr_base;
void *buserr_prev;

static uint8_t wp_raw[2 * PAGE_SIZE];
static struct tcb tasks[MAX_TASKS];

/* Address spaces: one tree per task slot ("process"), plus one tree shared
 * by slots 0 and 1 for the thread benchmark. Each slot owns one private
 * 8 KiB page (data at the bottom, user stack at the top), carved out of
 * kernel memory and mapped only in the trees that are granted it. */
static struct utree trees[MAX_TASKS];
static struct utree thread_tree;
static uint8_t priv_raw[(MAX_TASKS + 1) * PAGE_SIZE];

static uint32_t priv_page(int slot)
{
    return (((uint32_t)priv_raw + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1)) +
           (uint32_t)slot * PAGE_SIZE;
}

static int setup_address_spaces(void)
{
    for (int i = 0; i < MAX_TASKS; i++)
        if (mmu_utree_init(&trees[i]) ||
            mmu_utree_map(&trees[i], priv_page(i), priv_page(i) + PAGE_SIZE, 1))
            return -1;
    if (mmu_utree_init(&thread_tree) ||
        mmu_utree_map(&thread_tree, priv_page(0), priv_page(0) + PAGE_SIZE, 1) ||
        mmu_utree_map(&thread_tree, priv_page(1), priv_page(1) + PAGE_SIZE, 1))
        return -1;
    return 0;
}

/* A task in its own address space. */
static void spawn(int slot, void (*entry)(uint32_t), uint32_t arg)
{
    task_init(&tasks[slot], slot, entry, arg, &trees[slot], priv_page(slot) + PAGE_SIZE);
}

/* A task in the shared thread address space (slots 0 and 1 only). */
static void spawn_thread(int slot, void (*entry)(uint32_t), uint32_t arg)
{
    task_init(&tasks[slot], slot, entry, arg, &thread_tree, priv_page(slot) + PAGE_SIZE);
}
static volatile uint32_t kernel_canary_var;
static volatile uint32_t kernel_canary_hit;

/* ---- user-accessible data ---------------------------------------------- */
enum { OP_READ = 1, OP_WRITE = 2, OP_EXEC = 3, OP_OWNER = 4 };
#define OWNER_MAGIC 0x0A11CE00u

static volatile uint32_t spin_count[MAX_TASKS] USER_BSS;
static volatile uint32_t utest_op[MAX_TASKS] USER_BSS;
static volatile uint32_t utest_addr[MAX_TASKS] USER_BSS;
static volatile uint32_t utest_value[MAX_TASKS] USER_BSS;
static volatile uint32_t utest_survived[MAX_TASKS] USER_BSS;

/* ---- user-mode task bodies (must only touch USER_BSS / USER_TEXT) ------ */
USER_TEXT static void task_spin(uint32_t id)
{
    for (;;)
        spin_count[id]++;
}

/* Spends a large share of its time in supervisor mode (empty syscall),
 * so many ticks land in supervisor mode and must be deferred. */
USER_TEXT static void task_syscall(uint32_t id)
{
    for (;;) {
        __asm__ volatile("trap #7" ::: "memory");
        spin_count[id]++;
    }
}

USER_TEXT static void task_yield(uint32_t n)
{
    while (n--)
        __asm__ volatile("trap #0" ::: "memory");
}

USER_TEXT static void task_probe(uint32_t id)
{
    uint32_t op = utest_op[id];
    volatile uint32_t *a = (volatile uint32_t *)utest_addr[id];

    if (op == OP_READ) {
        utest_value[id] = *a;
    } else if (op == OP_WRITE) {
        *a = 0x55AA55AAu;
    } else if (op == OP_OWNER) {
        /* Touch the private page (loads ATC and caches), let the other
         * tasks attack it, then check it was not modified. */
        *a = OWNER_MAGIC;
        (void)*a;
        __asm__ volatile("trap #0" ::: "memory");
        utest_value[id] = *a;
    } else {
        ((void (*)(void))a)();
    }
    utest_survived[id] = 1;
}

/* Kernel function a user task tries to call in the exec test. */
static void kernel_canary(void)
{
    kernel_canary_hit = 1;
}

/* ---- helpers ----------------------------------------------------------- */
static int cookie_find(uint32_t id, uint32_t *val)
{
    uint32_t *jar = P_COOKIES;

    if (!jar)
        return 0;
    for (; jar[0]; jar += 2) {
        if (jar[0] == id) {
            *val = jar[1];
            return 1;
        }
    }
    return 0;
}

static uint32_t wait_tick(void)
{
    uint32_t t = HZ200;
    while (HZ200 == t)
        ;
    return HZ200;
}

static void report(const char *what, uint32_t ticks, uint32_t ops)
{
    uint32_t us_x100 = ticks * 500000u / ops;          /* 1 tick = 5000 us */
    uint32_t cycles = ticks * (CPU_HZ / 200u) / ops;

    klog("  %s: %u ops / %u ticks = %u.%02u us/op (~%u cycles @16MHz)",
         what, ops, ticks, us_x100 / 100u, us_x100 % 100u, cycles);
}

static const char *ok(int cond)
{
    return cond ? "OK" : "FAILED";
}

/* ---- user isolation tests ---------------------------------------------- */
struct utest {
    const char *name;
    uint32_t op;
    uint32_t addr;
    int expect_fault;
};

static int run_user_tests(uint32_t ttram_size)
{
    struct utest t[MAX_TASKS];
    int n = 0, i, failed = 0;

    /* Task 0 owns priv_page(0) and yields right after touching it, so tasks
     * 1 and 2 run while its translations are still fresh in ATC/caches. */
    t[n++] = (struct utest){ "owner: own page     ", OP_OWNER, priv_page(0), 0 };
    t[n++] = (struct utest){ "read  other's page  ", OP_READ,  priv_page(0), 1 };
    t[n++] = (struct utest){ "write other's page  ", OP_WRITE, priv_page(0), 1 };
    t[n++] = (struct utest){ "read  own page      ", OP_READ,  priv_page(3), 0 };
    t[n++] = (struct utest){ "read  own data      ", OP_READ,  (uint32_t)&spin_count[0], 0 };
    t[n++] = (struct utest){ "write own data      ", OP_WRITE, (uint32_t)&spin_count[0], 0 };
    t[n++] = (struct utest){ "read  own text      ", OP_READ,  (uint32_t)&user_text_canary, 0 };
    t[n++] = (struct utest){ "write own text      ", OP_WRITE, (uint32_t)&user_text_canary, 1 };
    t[n++] = (struct utest){ "read  kernel data   ", OP_READ,  (uint32_t)&sched_switches, 1 };
    t[n++] = (struct utest){ "write kernel data   ", OP_WRITE, (uint32_t)&kernel_canary_var, 1 };
    t[n++] = (struct utest){ "exec  kernel code   ", OP_EXEC,  (uint32_t)kernel_canary, 1 };
    t[n++] = (struct utest){ "read  TOS sysvar 4BA", OP_READ,  0x4BAu, 1 };
    t[n++] = (struct utest){ "read  TOS ROM       ", OP_READ,  0x00E00000u, 1 };
    t[n++] = (struct utest){ "read  I/O FFFF8200  ", OP_READ,  0xFFFF8200u, 1 };
    if (ttram_size)
        t[n++] = (struct utest){ "read  Fast RAM      ", OP_READ, TTRAM_BASE, 1 };

    kernel_canary_var = 0;
    kernel_canary_hit = 0;
    for (i = 0; i < n; i++) {
        utest_op[i] = t[i].op;
        utest_addr[i] = t[i].addr;
        utest_value[i] = 0;
        utest_survived[i] = 0;
        spawn(i, task_probe, (uint32_t)i);
    }
    sched_setup(tasks, n);
    sched_run();

    klog("user isolation tests (one task and one address space per access):");
    for (i = 0; i < n; i++) {
        int faulted = tasks[i].fault_fmt != 0;
        int pass = faulted == t[i].expect_fault && utest_survived[i] == !faulted;

        if (t[i].op == OP_OWNER)
            pass = pass && utest_value[i] == OWNER_MAGIC;

        if (faulted)
            klog("  %s %08x -> killed, fault @%08x pc=%08x ssw=%04x fmt=%x  %s",
                 t[i].name, t[i].addr, tasks[i].fault_addr, tasks[i].fault_pc,
                 tasks[i].fault_ssw, tasks[i].fault_fmt, ok(pass));
        else
            klog("  %s %08x -> allowed (value %08x)  %s",
                 t[i].name, t[i].addr, utest_value[i], ok(pass));
        failed += !pass;
    }
    klog("  kernel canary untouched -> %s",
         ok(kernel_canary_var == 0 && kernel_canary_hit == 0 &&
            user_text_canary == 0x0C0FFEE0u));
    return failed;
}

/* ---- DSP ---------------------------------------------------------------- */
static uint32_t lcg_state;

/* Pseudo-random signed 24-bit value. */
static int32_t rand24(void)
{
    lcg_state = lcg_state * 1103515245u + 12345u;
    return (int32_t)lcg_state >> 8;          /* top 24 bits, sign-extended */
}

/* Run the MAC module on n pseudo-random pairs; compare with the 68030. */
static int dsp_mac_check(uint32_t n, uint32_t seed)
{
    int64_t ref = 0, got;
    uint32_t a2, a1, a0;
    int i;

    lcg_state = seed;
    if (dsp_call(DSP_MAC_MAC_ENTRY) || dsp_write(n))
        return -1;
    for (i = 0; i < (int)n; i++) {
        int32_t x = rand24(), y = rand24();
        if (dsp_write((uint32_t)x) || dsp_write((uint32_t)y))
            return -1;
        ref += (int64_t)x * y;
    }
    if (dsp_read(&a2) || dsp_read(&a1) || dsp_read(&a0) || dsp_call_end())
        return -1;

    /* A = a2:a1:a0 (8 + 24 + 24 bits); fractional multiply gives 2*x*y. */
    got = ((int64_t)(int8_t)(a2 & 0xFFu) << 48) | ((int64_t)a1 << 24) | (int64_t)a0;
    ref *= 2;
    klog("  mac n=%u: dsp A=%02x:%06x:%06x, 68030 2*sum=%08x%08x  %s",
         n, a2 & 0xFFu, a1, a0, (uint32_t)((uint64_t)ref >> 32), (uint32_t)ref,
         ok(got == ref));
    return got == ref ? 0 : 1;
}

static int dsp_test(void)
{
    static const uint32_t pings[] = { 0x000000u, 0x123456u, 0xFFFFFFu, 0x800000u };
    uint32_t hello = 0, reply = 0;
    int r, failed = 0;

    klog("DSP56001 (resident monitor + MAC module):");
    r = dsp_boot(&hello);
    klog("  bootstrap monitor (512 words) -> hello %06x  %s",
         hello, ok(r == 0));
    if (r)
        return 1;
    for (unsigned i = 0; i < sizeof(pings) / sizeof(pings[0]); i++) {
        r = dsp_ping(pings[i], &reply);
        klog("  ping %06x -> %06x  %s", pings[i], reply, ok(r == 0));
        failed += r != 0;
    }
    r = dsp_load(DSP_MAC_ADDR, dsp_mac, DSP_MAC_LEN);
    klog("  load MAC module at P:%04x (%u words)  %s", DSP_MAC_ADDR, DSP_MAC_LEN, ok(r == 0));
    if (r)
        return failed + 1;
    failed += dsp_mac_check(1, 1) != 0;
    failed += dsp_mac_check(256, 0x1234u) != 0;
    failed += dsp_mac_check(4096, 0xBEEFu) != 0;
    r = dsp_ping(0x00C0DEu, &reply);
    klog("  monitor still alive after module calls -> %s", ok(r == 0));
    failed += r != 0;
    return failed;
}

/* ---- benchmarks -------------------------------------------------------- */
static void bench_null_trap(void)
{
    uint32_t t0 = wait_tick();
    for (uint32_t i = 0; i < N_NULL_TRAPS; i++)
        __asm__ volatile("trap #6" ::: "memory");
    report("null trap (trap+rte)", HZ200 - t0, N_NULL_TRAPS);
}

static void bench_yield(int threads)
{
    uint32_t sw0, cr0, t0, t1;

    if (threads) {
        spawn_thread(0, task_yield, N_YIELDS);
        spawn_thread(1, task_yield, N_YIELDS);
    } else {
        spawn(0, task_yield, N_YIELDS);
        spawn(1, task_yield, N_YIELDS);
    }
    sched_setup(tasks, 2);
    sw0 = sched_switches;
    cr0 = sched_crp_loads;
    t0 = wait_tick();
    sched_run();
    t1 = HZ200;
    klog("  yield ping-pong, %s: %u switches, %u user tree loads",
         threads ? "2 threads (shared tree)" : "2 processes (own trees)",
         sched_switches - sw0, sched_crp_loads - cr0);
    report(threads ? "  yield, threads" : "  yield, processes", t1 - t0, 2u * N_YIELDS);
}

static void bench_preempt(const char *what, void (*entry)(uint32_t))
{
    uint32_t sw0, tk0, im0, df0, co0, ticks, sw;

    spin_count[0] = spin_count[1] = 0;
    spawn(0, entry, 0);
    spawn(1, entry, 1);
    sched_setup(tasks, 2);
    sched_budget = PREEMPT_TICKS;
    sched_need_resched = 0;
    sw0 = sched_switches;
    tk0 = sched_ticks;
    im0 = sched_immediate;
    df0 = sched_deferred;
    co0 = sched_coalesced;
    timer_a_start();
    sched_run();
    timer_a_stop();
    ticks = sched_ticks - tk0;
    sw = sched_switches - sw0;
    klog("  preemptive, %s: %u ticks, %u switches "
         "(immediate %u, deferred %u, coalesced %u)",
         what, ticks, sw, sched_immediate - im0, sched_deferred - df0,
         sched_coalesced - co0);
    klog("    task0=%u task1=%u iterations, every tick accounted -> %s",
         spin_count[0], spin_count[1],
         ok(sched_immediate - im0 + sched_deferred - df0 +
            sched_coalesced - co0 >= PREEMPT_TICKS - 1));
}

/* ---- entry ------------------------------------------------------------- */
long kmain(void)
{
    static const int trap_vecs[4] = { VEC_TRAP(0), VEC_TRAP(4), VEC_TRAP(6), VEC_TRAP(7) };
    static void (*const trap_handlers[4])(void) = { sw_save, trap_exit, null_trap, ret_check };
    void *saved_traps[4], *saved_timer;
    struct mmu_state tos_mmu;
    uint32_t mch = 0, cpu = 0, fpu = 0, phystop, tos_cacr, tt, wp_page, v;
    uint32_t ut0 = (uint32_t)__utext_start, ut1 = (uint32_t)__utext_end;
    uint32_t ub0 = (uint32_t)__ubss_start, ub1 = (uint32_t)__ubss_end;
    int timer_vec, i, failed = 0;

    vbr_base = get_vbr();
    klog_init();
    klog("FalconOS2: kernel entered, VBR=%08x", vbr_base);

    cookie_find(ID('_', 'M', 'C', 'H'), &mch);
    cookie_find(ID('_', 'C', 'P', 'U'), &cpu);
    cookie_find(ID('_', 'F', 'P', 'U'), &fpu);
    phystop = PHYSTOP;
    klog("machine: _MCH=%08x _CPU=%u _FPU=%08x ST-RAM=%u KiB",
         mch, cpu, fpu, phystop >> 10);
    if (cpu != 30) {
        klog("error: this skeleton requires a 68030");
        return -1;
    }
    if (mch != 0x00030000u)
        klog("warning: not a Falcon030 (_MCH), continuing anyway");

    tos_cacr = get_cacr();
    mmu_save_state(&tos_mmu);
    klog("TOS state: CACR=%08x TC=%08x CRP=%08x:%08x TT0=%08x TT1=%08x",
         tos_cacr, tos_mmu.tc, tos_mmu.crp[0], tos_mmu.crp[1],
         tos_mmu.tt0, tos_mmu.tt1);

    /* -- Fast RAM -- */
    tt = ttram_probe();
    if (tt)
        klog("Fast RAM: %u MiB at %08x", tt >> 20, TTRAM_BASE);
    else
        klog("Fast RAM: none");

    /* -- MMU: supervisor tree (everything) + one user tree per task -- */
    wp_page = ((uint32_t)wp_raw + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
    if (mmu_build(phystop, tt) ||
        mmu_kernel_protect(wp_page, wp_page + PAGE_SIZE) ||
        mmu_user_share(ut0, ut1, 0) || mmu_user_share(ub0, ub1, 1) ||
        setup_address_spaces()) {
        klog("error: MMU table pool exhausted");
        return -1;
    }
    mmu_install();
    klog("MMU on: TC=%08x TT0=%08x (supervisor FCs only)", mmu_get_tc(), mmu_get_tt0());
    klog("  shared: user text %08x-%08x (RO), user data %08x-%08x (RW)",
         ut0, ut1, ub0, ub1);
    klog("  %u user trees, private pages %08x-%08x, table pool left %u bytes",
         MAX_TASKS + 1, priv_page(0), priv_page(MAX_TASKS), mmu_pool_free_bytes());
    klog("kernel-side tests (supervisor tree):");
    klog("  read  protected page %08x -> %s", wp_page,
         ok(probe_read32((volatile uint32_t *)wp_page, &v) == 0));
    klog("  write protected page %08x -> bus error %s", wp_page,
         ok(probe_write32((volatile uint32_t *)wp_page, 0x12345678u) == 1));
    klog("  read unmapped 40000000 -> bus error %s",
         ok(probe_read32((volatile uint32_t *)0x40000000u, &v) == 1));
    klog("  read user data %08x -> %s", ub0,
         ok(probe_read32((volatile uint32_t *)ub0, &v) == 0));
    if (tt)
        klog("  write/read last Fast RAM long -> %s",
             ok(probe_write32((volatile uint32_t *)(TTRAM_BASE + tt - 4), 0xFA57u) == 0 &&
                probe_read32((volatile uint32_t *)(TTRAM_BASE + tt - 4), &v) == 0 &&
                v == 0xFA57u));

    /* -- vectors -- */
    timer_vec = (MFP(MFP_VR) & 0xF0) + MFP_TIMER_A_CH;
    saved_timer = *vector_slot(timer_vec);
    buserr_prev = *vector_slot(VEC_BUSERR);
    *vector_slot(VEC_BUSERR) = (void *)buserr_isr;
    for (i = 0; i < 4; i++) {
        saved_traps[i] = *vector_slot(trap_vecs[i]);
        *vector_slot(trap_vecs[i]) = (void *)trap_handlers[i];
    }
    irq_wrap_install();

    /* -- user isolation -- */
    failed = run_user_tests(tt);

    /* -- DSP -- */
    failed += dsp_test();

    /* -- measurements -- */
    klog("benchmarks (TOS interrupts still active, included in timings):");
    bench_null_trap();
    bench_yield(0);
    bench_yield(1);
    bench_preempt("compute tasks", task_spin);
    bench_preempt("syscall-heavy tasks", task_syscall);

    /* -- back to TOS -- */
    timer_a_stop();
    irq_wrap_remove();
    dsp_reset();                /* leave the DSP waiting for a bootstrap */
    *vector_slot(timer_vec) = saved_timer;
    for (i = 0; i < 4; i++)
        *vector_slot(trap_vecs[i]) = saved_traps[i];
    *vector_slot(VEC_BUSERR) = buserr_prev;
    mmu_restore_state(&tos_mmu);
    set_cacr(tos_cacr | CACR_CI | CACR_CD);
    klog("TOS state restored (TC=%08x CACR=%08x)", mmu_get_tc(), get_cacr());
    klog(failed ? "RESULT: %d test(s) FAILED" : "RESULT: all tests passed", failed);
    return failed ? 1 : 0;
}
