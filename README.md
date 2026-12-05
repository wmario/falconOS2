# FalconOS2

Experimental operating system for the Atari Falcon030 (68030 + PMMU,
DSP56001, optional Fast RAM).

Current state: a kernel skeleton started from TOS as a normal `.PRG`. It takes
over the machine through `Supexec`, runs its tests, restores the TOS state
and returns.

## What it does

1. Reads the cookie jar (`_MCH`, `_CPU`, `_FPU`) and `phystop`; requires a 68030.
2. Saves the TOS CPU state (CACR, TC, CRP, SRP, TT0, TT1).
3. Detects Fast RAM at `0x01000000` (handles bus errors and 24-bit aliasing,
   restores every long it touches, data cache disabled while probing).
4. Installs its own MMU trees: single address space, identity mapping
   (logical == physical), separate supervisor and user trees.
   - TC `0x82D08650`: SRE=1, 8 KiB pages, TIA=8 / TIB=6 / TIC=5.
   - Supervisor tree (SRP): ST-RAM read/write, TOS ROM write-protected,
     `0x00Fxxxxx` cache inhibited, Fast RAM, holes invalid. One 8 KiB page is
     write-protected to test protection.
   - One user tree (CRP) per address space. Shared ranges are mapped in every
     tree: `.text.user` read-only and `.bss.user` read/write. Each task also
     gets one private 8 KiB page (its data and user stack) mapped only in its
     own tree. Everything else is invalid. The root pointer has an upper
     limit of 0, so a user tree's level-A table is a single descriptor and
     any user access above 16 MiB faults.
   - TT0 `0xFF008543`: I/O area `0xFFxxxxxx`, cache inhibited, **supervisor
     function codes only**, so user accesses fall through to the user tree and fault.
5. Isolation tests: one user task, with its own address space, per access.
   One task touches its private page and yields; the next tasks try to read
   and write that page while its translations are still fresh. A user bus error kills the task,
   and the kernel records the fault address, PC, SSW and frame format.
   The tests cover own data, own text, kernel data, kernel code, TOS system
   variables, ROM, I/O and Fast RAM.
6. Runs the scheduler tests:
   - `trap #6`: an empty trap, which measures the raw exception cost;
   - `trap #0`: yield, two user-mode tasks ping-pong 50,000 times each, first
     as two processes (own trees, CRP reload on every switch), then as two
     threads (shared tree, no reload);
   - MFP Timer A at 200 Hz: preemptive round robin between two user-mode
     tasks for 2 s, first with compute-only tasks, then with tasks that
     spend most of their time in an empty system call (`trap #7`).
7. DSP56001: resets the DSP, bootstraps the resident monitor, then loads
   and calls a multiply-accumulate module. The DSP result is compared with
   the same computation done on the 68030.
8. DSP sharing: user tasks use the DSP through `trap #5` (see below). Two
   processes contend for it under the preemptive scheduler, then single
   tasks check the error cases and the recovery after an owner dies.
9. Resets the DSP, restores vectors, MFP, MMU and CACR, then prints the log
   under TOS and writes it to `SKEL.LOG` (CR/LF) in the current directory,
   which is the PRG's folder when it is started from the desktop. The file
   is replaced on each run. If it cannot be written, the console says so.

## Address space switch

`sw_load` reloads CRP only when the next task uses another tree (threads
sharing a tree, and the boot context, skip it):

1. `pmovefd` loads CRP without flushing the ATC.
2. `pflush #0,#4` drops only the user entries (FC 0-3); supervisor
   translations stay in the ATC.
3. The I and D caches are invalidated. The 68030 caches are indexed by
   logical address, and it is not verified here whether a cache hit is
   checked by the MMU, so this is a conservative choice. The caches are
   write-through, so nothing is lost, but they must be refilled.

The isolation test was checked with a negative control: without the
`pflush`, the next task reads and overwrites the previous task's private
page through stale ATC entries.

## Deferred preemption

The kernel never switches away from supervisor mode (a TOS interrupt
handler, a system call). A tick that interrupts supervisor mode sets
`sched_need_resched` instead. The switch then happens in `ret_check`, the
common exception exit, on the next return to user mode.

- Our own exception exits (system calls) end in `ret_check`.
- TOS interrupt handlers end with their own `rte`. Their vectors (VBL and the
  MFP channels) are wrapped. A stub pushes a fake frame that returns to
  `ret_check`, then jumps to the original handler.
- Only handlers that do not modify the interrupted frame can be wrapped. The
  TOS HBL handler raises the stacked IPL to 3 to silence itself. Wrapped, it
  would modify the fake frame and fire on every scan line (measured cost:
  about 15 % CPU). It is not wrapped, and user tasks start at IPL 3, as
  programs do under TOS.

The scheduler counts each tick as immediate (user mode was interrupted),
deferred (switch done by `ret_check`) or coalesced (merged into a request
that was still pending). The benchmark checks that every tick is accounted for.

## DSP56001

The DSP runs a small resident monitor (`dsp/monitor.a56`) that owns the
host port, so code modules can be loaded and called without resetting the
DSP.

- **Boot:** the 68030 pulses the DSP reset line (YM2149 port A, bit 4).
  It then sends the 512-word monitor image through the host port. The DSP
  bootstrap ROM stores it at P:$0000 and starts it, and the monitor answers
  `HELLO`.
- **Commands:** `PING x` (reply `x xor $A5A5A5`), `LOAD addr n words...`
  (store at P:addr, reply n), `CALL addr` (jsr to the module, which talks
  to the host itself, then reply `DONE`).
- **Memory:** P:$0000-$00FF is the monitor, P:$0100-$01FF the module area.
  Only internal DSP RAM is used so far.
- **MAC module (`dsp/mac.a56`):** receives n pairs (x, y) and returns the
  56-bit accumulator. The DSP multiplier is fractional, so A = 2 * sum(x*y)
  for integer inputs. The 68030 checks it with 64-bit arithmetic.
- **Host side (`src/dsp.c`):** a 24-bit word moves as one long access at
  0xFFFFA204, which takes two bus cycles. Every wait has a timeout, so a
  missing or hung DSP gives an error instead of a lockup.

### Sharing between user tasks

User tasks reach the DSP through one system call, `trap #5`: `d0` holds
the operation, `d1`-`d3` the arguments, and `d0` the result (0 or a
negative error code). All other registers are preserved.

| Operation | Arguments | Effect |
|---|---|---|
| `ACQUIRE` | - | Takes ownership. `EBUSY` if another task owns the DSP |
| `RELEASE` | - | Gives it back |
| `LOAD` | P address, buffer, n | Loads n words into the module area |
| `CALL` | P address | Starts a module (module area only) |
| `SEND` / `RECV` | buffer, n | Moves n words to / from the running module |
| `END` | - | Waits for the monitor's `DONE` after a module returns |

- **Ownership:** one task owns the DSP at a time, and every operation except
  `ACQUIRE` needs it (`EPERM` otherwise). The kernel never blocks a task:
  on `EBUSY` the task yields and retries. There are no wait queues yet.
- **Monitor protection:** `LOAD` and `CALL` only accept P:$0100-$01FF
  (`EINVAL` otherwise). A module can still overwrite the monitor while it
  runs; `RELEASE` detects that (see below).
- **User buffers:** the kernel copies them with `moves` and function code 1,
  so the MMU checks them against the caller's own user tree. `TT0` matches
  supervisor function codes only, so the I/O area is refused too. A fault
  during the copy is caught by the bus error handler (only for faults inside
  `copy_from_user`/`copy_to_user`), and the call returns `EFAULT`. The
  whole buffer is checked before any word moves, so a bad buffer never
  leaves the module protocol half done. A negative control (supervisor
  function code in `moves`) lets a task send kernel data and the host port
  register, and the test fails.
- **Recovery:** when the owner dies (exit or fault), the exit path only
  frees the DSP and marks it dirty. `RELEASE` drains the words left for the
  host and pings the monitor; if it does not answer, the DSP is marked
  dirty as well. The next `ACQUIRE` on a dirty DSP reboots the monitor
  (512-word bootstrap) before granting it.
- Long operations (reboot, large transfers) run in supervisor mode with
  interrupts enabled; ticks that land there are deferred as for any system
  call.

DSP code is assembled with a56 (`scripts/build-a56.sh` builds it from a
pinned commit of XboxDev/a56). `tools/dsp2c.py` turns the a56 output into C
headers. The build fails on any a56 warning, for example the 56001 pipeline
hazard of using an address register right after loading it.

## User sections

Code and data reachable from user mode are marked in C:

```c
USER_TEXT static void task(uint32_t arg) { ... }   /* .text.user */
static uint32_t buffer[64] USER_BSS;               /* .bss.user  */
```

User code must not call kernel functions (memset, klog, ...): any call
outside `.text.user` faults. TOS only guarantees an even load address, so
pages cannot be aligned at link time. `link.ld` therefore surrounds each user
section with 8 KiB of padding, so no user-visible page can contain kernel
bytes. The padding costs 16 KiB in the PRG file for the text section; the
data section is in BSS and adds nothing to the file.

## Layout

| File | Role |
|---|---|
| `src/start.S` | PRG entry, kernel stack switch, context switch, Timer A ISR, bus error probes, user copies (`moves`), `trap #5` entry, NatFeats, CACR/VBR/PMMU access |
| `src/kmain.c` | Orchestration and benchmarks |
| `src/mmu.c` | 68030 MMU tree build / install / restore |
| `src/ttram.c` | Fast RAM detection |
| `src/sched.c` | Task creation, run ring, Timer A setup |
| `src/dsp.c` | DSP host port driver, reset/bootstrap, monitor client, `trap #5` sharing |
| `dsp/monitor.a56`, `dsp/mac.a56` | DSP56001 resident monitor and MAC module |
| `tools/dsp2c.py` | a56 output to C header |
| `src/klib.c` | Log (RAM buffer + NatFeats `NF_STDERR`), formatter, mem functions |
| `src/main.c` | User-mode front end (GEMDOS/XBIOS calls): console log and `SKEL.LOG` |
| `tools/mkprg.py` | Builds the PRG: links twice at different bases, diffs the images to make the relocation table |
| `scripts/run-hatari.sh` | Runs the PRG in Hatari (Falcon, 030, MMU, EmuTOS) |

## Build and run

Requirements (Ubuntu/Debian): `gcc-m68k-linux-gnu`, `binutils-m68k-linux-gnu`,
`python3`, `hatari`, plus `git`, a host C compiler and `bison` for a56.
An EmuTOS 512 KiB image (GPL) is expected in `rom/etos512us.img`; it is not
stored in the repository.

```sh
scripts/fetch-emutos.sh               # download EmuTOS 1.3, verify SHA-256
scripts/build-a56.sh                  # build the DSP56001 assembler (once)
make                                  # -> build/SKEL.PRG
scripts/run-hatari.sh                 # window, no Fast RAM
scripts/run-hatari.sh 16              # 16 MiB Fast RAM
HEADLESS=1 scripts/run-hatari.sh 16   # no window, log on stdout
```

On real hardware: copy `build/SKEL.PRG` to the Falcon and run it from the
desktop. The log is also saved as `SKEL.LOG` next to the PRG. Under Hatari
it is written to `build/hd/SKEL.LOG`.

## Known limitations

- **Timings measured in Hatari are not reliable for the 68030.** The same
  null-trap loop measured 16 cycles in one build and about 100 in another
  after unrelated code moved. Measure on real hardware.
- Timings include TOS interrupts (VBL, Timer C, keyboard) and Videl DMA.
- The cost of a switch between processes (CRP reload, user ATC flush, cache
  invalidation) must be measured on real hardware. Whether the cache
  invalidation is needed must be verified on a real 68030.
- Only ST-RAM (first 16 MiB) can be granted to user mode for now.
- Interrupt sources not enabled by TOS (SCC, DSP host port) are not wrapped.
  When the kernel owns their handlers, those handlers must exit through
  `ret_check`.
- Fast RAM presence is probed at `0x01000000 + (address of a scratch variable)`.
  If the PRG is loaded above 1 MiB, a very small Fast RAM could be missed. The
  kernel logs a warning in that case.
- Tasks must not call TOS: TOS is not reentrant.
- The DSP is driven by polling, inside system calls: a long transfer keeps
  the calling task in the kernel, and no other task runs meanwhile. Host
  port interrupts and DMA are not used.
- DSP ownership has no wait queue: a task that finds the DSP busy yields
  and retries. Only internal DSP RAM is used, and each owner reloads its
  module (nothing tells it the module already in place is its own).
- The DSP is reset before returning to TOS. TOS's own DSP XBIOS state is
  not saved or restored.
