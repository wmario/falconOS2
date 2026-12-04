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
        .equ    TCB_ROOT,       32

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
        clr.l   sched_need_resched      | any switch satisfies a pending request
        move.l  %a0,sched_current
| User address space switch, only when the next task uses another tree
| (threads sharing a tree, and the boot context, skip it).
        move.l  TCB_ROOT(%a0),%d0
        beq.s   1f
        cmp.l   mmu_cur_root,%d0
        beq.s   1f
        move.l  %d0,mmu_cur_root
        move.l  %d0,%a1
        pmovefd (%a1),%crp              | load CRP without flushing the ATC...
        pflush  #0,#4                   | ...then drop user entries only (FC 0-3);
                                        | supervisor translations stay cached
| The 68030 caches are indexed by logical address. Invalidate them so a
| line cached for the previous task cannot be hit by the next one without
| an MMU check (conservative; write-through, so nothing is lost).
        movec   %cacr,%d0
        or.w    #0x0808,%d0             | CI | CD
        movec   %d0,%cacr
        addq.l  #1,sched_crp_loads
1:      move.l  TCB_KSP(%a0),%sp
        move.l  (%sp)+,%a0
        move.l  %a0,%usp
        movem.l (%sp)+,%d0-%d7/%a0-%a6
        rte

| trap #4 - terminate the current task (its context is discarded).
        .globl  trap_exit
trap_exit:
        jsr     sched_exit_pick         | d0 = next TCB
        move.l  %d0,%a0
        bra     sw_load

| trap #6 - empty trap, used to measure raw exception overhead.
        .globl  null_trap
null_trap:
        rte

| ---------------------------------------------------------------------------
| Common exception exit (trap #7 = empty system call goes straight here).
| If the exception returns to user mode and a reschedule is pending
| (a tick arrived while in supervisor mode), switch now; otherwise rte.
| ---------------------------------------------------------------------------
        .globl  ret_check
ret_check:
        btst    #5,(%sp)                | returning to supervisor?
        bne.s   1f
        tst.l   sched_need_resched
        beq.s   1f
        addq.l  #1,sched_deferred
        bra     sw_save
1:      rte

| ---------------------------------------------------------------------------
| Interrupt wrappers for vectors owned by TOS (autovectors, MFP channels).
| The stub pushes a fake format $0 frame whose PC is ret_check, then jumps
| to the original handler. When that handler executes its rte, control
| comes back to ret_check with the real frame on top of the stack.
| ---------------------------------------------------------------------------
        .equ    WRAP_COUNT, 22

        .macro  WRAP n
wrap_\n:
        move.w  #0,-(%sp)               | format 0, vector offset 0
        pea     ret_check               | fake return PC
        move.w  %sr,-(%sp)              | fake SR (supervisor, current IPL)
        move.l  wrap_orig+4*\n,-(%sp)
        rts                             | jump to the original handler
        .endm

        .irp    n,0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21
        WRAP    \n
        .endr

        .section .rodata
        .balign 4
        .globl  wrap_table
wrap_table:
        .irp    n,0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21
        .long   wrap_\n
        .endr
        .text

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
| A fault inside copy_from_user/copy_to_user (moves to a user address the
| caller's tree does not grant): abandon the frame and return -1 from the
| copy function. Any other supervisor fault goes to TOS.
        move.l  %d0,-(%sp)
        move.l  6(%sp),%d0              | stacked PC
        cmp.l   #uaccess_start,%d0
        blo.s   1f
        cmp.l   #uaccess_end,%d0
        bhs.s   1f
        move.l  uaccess_sp,%sp
        moveq   #-1,%d0
        rts
1:      move.l  (%sp)+,%d0
        move.l  buserr_prev,-(%sp)
        rts

| ---------------------------------------------------------------------------
| int copy_from_user(uint32_t *dst, const uint32_t *usrc, uint32_t nlongs)
| int copy_to_user(uint32_t *udst, const uint32_t *src, uint32_t nlongs)
| The user side is accessed with moves and function code 1 (user data), so
| the MMU checks it against the current user tree (CRP), and TT0, which only
| matches supervisor function codes, does not open the I/O area.
| Return 0, or -1 on a fault (through buserr_isr). Not reentrant: called
| from system calls only, which never nest.
| ---------------------------------------------------------------------------
        .globl  copy_from_user, copy_to_user
uaccess_start:
copy_from_user:
        move.l  %sp,uaccess_sp
        move.l  4(%sp),%a1
        move.l  8(%sp),%a0
        move.l  12(%sp),%d1
        moveq   #1,%d0
        movec   %d0,%sfc
        bra.s   2f
1:      moves.l (%a0)+,%d0
        move.l  %d0,(%a1)+
2:      subq.l  #1,%d1
        bcc.s   1b
        moveq   #0,%d0
        rts

copy_to_user:
        move.l  %sp,uaccess_sp
        move.l  4(%sp),%a1
        move.l  8(%sp),%a0
        move.l  12(%sp),%d1
        moveq   #1,%d0
        movec   %d0,%dfc
        bra.s   2f
1:      move.l  (%a0)+,%d0
        moves.l %d0,(%a1)+
2:      subq.l  #1,%d1
        bcc.s   1b
        nop                             | let the last write fault here
        moveq   #0,%d0
        rts
uaccess_end:

| ---------------------------------------------------------------------------
| trap #5 - DSP system call: d0 = operation, d1-d3 = arguments, result in d0.
| Every other register is preserved. Long operations (monitor reboot, big
| transfers) run with interrupts enabled; a tick that lands here is deferred
| to ret_check like for any system call.
| ---------------------------------------------------------------------------
        .globl  dsp_trap
dsp_trap:
        movem.l %d1/%a0-%a1,-(%sp)      | C scratch registers (d0 is the result)
        move.l  %d3,-(%sp)
        move.l  %d2,-(%sp)
        move.l  %d1,-(%sp)
        move.l  %d0,-(%sp)
        jsr     dsp_syscall
        lea     16(%sp),%sp
        movem.l (%sp)+,%d1/%a0-%a1
        bra     ret_check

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
| Every tick counts against the time budget. If user mode was interrupted,
| switch now. If supervisor mode was interrupted (TOS handler, system call),
| never switch away from it: set need_resched and let ret_check switch on
| the way back to user mode.
| ---------------------------------------------------------------------------
        .globl  timer_a_isr
timer_a_isr:
        bclr    #5,0xfffffa0f           | MFP ISRA: software end-of-interrupt
        addq.l  #1,sched_ticks
        subq.l  #1,sched_budget
        bne.s   1f
        move.l  #1,sched_force_boot     | budget exhausted: back to boot context
1:      btst    #5,(%sp)                | S bit of the interrupted SR
        bne.s   2f
        addq.l  #1,sched_immediate
        bra     sw_save
2:      tst.l   sched_need_resched
        beq.s   3f
        addq.l  #1,sched_coalesced      | a previous request is still pending
3:      move.l  #1,sched_need_resched
        rte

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
        .globl  wrap_orig
wrap_orig:
        .space  4*WRAP_COUNT
tos_ssp_save:
        .space  4
uaccess_sp:
        .space  4
ustack:
        .space  8192
ustack_top:
kstack:
        .space  16384
kstack_top:
