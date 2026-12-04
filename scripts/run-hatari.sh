#!/bin/sh
# Run build/SKEL.PRG in Hatari as a Falcon030 with MMU emulation.
# usage: scripts/run-hatari.sh [ttram_MiB] [extra hatari args...]
#   HEADLESS=1  run without a window (console + NatFeats output on stdout/stderr)
#   ROM=...     TOS image (default: rom/etos512us.img)
set -e
cd "$(dirname "$0")/.."

TTRAM=${1:-0}
[ $# -gt 0 ] && shift
ROM=${ROM:-rom/etos512us.img}

mkdir -p build/hd
cp build/SKEL.PRG build/hd/SKEL.PRG

if [ "$TTRAM" -gt 0 ]; then ADDR24=off; else ADDR24=on; fi

if [ -n "$HEADLESS" ]; then
    export SDL_VIDEODRIVER=dummy SDL_AUDIODRIVER=dummy
    EXTRA="--run-vbls ${VBLS:-1500} --fast-forward on"
fi

exec hatari --machine falcon --cpulevel 3 --cpuclock 16 --mmu on --fpu none --dsp emu \
    --cpu-exact on --addr24 "$ADDR24" --tos "$ROM" --memsize 14 --ttram "$TTRAM" \
    --natfeats on --conout 2 --sound off --harddrive build/hd \
    --auto 'C:\SKEL.PRG' $EXTRA "$@"
