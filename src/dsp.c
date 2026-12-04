/*
 * dsp.c - DSP56001 driver (68030 side of the host port) and client of the
 * resident DSP monitor (dsp/monitor.a56).
 *
 * Host port, 68030 side (byte registers at 0xFFFFA200):
 *   +0 ICR  +1 CVR  +2 ISR (bit 0 RXDF, bit 1 TXDE)  +3 IVR
 *   +5..+7  24-bit data (high, middle, low); the low byte is transferred
 *           last, which commits the word.
 * A long access at +4 moves the 24-bit word in two bus cycles; the byte at
 * +4 itself is unused (ignored on write, masked on read).
 *
 * Reset: bit 4 of YM2149 port A (register 14). After reset the DSP
 * bootstrap ROM reads 512 words from the host port into P:$0000-$01FF and
 * starts at P:$0000.
 */
#include "kernel.h"
#include "dsp_monitor.h"

#define DSPH(off)       (*(volatile uint8_t *)(0xFFFFA200u + (off)))
#define DSPH_DATA       (*(volatile uint32_t *)0xFFFFA204u)
#define DSPH_ISR        2
#define ISR_RXDF        0x01u
#define ISR_TXDE        0x02u

#define PSG_SELECT      (*(volatile uint8_t *)0xFFFF8800u)
#define PSG_WRITE       (*(volatile uint8_t *)0xFFFF8802u)
#define PSG_PORT_A      14
#define PORTA_DSP_RESET 0x10u

#define DSP_TIMEOUT     2000000u    /* polling iterations before giving up */

static int dsp_wait(uint8_t bit)
{
    for (uint32_t n = DSP_TIMEOUT; n; n--)
        if (DSPH(DSPH_ISR) & bit)
            return 0;
    return -1;
}

int dsp_write(uint32_t w)
{
    if (dsp_wait(ISR_TXDE))
        return -1;
    DSPH_DATA = w & 0x00FFFFFFu;
    return 0;
}

int dsp_read(uint32_t *w)
{
    if (dsp_wait(ISR_RXDF))
        return -1;
    *w = DSPH_DATA & 0x00FFFFFFu;
    return 0;
}

static void psg_port_a_set(int on)
{
    uint16_t sr = irq_save();
    uint8_t a;

    PSG_SELECT = PSG_PORT_A;
    a = PSG_SELECT;
    PSG_WRITE = on ? (uint8_t)(a | PORTA_DSP_RESET) : (uint8_t)(a & ~PORTA_DSP_RESET);
    irq_restore(sr);
}

static void wait_ticks(uint32_t n)
{
    uint32_t t = HZ200;
    while (HZ200 - t < n)
        ;
}

/* Pulse the DSP reset line. The DSP is then waiting for its bootstrap. */
void dsp_reset(void)
{
    psg_port_a_set(1);
    wait_ticks(2);
    psg_port_a_set(0);
    wait_ticks(2);
}

/* Reset the DSP, bootstrap the monitor and wait for its HELLO. */
int dsp_boot(uint32_t *hello)
{
    dsp_reset();
    for (uint32_t i = 0; i < DSP_MONITOR_LEN; i++)
        if (dsp_write(dsp_monitor[i]))
            return -1;
    if (dsp_read(hello))
        return -2;
    return *hello == DSP_MONITOR_HELLO ? 0 : -3;
}

int dsp_ping(uint32_t x, uint32_t *reply)
{
    if (dsp_write(DSP_MONITOR_CMD_PING) || dsp_write(x) || dsp_read(reply))
        return -1;
    return *reply == ((x ^ DSP_MONITOR_PING_XOR) & 0x00FFFFFFu) ? 0 : -2;
}

/* Load n >= 1 words at P:addr. */
int dsp_load(uint32_t addr, const uint32_t *words, uint32_t n)
{
    uint32_t ack;

    if (n == 0)
        return -3;
    if (dsp_write(DSP_MONITOR_CMD_LOAD) || dsp_write(addr) || dsp_write(n))
        return -1;
    for (uint32_t i = 0; i < n; i++)
        if (dsp_write(words[i]))
            return -1;
    if (dsp_read(&ack))
        return -1;
    return ack == n ? 0 : -2;
}

/* Start the module at P:addr; the caller then speaks the module protocol
 * and finishes with dsp_call_end(). */
int dsp_call(uint32_t addr)
{
    return dsp_write(DSP_MONITOR_CMD_CALL) || dsp_write(addr) ? -1 : 0;
}

int dsp_call_end(void)
{
    uint32_t done;

    if (dsp_read(&done))
        return -1;
    return done == DSP_MONITOR_DONE ? 0 : -2;
}

/* ---- sharing between user tasks (trap #5) -------------------------------
 *
 * One task owns the DSP at a time. Ownership is the only lock: the kernel
 * never blocks a task, so ACQUIRE on a busy DSP returns DSP_EBUSY and the
 * task yields and retries (there are no wait queues yet).
 *
 * User buffers are copied with moves (copy_from_user/copy_to_user), so the
 * MMU checks them against the caller's own user tree: a buffer the task
 * could not touch itself gives DSP_EFAULT instead of a kernel fault.
 *
 * The DSP state is unknown when an owner dies (exit or fault) in the
 * middle of a module protocol, or when RELEASE finds the monitor silent.
 * The DSP is then marked dirty and the next ACQUIRE reboots the monitor.
 * Nothing is done in the exit path itself, which must stay short.
 */
