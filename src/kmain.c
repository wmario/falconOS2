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

/* ---- DSP sharing between user tasks ------------------------------------- */
#define SHARE_PAIRS     64u
#define SHARE_ROUNDS    20u
#define SHARE_IN_WORDS  (1u + 2u * SHARE_PAIRS)     /* n, then the pairs */

/* Everything a DSP task needs must be reachable from user mode: the module
 * code is copied into user data, the input words live in the task's
 * private page (at its bottom, the user stack being at its top). */
struct dsp_job {
    uint32_t *in;           /* SHARE_IN_WORDS words, private page */
    uint32_t expect[3];     /* a2, a1, a0 computed on the 68030 */
    uint32_t rounds_ok;
    uint32_t busy;          /* ACQUIRE answered EBUSY */
    uint32_t errors;
    uint32_t kaddr;         /* a kernel data address, for the EFAULT test */
    int32_t  r[8];          /* results of the negative tests */
};
static struct dsp_job dsp_jobs[MAX_TASKS] USER_BSS;
static uint32_t dsp_mac_user[DSP_MAC_LEN] USER_BSS;
static uint32_t dsp_long_count USER_BSS;    /* n announced, never fully sent */

USER_TEXT static long dsp_sys(long op, long a, long b, long c)
{
    register long d0 __asm__("d0") = op;
    register long d1 __asm__("d1") = a;
    register long d2 __asm__("d2") = b;
    register long d3 __asm__("d3") = c;

    __asm__ volatile("trap #5" : "+d"(d0) : "d"(d1), "d"(d2), "d"(d3) : "memory", "cc");
    return d0;
}

USER_TEXT static void uyield(void)
{
    __asm__ volatile("trap #0" ::: "memory");
}

USER_TEXT static long dsp_acquire_wait(struct dsp_job *j)
{
    long e;

    while ((e = dsp_sys(DSP_SYS_ACQUIRE, 0, 0, 0)) == DSP_EBUSY) {
        j->busy++;
        uyield();
    }
    return e;
}

/* One MAC round on the job's input; returns 1 if the DSP result matches. */
USER_TEXT static int dsp_mac_round(struct dsp_job *j)
{
    uint32_t out[3];

    if (dsp_sys(DSP_SYS_LOAD, DSP_MAC_ADDR, (long)dsp_mac_user, DSP_MAC_LEN) ||
        dsp_sys(DSP_SYS_CALL, DSP_MAC_MAC_ENTRY, 0, 0) ||
        dsp_sys(DSP_SYS_SEND, (long)j->in, SHARE_IN_WORDS, 0) ||
        dsp_sys(DSP_SYS_RECV, (long)out, 3, 0) ||
        dsp_sys(DSP_SYS_END, 0, 0, 0))
        return 0;
    return (out[0] & 0xFFu) == j->expect[0] && out[1] == j->expect[1] &&
           out[2] == j->expect[2];
}

/* Contention: hold the DSP across a yield, so the other task finds it busy. */
USER_TEXT static void task_dsp_share(uint32_t id)
{
    struct dsp_job *j = &dsp_jobs[id];

    for (uint32_t r = 0; r < SHARE_ROUNDS; r++) {
        if (dsp_acquire_wait(j)) {
            j->errors++;
            continue;
        }
        uyield();
        if (dsp_mac_round(j))
            j->rounds_ok++;
        else
            j->errors++;
        if (dsp_sys(DSP_SYS_RELEASE, 0, 0, 0))
            j->errors++;
        uyield();
    }
}

