/*
 * kernel.h - shared declarations for the Falcon030 kernel skeleton.
 */
#ifndef KERNEL_H
#define KERNEL_H

#include <stdint.h>
#include <stddef.h>
#include <stdarg.h>

/* ---- Hardware constants ------------------------------------------------ */
#define CPU_HZ          16000000u   /* nominal Falcon030 CPU clock */
#define HZ200           (*(volatile uint32_t *)0x4BAu)  /* TOS 200 Hz counter */
#define PHYSTOP         (*(volatile uint32_t *)0x42Eu)
#define P_COOKIES       (*(uint32_t **)0x5A0u)

#define MFP_BASE        0xFFFFFA00u
#define MFP(off)        (*(volatile uint8_t *)(MFP_BASE + (off)))
#define MFP_IERA        0x07
#define MFP_IPRA        0x0B
#define MFP_ISRA        0x0F
#define MFP_IMRA        0x13
#define MFP_VR          0x17
#define MFP_TACR        0x19
#define MFP_TADR        0x1F
#define MFP_TIMER_A_BIT 0x20        /* bit 5 of the A registers */
#define MFP_TIMER_A_CH  13          /* MFP interrupt channel */

#define TTRAM_BASE      0x01000000u
#define TTRAM_MAX       (256u << 20)

/* CACR bits (68030) */
#define CACR_EI         0x0001u
#define CACR_CI         0x0008u
#define CACR_ED         0x0100u
#define CACR_CD         0x0800u

/* Exception vector numbers */
#define VEC_BUSERR      2
#define VEC_TRAP(n)     (32 + (n))
#define VEC_AUTOVEC(l)  (24 + (l))  /* level 1-7 autovectors */

/* ---- start.S ----------------------------------------------------------- */
extern uint32_t vbr_base;
long kentry(void);
int  probe_write32(volatile uint32_t *addr, uint32_t value);
int  probe_read32(volatile uint32_t *addr, uint32_t *out);
int  nf_detect(void);
long nf_id(const char *name);
long nf_call(long id, ...);
uint32_t get_cacr(void);
void set_cacr(uint32_t v);
uint32_t get_vbr(void);
uint32_t mmu_get_tc(void);
void mmu_set_tc(uint32_t v);
uint32_t mmu_get_tt0(void);
void mmu_set_tt0(uint32_t v);
uint32_t mmu_get_tt1(void);
void mmu_set_tt1(uint32_t v);
void mmu_get_crp(uint32_t rp[2]);
void mmu_set_crp(const uint32_t rp[2]);
void mmu_get_srp(uint32_t rp[2]);
void mmu_set_srp(const uint32_t rp[2]);
void mmu_flush(void);
void sw_save(void);
void trap_exit(void);
void null_trap(void);
void timer_a_isr(void);
void task_exit_stub(void);
void buserr_isr(void);
void ret_check(void);
#define WRAP_COUNT 22
extern void (*const wrap_table[WRAP_COUNT])(void);
extern void *wrap_orig[WRAP_COUNT];
extern void *buserr_prev;
extern const uint32_t user_text_canary;

/* User-mode sections (see link.ld). Code and data placed here are the only
 * memory a user task can reach; anything else faults. */
#define USER_TEXT       __attribute__((section(".text.user"), noinline))
#define USER_BSS        __attribute__((section(".bss.user")))
extern char __utext_start[], __utext_end[], __ubss_start[], __ubss_end[];

static inline uint16_t irq_save(void)
{
    uint16_t sr;
    __asm__ volatile("move.w %%sr,%0\n\tori.w #0x0700,%%sr" : "=d"(sr) :: "memory");
    return sr;
}

static inline void irq_restore(uint16_t sr)
{
    __asm__ volatile("move.w %0,%%sr" :: "d"(sr) : "memory", "cc");
}

static inline void **vector_slot(int n)
{
    return (void **)(vbr_base + 4u * (uint32_t)n);
}

/* ---- klib.c ------------------------------------------------------------ */
void klog_init(void);
void klog(const char *fmt, ...);
const char *klog_buffer(void);
void *memset(void *d, int c, size_t n);
void *memcpy(void *d, const void *s, size_t n);

/* ---- ttram.c ----------------------------------------------------------- */
uint32_t ttram_probe(void);

/* ---- mmu.c ------------------------------------------------------------- */
struct mmu_state {
    uint32_t tc;
    uint32_t crp[2];
    uint32_t srp[2];
    uint32_t tt0;
    uint32_t tt1;
};
void mmu_save_state(struct mmu_state *s);
void mmu_restore_state(const struct mmu_state *s);
/* A user address space. root[] is the CRP value and must stay first. */
struct utree {
    uint32_t  root[2];
    uint32_t *la;
    uint32_t *lb0;
};
#define MAX_UTREES  (MAX_TASKS + 2)  /* tasks + thread tree + null tree */
#define LC_POOL     96
extern uint32_t *mmu_cur_root;

int  mmu_build(uint32_t phystop, uint32_t ttram_size);
int  mmu_kernel_protect(uint32_t start, uint32_t end);
int  mmu_user_share(uint32_t start, uint32_t end, int writable);
int  mmu_utree_init(struct utree *t);
int  mmu_utree_map(struct utree *t, uint32_t start, uint32_t end, int writable);
uint32_t mmu_pool_free_bytes(void);
void mmu_install(void);

/* ---- dsp.c ------------------------------------------------------------- */
void dsp_reset(void);
int  dsp_boot(uint32_t *hello);
int  dsp_write(uint32_t w);
int  dsp_read(uint32_t *w);
int  dsp_ping(uint32_t x, uint32_t *reply);
int  dsp_load(uint32_t addr, const uint32_t *words, uint32_t n);
int  dsp_call(uint32_t addr);
int  dsp_call_end(void);

/* DSP sharing between user tasks: trap #5, d0 = operation, d1-d3 = args,
 * result in d0 (0 or a negative DSP_E* code). One task owns the DSP at a
 * time; every operation except ACQUIRE requires ownership. ACQUIRE never
 * blocks: a busy DSP returns DSP_EBUSY and the task yields and retries. */
enum {
    DSP_SYS_ACQUIRE = 1,    /* -> 0, EBUSY, EIO (monitor reboot failed) */
    DSP_SYS_RELEASE = 2,    /* -> 0 */
    DSP_SYS_LOAD    = 3,    /* d1 = P addr, d2 = user words, d3 = n */
    DSP_SYS_CALL    = 4,    /* d1 = P addr of the module entry */
    DSP_SYS_SEND    = 5,    /* d1 = user words, d2 = n */
    DSP_SYS_RECV    = 6,    /* d1 = user words, d2 = n */
    DSP_SYS_END     = 7,    /* wait for the monitor's DONE after a CALL */
};
#define DSP_EPERM   (-1)    /* caller does not own the DSP */
#define DSP_EIO     (-5)    /* host port timeout or protocol error */
#define DSP_EBUSY   (-16)   /* owned by another task */
#define DSP_EFAULT  (-14)   /* user buffer not accessible to the caller */
#define DSP_EINVAL  (-22)   /* bad operation or address outside the module area */
#define DSP_MODULE_BASE 0x0100u     /* P:$0100-$01FF, see dsp/monitor.a56 */
#define DSP_MODULE_END  0x0200u

struct tcb;
extern struct tcb *dsp_owner;
extern uint32_t dsp_reboots;            /* monitor reboots done by ACQUIRE */
extern uint32_t dsp_forced_releases;    /* owner died without RELEASE */
extern uint32_t dsp_dirty;              /* DSP state unknown: reboot on ACQUIRE */
long dsp_syscall(long op, long a, long b, long c);
void dsp_task_gone(struct tcb *t);
void dsp_trap(void);                    /* start.S: trap #5 entry */
int  copy_from_user(uint32_t *dst, const uint32_t *usrc, uint32_t nlongs);
int  copy_to_user(uint32_t *udst, const uint32_t *src, uint32_t nlongs);

/* ---- sched.c ----------------------------------------------------------- */
/* Field offsets are mirrored in start.S (TCB_*). */
struct tcb {
    uint32_t    ksp;        /*  0: saved kernel stack pointer */
    struct tcb *next;       /*  4: next task in the run ring */
    uint32_t    id;         /*  8 */
    uint32_t    state;      /* 12 */
    uint32_t    fault_addr; /* 16: data fault address (user bus error) */
    uint32_t    fault_pc;   /* 20: stacked PC of the fault */
    uint32_t    fault_ssw;  /* 24: special status word */
    uint32_t    fault_fmt;  /* 28: frame format, 0 = no fault */
    uint32_t   *root;       /* 32: user tree root (CRP), NULL = keep current */
};
enum { TASK_READY = 1, TASK_DEAD = 2 };
#define MAX_TASKS 16

extern struct tcb sched_boot;
extern struct tcb *sched_current;
extern volatile uint32_t sched_force_boot;
extern volatile uint32_t sched_budget;
extern volatile uint32_t sched_ticks;
extern volatile uint32_t sched_switches;
extern volatile uint32_t sched_need_resched;
extern volatile uint32_t sched_immediate;   /* ticks that preempted user mode */
extern volatile uint32_t sched_deferred;    /* switches done by ret_check */
extern volatile uint32_t sched_coalesced;   /* ticks merged into a pending request */
extern volatile uint32_t sched_crp_loads;   /* user tree switches */

void task_init(struct tcb *t, int slot, void (*entry)(uint32_t), uint32_t arg,
               struct utree *tree, uint32_t usp_top);
void sched_setup(struct tcb *tasks, int n);
void sched_run(void);
struct tcb *sched_exit_pick(void);
void timer_a_start(void);
void timer_a_stop(void);
void irq_wrap_install(void);
void irq_wrap_remove(void);

#endif /* KERNEL_H */