#define XFER_CHUNK 32u                  /* longs copied per user access */

struct tcb *dsp_owner;
uint32_t dsp_reboots;
uint32_t dsp_forced_releases;
uint32_t dsp_dirty = 1;                 /* not booted yet */

/* Called when a task dies (sched_exit_pick). */
void dsp_task_gone(struct tcb *t)
{
    if (dsp_owner == t) {
        dsp_owner = NULL;
        dsp_dirty = 1;
        dsp_forced_releases++;
    }
}

static int module_range_ok(uint32_t addr, uint32_t n)
{
    return addr >= DSP_MODULE_BASE && addr < DSP_MODULE_END &&
           n <= DSP_MODULE_END - addr;
}

static long sys_acquire(void)
{
    uint32_t hello;

    if (dsp_owner == sched_current)
        return 0;
    if (dsp_owner)
        return DSP_EBUSY;
    if (dsp_dirty) {
        dsp_reboots++;
        if (dsp_boot(&hello))
            return DSP_EIO;             /* stays dirty, stays free */
        dsp_dirty = 0;
    }
    dsp_owner = sched_current;
    return 0;
}

/* Drop the words the module left for the host, then check the monitor
 * answers. A module still running would eat the ping or answer garbage. */
static long sys_release(void)
{
    uint32_t w, n;

    for (n = 0; n < 4096 && (DSPH(DSPH_ISR) & ISR_RXDF); n++)
        w = DSPH_DATA;
    (void)w;
    if (dsp_ping(0x5AFE00u, &w))
        dsp_dirty = 1;
    dsp_owner = NULL;
    return 0;
}

/*
 * Check a whole user buffer before talking to the DSP, so a bad buffer
 * gives EFAULT without leaving the module protocol half done (or words
 * read from the DSP and lost). One long per chunk plus the last one cover
 * every page, since a page holds 2048 longs. For a writable check each
 * probed long is read and written back unchanged.
 */
static int user_check(const uint32_t *ubuf, uint32_t n, int write)
{
    uint32_t v;

    if (n == 0)
        return 0;
    if ((uint32_t)ubuf & 3u || n > 0x3FFFFFFFu ||
        (uint32_t)ubuf + 4u * n < (uint32_t)ubuf)
        return -1;
    for (uint32_t i = 0;; i += XFER_CHUNK) {
        const uint32_t *p = ubuf + (i < n ? i : n - 1);
        if (copy_from_user(&v, p, 1) ||
            (write && copy_to_user((uint32_t *)p, &v, 1)))
            return -1;
        if (i >= n)
            return 0;
    }
}

static long sys_send(const uint32_t *ubuf, uint32_t n)
{
    uint32_t chunk[XFER_CHUNK];

    if (user_check(ubuf, n, 0))
        return DSP_EFAULT;

    while (n) {
        uint32_t k = n < XFER_CHUNK ? n : XFER_CHUNK;
        if (copy_from_user(chunk, ubuf, k))
            return DSP_EFAULT;
        for (uint32_t i = 0; i < k; i++)
            if (dsp_write(chunk[i]))
                return DSP_EIO;
        ubuf += k;
        n -= k;
    }
    return 0;
}

static long sys_recv(uint32_t *ubuf, uint32_t n)
{
    uint32_t chunk[XFER_CHUNK];

    if (user_check(ubuf, n, 1))
        return DSP_EFAULT;

    while (n) {
        uint32_t k = n < XFER_CHUNK ? n : XFER_CHUNK;
        for (uint32_t i = 0; i < k; i++)
            if (dsp_read(&chunk[i]))
                return DSP_EIO;
        if (copy_to_user(ubuf, chunk, k))
            return DSP_EFAULT;
        ubuf += k;
        n -= k;
    }
    return 0;
}

static long sys_load(uint32_t addr, const uint32_t *ubuf, uint32_t n)
{
    uint32_t ack;
    long r;

    if (n == 0 || !module_range_ok(addr, n))
        return DSP_EINVAL;
    if (user_check(ubuf, n, 0))
        return DSP_EFAULT;
    if (dsp_write(DSP_MONITOR_CMD_LOAD) || dsp_write(addr) || dsp_write(n))
        return DSP_EIO;
    r = sys_send(ubuf, n);
    if (r)
        return r;
    if (dsp_read(&ack))
        return DSP_EIO;
    return ack == n ? 0 : DSP_EIO;
}

long dsp_syscall(long op, long a, long b, long c)
{
    if (op == DSP_SYS_ACQUIRE)
        return sys_acquire();
    if (dsp_owner != sched_current)
        return DSP_EPERM;

    switch (op) {
    case DSP_SYS_RELEASE:
        return sys_release();
    case DSP_SYS_LOAD:
        return sys_load((uint32_t)a, (const uint32_t *)b, (uint32_t)c);
    case DSP_SYS_CALL:
        if (!module_range_ok((uint32_t)a, 1))
            return DSP_EINVAL;
        return dsp_call((uint32_t)a) ? DSP_EIO : 0;
    case DSP_SYS_SEND:
        return sys_send((const uint32_t *)a, (uint32_t)b);
    case DSP_SYS_RECV:
        return sys_recv((uint32_t *)a, (uint32_t)b);
    case DSP_SYS_END:
        return dsp_call_end() ? DSP_EIO : 0;
    default:
        return DSP_EINVAL;
    }
}