/* Negative tests, run in order by tasks 0-3 (no preemption). */
USER_TEXT static void task_dsp_rules(uint32_t id)
{
    struct dsp_job *j = &dsp_jobs[id];

    if (id == 0) {
        /* Not the owner. */
        j->r[0] = dsp_sys(DSP_SYS_SEND, (long)j->in, 1, 0);
        j->r[1] = dsp_sys(DSP_SYS_RELEASE, 0, 0, 0);
    } else if (id == 1) {
        /* Bad arguments, then exit in the middle of a module protocol. */
        j->r[0] = dsp_acquire_wait(j);
        j->r[1] = dsp_sys(DSP_SYS_LOAD, 0x0000, (long)dsp_mac_user, DSP_MAC_LEN);
        j->r[2] = dsp_sys(DSP_SYS_LOAD, 0x01F0, (long)dsp_mac_user, DSP_MAC_LEN);
        j->r[3] = dsp_sys(DSP_SYS_SEND, (long)j->kaddr, 1, 0);
        j->r[4] = dsp_sys(DSP_SYS_SEND, 0xFFFFA204, 1, 0);
        j->r[5] = dsp_sys(DSP_SYS_RECV, 0x00E00000, 1, 0);
        j->r[6] = dsp_sys(DSP_SYS_CALL, DSP_MAC_MAC_ENTRY, 0, 0);
        j->r[7] = dsp_sys(DSP_SYS_SEND, (long)&dsp_long_count, 1, 0);
        /* returns: task_exit_stub, still owning a DSP that waits for data */
    } else if (id == 2) {
        /* Gets the DSP back (reboot), works, then dies on a fault. */
        j->r[0] = dsp_acquire_wait(j);
        j->r[1] = dsp_mac_round(j);
        *(volatile uint32_t *)0x4BAu = 0;      /* user access to a sysvar: killed */
        j->r[2] = 1;                            /* never reached */
    } else {
        /* Reboot again, then a clean RELEASE keeps the DSP booted. */
        j->r[0] = dsp_acquire_wait(j);
        j->r[1] = dsp_mac_round(j);
        j->r[2] = dsp_sys(DSP_SYS_RELEASE, 0, 0, 0);
        j->r[3] = dsp_acquire_wait(j);
        j->r[4] = dsp_mac_round(j);
        j->r[5] = dsp_sys(DSP_SYS_RELEASE, 0, 0, 0);
    }
}

/* Fill slot's input in its private page and compute the expected result. */
static void dsp_job_prepare(int slot, uint32_t seed)
{
    struct dsp_job *j = &dsp_jobs[slot];
    int64_t ref = 0;

    memset(j, 0, sizeof(*j));
    j->in = (uint32_t *)priv_page(slot);
    j->kaddr = (uint32_t)&sched_switches;
    j->in[0] = SHARE_PAIRS;
    lcg_state = seed;
    for (uint32_t i = 0; i < SHARE_PAIRS; i++) {
        int32_t x = rand24(), y = rand24();
        j->in[1 + 2 * i] = (uint32_t)x & 0x00FFFFFFu;
        j->in[2 + 2 * i] = (uint32_t)y & 0x00FFFFFFu;
        ref += (int64_t)x * y;
    }
    ref *= 2;
    j->expect[0] = (uint32_t)((uint64_t)ref >> 48) & 0xFFu;
    j->expect[1] = (uint32_t)((uint64_t)ref >> 24) & 0x00FFFFFFu;
    j->expect[2] = (uint32_t)ref & 0x00FFFFFFu;
}

