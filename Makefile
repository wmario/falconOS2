# Falcon030 kernel skeleton - build an Atari PRG with a GNU m68k toolchain.

CROSS   ?= m68k-linux-gnu-
CC      := $(CROSS)gcc
PYTHON  ?= python3
A56     ?= build/tools/a56

CFLAGS  := -m68030 -msoft-float -O2 -fomit-frame-pointer -std=gnu11 \
           -ffreestanding -fno-builtin -fno-pic -fno-pie \
           -fno-stack-protector -fno-asynchronous-unwind-tables \
           -fno-unwind-tables -fno-common -Wall -Wextra \
           --param=min-pagesize=0 -Ibuild
ASFLAGS := -m68030
LDFLAGS := -nostdlib -static -no-pie -Wl,--build-id=none -Wl,-T,link.ld \
           -Wl,-z,noexecstack -Wl,--no-warn-rwx-segments

# Two link addresses; their difference must not be a multiple of 2^32.
BASE_A  := 0x00000000
BASE_B  := 0x00010000

SRCS_C  := src/main.c src/kmain.c src/klib.c src/ttram.c src/mmu.c src/sched.c \
           src/dsp.c
DSP_HDRS := build/dsp_monitor.h build/dsp_mac.h
SRCS_S  := src/start.S
OBJS    := $(patsubst src/%,build/%.o,$(SRCS_S) $(SRCS_C))

all: build/SKEL.PRG

build/%.c.o: src/%.c src/kernel.h $(DSP_HDRS) | build
	$(CC) $(CFLAGS) -c $< -o $@

build/%.S.o: src/%.S | build
	$(CC) $(ASFLAGS) -c $< -o $@

build/skel_a.elf: $(OBJS) link.ld
	$(CC) $(LDFLAGS) -Wl,-Ttext=$(BASE_A) $(OBJS) -lgcc -o $@

build/skel_b.elf: $(OBJS) link.ld
	$(CC) $(LDFLAGS) -Wl,-Ttext=$(BASE_B) $(OBJS) -lgcc -o $@

build/SKEL.PRG: build/skel_a.elf build/skel_b.elf tools/mkprg.py
	CROSS=$(CROSS) $(PYTHON) tools/mkprg.py $(word 1,$^) $(word 2,$^) $(BASE_A) $(BASE_B) $@

# DSP56001 code: a56 -> object (.out) -> C header. The build fails on any
# a56 warning or error (they appear in the listing).
build/dsp_%.out: dsp/%.a56 | build
	@test -x $(A56) || { echo "a56 not found: run scripts/build-a56.sh"; exit 1; }
	cd dsp && $(abspath $(A56)) -b -o $(abspath $@) $*.a56 > $(abspath build/dsp_$*.lst) 2>&1
	@! grep -iE 'warning:|error:|^(errors|warnings)=[1-9]' build/dsp_$*.lst

build/dsp_monitor.h: build/dsp_monitor.out tools/dsp2c.py
	$(PYTHON) tools/dsp2c.py --image 512 dsp_monitor $< > $@

build/dsp_%.h: build/dsp_%.out tools/dsp2c.py
	$(PYTHON) tools/dsp2c.py --module dsp_$* $< > $@

build:
	mkdir -p build

# Keeps build/tools (the a56 assembler built by scripts/build-a56.sh).
clean:
	find build -mindepth 1 -maxdepth 1 ! -name tools -exec rm -rf {} + 2>/dev/null || true

.PHONY: all clean
.SECONDARY:
