# Falcon030 kernel skeleton - build an Atari PRG with a GNU m68k toolchain.

CROSS   ?= m68k-linux-gnu-
CC      := $(CROSS)gcc
PYTHON  ?= python3

CFLAGS  := -m68030 -msoft-float -O2 -fomit-frame-pointer -std=gnu11 \
           -ffreestanding -fno-builtin -fno-pic -fno-pie \
           -fno-stack-protector -fno-asynchronous-unwind-tables \
           -fno-unwind-tables -fno-common -Wall -Wextra \
           --param=min-pagesize=0
ASFLAGS := -m68030
LDFLAGS := -nostdlib -static -no-pie -Wl,--build-id=none -Wl,-T,link.ld \
           -Wl,-z,noexecstack -Wl,--no-warn-rwx-segments

# Two link addresses; their difference must not be a multiple of 2^32.
BASE_A  := 0x00000000
BASE_B  := 0x00010000

SRCS_C  := src/main.c src/kmain.c src/klib.c src/ttram.c src/mmu.c src/sched.c
SRCS_S  := src/start.S
OBJS    := $(patsubst src/%,build/%.o,$(SRCS_S) $(SRCS_C))

all: build/SKEL.PRG

build/%.c.o: src/%.c src/kernel.h | build
	$(CC) $(CFLAGS) -c $< -o $@

build/%.S.o: src/%.S | build
	$(CC) $(ASFLAGS) -c $< -o $@

build/skel_a.elf: $(OBJS) link.ld
	$(CC) $(LDFLAGS) -Wl,-Ttext=$(BASE_A) $(OBJS) -lgcc -o $@

build/skel_b.elf: $(OBJS) link.ld
	$(CC) $(LDFLAGS) -Wl,-Ttext=$(BASE_B) $(OBJS) -lgcc -o $@

build/SKEL.PRG: build/skel_a.elf build/skel_b.elf tools/mkprg.py
	CROSS=$(CROSS) $(PYTHON) tools/mkprg.py $(word 1,$^) $(word 2,$^) $(BASE_A) $(BASE_B) $@

build:
	mkdir -p build

clean:
	rm -rf build

.PHONY: all clean