static int dsp_share_test(void)
{
    uint32_t rb0, fr0, sw0;
    int failed = 0, pass, i;

    memcpy(dsp_mac_user, dsp_mac, sizeof(dsp_mac_user));
    dsp_long_count = 1000;

    klog("DSP sharing between user tasks (trap #5):");

    /* 1. Two processes, preemptive scheduler on, each holds the DSP across
     *    a yield: the other one must see EBUSY, and no result may mix. */
    dsp_job_prepare(0, 0x1111u);
    dsp_job_prepare(1, 0x2222u);
    spawn(0, task_dsp_share, 0);
    spawn(1, task_dsp_share, 1);
    sched_setup(tasks, 2);
    sched_budget = 2000;                        /* 10 s safety limit */
    sched_need_resched = 0;
    rb0 = dsp_reboots;
    sw0 = sched_switches;
    timer_a_start();
    sched_run();
    timer_a_stop();
    for (i = 0; i < 2; i++) {
        pass = dsp_jobs[i].rounds_ok == SHARE_ROUNDS && dsp_jobs[i].errors == 0 &&
               dsp_jobs[i].busy > 0 && tasks[i].state == TASK_DEAD &&
               tasks[i].fault_fmt == 0;
        klog("  task %d: %u/%u MAC rounds correct, %u EBUSY retries, %u errors  %s",
             i, dsp_jobs[i].rounds_ok, SHARE_ROUNDS, dsp_jobs[i].busy,
             dsp_jobs[i].errors, ok(pass));
        failed += !pass;
    }
    pass = dsp_owner == NULL && dsp_reboots == rb0 && !dsp_dirty;
    klog("  %u switches, DSP free and clean after release, no reboot  %s",
         sched_switches - sw0, ok(pass));
    failed += !pass;

    /* 2. Rules and recovery, tasks run one after the other. */
    for (i = 0; i < 4; i++) {
        dsp_job_prepare(i, 0x3000u + (uint32_t)i);
        spawn(i, task_dsp_rules, (uint32_t)i);
    }
    sched_setup(tasks, 4);
    rb0 = dsp_reboots;
    fr0 = dsp_forced_releases;
    sched_run();

    {
        int32_t *r0 = dsp_jobs[0].r, *r1 = dsp_jobs[1].r;
        int32_t *r2 = dsp_jobs[2].r, *r3 = dsp_jobs[3].r;

        pass = r0[0] == DSP_EPERM && r0[1] == DSP_EPERM;
        klog("  not owner: send %d, release %d (EPERM)  %s", r0[0], r0[1], ok(pass));
        failed += !pass;

        pass = r1[0] == 0 && r1[1] == DSP_EINVAL && r1[2] == DSP_EINVAL;
        klog("  load over the monitor %d, past the module area %d (EINVAL)  %s",
             r1[1], r1[2], ok(pass));
        failed += !pass;

        pass = r1[3] == DSP_EFAULT && r1[4] == DSP_EFAULT && r1[5] == DSP_EFAULT &&
               tasks[1].fault_fmt == 0;
        klog("  buffers in kernel data %d, host port %d, ROM %d (EFAULT, task alive)  %s",
             r1[3], r1[4], r1[5], ok(pass));
        failed += !pass;

        pass = r1[6] == 0 && r1[7] == 0 && r2[0] == 0 && r2[1] == 1 &&
               tasks[2].fault_fmt != 0 && r2[2] == 0;
        klog("  owner exits mid-protocol -> next owner gets a working DSP  %s", ok(pass));
        failed += !pass;

        pass = r3[0] == 0 && r3[1] == 1 && r3[2] == 0 && r3[3] == 0 &&
               r3[4] == 1 && r3[5] == 0;
        klog("  owner killed by a fault -> next owner works, release/acquire  %s",
             ok(pass));
        failed += !pass;

        pass = dsp_forced_releases - fr0 == 2 && dsp_reboots - rb0 == 2 &&
               dsp_owner == NULL && !dsp_dirty;
        klog("  forced releases %u, monitor reboots %u (expected 2 and 2)  %s",
             dsp_forced_releases - fr0, dsp_reboots - rb0, ok(pass));
        failed += !pass;
    }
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
    static const int trap_vecs[5] = { VEC_TRAP(0), VEC_TRAP(4), VEC_TRAP(5),
                                      VEC_TRAP(6), VEC_TRAP(7) };
    static void (*const trap_handlers[5])(void) = { sw_save, trap_exit, dsp_trap,
                                                    null_trap, ret_check };
    void *saved_traps[5], *saved_timer;
    struct mmu_state tos_mmu;
    uint32_t mch = 0, cpu = 0, fpu = 0, phystop, tos_cacr, tt, wp_page, v;
    uint32_t ut0 = (uint32_t)__utext_start, ut1 = (uint32_t)__utext_end;
    uint32_t ub0 = (uint32_t)__ubss_start, ub1 = (uint32_t)__ubss_end;
    int timer_vec, i, r, failed = 0;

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
    for (i = 0; i < 5; i++) {
        saved_traps[i] = *vector_slot(trap_vecs[i]);
        *vector_slot(trap_vecs[i]) = (void *)trap_handlers[i];
    }
    irq_wrap_install();

    /* -- user isolation -- */
    failed = run_user_tests(tt);

    /* -- DSP: kernel driver, then shared between user tasks -- */
    r = dsp_test();
    failed += r;
    dsp_dirty = r != 0;         /* the kernel test leaves the monitor running */
    failed += dsp_share_test();
    dsp_owner = NULL;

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
    for (i = 0; i < 5; i++)
        *vector_slot(trap_vecs[i]) = saved_traps[i];
    *vector_slot(VEC_BUSERR) = buserr_prev;
    mmu_restore_state(&tos_mmu);
    set_cacr(tos_cacr | CACR_CI | CACR_CD);
    klog("TOS state restored (TC=%08x CACR=%08x)", mmu_get_tc(), get_cacr());
    klog(failed ? "RESULT: %d test(s) FAILED" : "RESULT: all tests passed", failed);
    return failed ? 1 : 0;
}
