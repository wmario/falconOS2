#!/bin/sh
# Build the a56 DSP56001 assembler (XboxDev/a56, pinned commit) into
# build/tools/a56. Requires git, a C compiler and bison.
set -e
cd "$(dirname "$0")/.."

REPO=https://github.com/XboxDev/a56.git
COMMIT=3ef0e0955a19ba42c45444bb2fcc4b6d7ba762c8
SRC=build/tools/a56-src

mkdir -p build/tools
if [ ! -d "$SRC/.git" ]; then
    git clone -q "$REPO" "$SRC"
fi
git -C "$SRC" checkout -q "$COMMIT"
make -C "$SRC" CC=cc HOSTCC=cc "YACC=bison -y" CCDEFS= "DEBUG=-O -std=gnu89" > build/tools/a56-build.log 2>&1
cp "$SRC/a56" build/tools/a56
echo "build/tools/a56 ready"
