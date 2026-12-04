| start.S - PRG entry point and low-level kernel primitives (Falcon030 / 68030).
|
| C calling convention (m68k SysV): args on stack, result in d0,
| d0-d1/a0-a1 are scratch, d2-d7/a2-a6 are callee-saved.

        .equ    TCB_KSP,        0
        .equ    TCB_NEXT,       4
        .equ    TCB_FAULT_ADDR, 16
        .equ    TCB_FAULT_PC,   20
        .equ    TCB_FAULT_SSW,  24
        .equ    TCB_FAULT_FMT,  28

| ---------------------------------------------------------------------------
| PRG entry (user mode, called by the TOS loader)
| ---------------------------------------------------------------------------
        .section .text.start,"ax"
        .globl  _start
_start:
        move.l  4(%sp),%a0              | basepage
        move.l  0xc(%a0),%d0            | p_tlen
        add.l   0x14(%a0),%d0           | p_dlen
        add.l   0x1c(%a0),%d0           | p_blen
        add.l   #0x100,%d0              | basepage itself
        lea     ustack_top,%sp
        move.l  %d0,-(%sp)
        move.l  %a0,-(%sp)
        clr.w   -(%sp)
        move.w  #0x4a,-(%sp)            | Mshrink(0, basepage, size)
        trap    #1
        lea     12(%sp),%sp
        jsr     main
        move.w  %d0,-(%sp)
        move.w  #0x4c,-(%sp)            | Pterm(ret)
        trap    #1

        .text
| ---------------------------------------------------------------------------
| long kentry(void) - Supexec target. Runs kmain() on our own kernel stack.
| ---------------------------------------------------------------------------
        .globl  kentry
kentry:
        movem.l %d2-%d7/%a2-%a6,-(%sp)
        move.l  %sp,tos_ssp_save
        lea     kstack_top,%sp
        jsr     kmain
        move.l  tos_ssp_save,%sp
        movem.l (%sp)+,%d2-%d7/%a2-%a6
        rts

| ---------------------------------------------------------------------------
| Context switch.
| Entered with an exception frame (format $0) on the supervisor stack:
|  - trap #0       : yield (also used by the boot context to start tasks)
|  - timer_a_isr   : preemption
| Saved context layout on the kernel stack (low -> high):
|   USP, d0-d7, a0-a6, SR, PC, format/vector
| ---------------------------------------------------------------------------
        .globl  sw_save, sw_load
sw_save:
        movem.l %d0-%d7/%a0-%a6,-(%sp)
        move.l  %usp,%a0
        move.l  %a0,-(%sp)
        move.l  sched_current,%a0
        move.l  %sp,TCB_KSP(%a0)
        move.l  TCB_NEXT(%a0),%a0
        tst.l   sched_force_boot
        beq.s   sw_load
        clr.l   sched_force_boot
        lea     sched_boot,%a0
sw_load:                                | a0 = next TCB
        addq.l  #1,sched_switches
        move.l  %a0,sched_current
        move.l  TCB_KSP(%a0),%sp
        move.l  (%sp)+,%a0
        move.l  %a0,%usp
        movem.l (%sp)+,%d0-%d7/%a0-%a6
        rte

| trap #4 - terminate the current task (its context is discarded).
        .globl  trap_exit
trap_exit:
        jsr     sched_exit_pick         | d0 = next TCB
        move.l  %d0,%a0
        bra.s   sw_load

| trap #6 - empty trap, used to measure raw exception overhead.
        .globl  null_trap
null_trap:
        rte

| ---------------------------------------------------------------------------
| Bus error (vector 2).
| User mode fault: record the fault in the TCB, then terminate the task
| (the 68030 format $A/$B frame is simply abandoned on its kernel stack).
| Supervisor fault: chain to the previous (TOS) handler.
| ---------------------------------------------------------------------------
        .globl  buserr_isr
buserr_isr:
        btst    #5,(%sp)                | S bit of the faulting context
        bne.s   .Lbe_kernel
        move.l  sched_current,%a0
        move.l  0x10(%sp),TCB_FAULT_ADDR(%a0)   | data cycle fault address
        move.l  2(%sp),TCB_FAULT_PC(%a0)
        moveq   #0,%d0
        move.w  0x0a(%sp),%d0
        move.l  %d0,TCB_FAULT_SSW(%a0)
        moveq   #0,%d0
        move.b  6(%sp),%d0
        lsr.b   #4,%d0                  | frame format ($A or $B)
        move.l  %d0,TCB_FAULT_FMT(%a0)
        bra     trap_exit
.Lbe_kernel:
        move.l  buserr_prev,-(%sp)
        rts

| ---------------------------------------------------------------------------
| User-mode text: the only code a user task may execute besides its own.
| ---------------------------------------------------------------------------
        .section .text.user,"ax"

| Return address pushed on each new task's user stack.
        .globl  task_exit_stub
task_exit_stub:
        trap    #4
        bra.s   task_exit_stub

| A constant in user text, used by the protection tests.
        .balign 4
        .globl  user_text_canary
user_text_canary:
        .long   0x0C0FFEE0

        .text

| ---------------------------------------------------------------------------
| MFP Timer A interrupt (200 Hz scheduler tick, IPL 6).
| Only preempts when the interrupted context was in user mode, so TOS
| interrupt handlers and kernel code are never switched away from.
| ---------------------------------------------------------------------------
        .globl  timer_a_isr
timer_a_isr:
        bclr    #5,0xfffffa0f           | MFP ISRA: software end-of-interrupt
        addq.l  #1,sched_ticks
        btst    #5,(%sp)                | S bit of the interrupted SR
        bne.s   1f
        subq.l  #1,sched_budget
        bne     sw_save                 | normal time-slice switch
        move.l  #1,sched_force_boot     | budget exhausted: back to boot context
        bra     sw_save
1:      rte

| ---------------------------------------------------------------------------
| int probe_write32(volatile uint32_t *addr, uint32_t value)
| int probe_read32(volatile uint32_t *addr, uint32_t *out)
| Return 0 on success, 1 on bus error. Interrupts are masked meanwhile.
| ---------------------------------------------------------------------------
        .globl  probe_write32
probe_write32:
        movem.l %a2-%a3,-(%sp)
        move.l  12(%sp),%a0
        move.l  16(%sp),%d1
        move.w  %sr,-(%sp)
        ori.w   #0x0700,%sr
        move.l  vbr_base,%a3
        move.l  8(%a3),%a2              | save bus error vector
        move.l  #.Lpw_fault,8(%a3)
        move.l  %sp,%a1
        moveq   #0,%d0
        move.l  %d1,(%a0)
        nop                             | synchronise pending bus cycle
        bra.s   .Lpw_done
.Lpw_fault:
        move.l  %a1,%sp                 | drop the bus error frame
        moveq   #1,%d0
.Lpw_done:
        move.l  %a2,8(%a3)
        move.w  (%sp)+,%sr
        movem.l (%sp)+,%a2-%a3
        rts

        .globl  probe_read32
probe_read32:
        movem.l %a2-%a3,-(%sp)
        move.l  12(%sp),%a0
        move.w  %sr,-(%sp)
        ori.w   #0x0700,%sr
        move.l  vbr_base,%a3
        move.l  8(%a3),%a2
        move.l  #.Lpr_fault,8(%a3)
        move.l  %sp,%a1
        moveq   #0,%d0
        move.l  (%a0),%d1
        nop
        bra.s   .Lpr_done
.Lpr_fault:
        move.l  %a1,%sp
        moveq   #1,%d0
        moveq   #0,%d1
.Lpr_done:
        move.l  %a2,8(%a3)
        move.w  (%sp)+,%sr
        move.l  16(%sp),%a0             | out pointer
        move.l  %d1,(%a0)
        movem.l (%sp)+,%a2-%a3
        rts

| ---------------------------------------------------------------------------
| Native Features (emulator debug channel). Opcodes $7300/$7301 are illegal
| on real hardware, so detection catches the illegal instruction exception.
| ---------------------------------------------------------------------------
        .globl  nf_detect, nf_id, nf_call
nf_detect:
        move.l  %a2,-(%sp)
        move.l  vbr_base,%a2
        move.l  0x10(%a2),-(%sp)        | save illegal instruction vector
        move.w  %sr,-(%sp)
        ori.w   #0x0700,%sr
        move.l  #.Lnf_illegal,0x10(%a2)
        pea     nf_version_name
        bsr.w   .Lnf_id_local
        addq.l  #4,%sp
        move.w  (%sp)+,%sr
        move.l  (%sp)+,0x10(%a2)
        move.l  (%sp)+,%a2
        tst.l   %d0
        sne     %d0
        and.l   #1,%d0
        rts
.Lnf_illegal:
        moveq   #0,%d0
        addq.l  #2,2(%sp)               | skip the 2-byte NatFeats opcode
        rte

nf_id:
.Lnf_id_local:
        .dc.w   0x7300
        rts
nf_call:
        .dc.w   0x7301
        rts

| ---------------------------------------------------------------------------
| Control registers
| ---------------------------------------------------------------------------
        .globl  get_cacr, set_cacr, get_vbr
get_cacr:
        movec   %cacr,%d0
        rts
set_cacr:
        move.l  4(%sp),%d0
        movec   %d0,%cacr
        rts
get_vbr:
        movec   %vbr,%d0
        rts

| 68030 PMMU access
        .globl  mmu_get_tc, mmu_set_tc, mmu_get_tt0, mmu_set_tt0
        .globl  mmu_get_tt1, mmu_set_tt1, mmu_get_crp, mmu_set_crp
        .globl  mmu_get_srp, mmu_set_srp, mmu_flush
mmu_get_tc:
        subq.l  #4,%sp
        pmove   %tc,(%sp)
        move.l  (%sp)+,%d0
        rts
mmu_set_tc:
        pmove   4(%sp),%tc
        rts
mmu_get_tt0:
        subq.l  #4,%sp
        pmove   %tt0,(%sp)
        move.l  (%sp)+,%d0
        rts
mmu_set_tt0:
        pmove   4(%sp),%tt0
        rts
mmu_get_tt1:
        subq.l  #4,%sp
        pmove   %tt1,(%sp)
        move.l  (%sp)+,%d0
        rts
mmu_set_tt1:
        pmove   4(%sp),%tt1
        rts
mmu_get_crp:
        move.l  4(%sp),%a0
        pmove   %crp,(%a0)
        rts
mmu_set_crp:
        move.l  4(%sp),%a0
        pmove   (%a0),%crp
        rts
mmu_get_srp:
        move.l  4(%sp),%a0
        pmove   %srp,(%a0)
        rts
mmu_set_srp:
        move.l  4(%sp),%a0
        pmove   (%a0),%srp
        rts
mmu_flush:
        pflusha
        rts

        .section .rodata
nf_version_name:
        .asciz  "NF_VERSION"

| ---------------------------------------------------------------------------
        .bss
        .balign 4
tos_ssp_save:
        .space  4
ustack:
        .space  8192
ustack_top:
kstack:
        .space  16384
kstack_top:
