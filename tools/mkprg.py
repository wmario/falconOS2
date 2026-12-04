#!/usr/bin/env python3
"""Build an Atari TOS PRG executable from two ELF links of the same program.

The program is linked at two different text addresses (base A and base B).
Every 32-bit word whose value differs by exactly (B - A) between both images
is an absolute address and gets an entry in the TOS relocation table.

usage: mkprg.py <elf_a> <elf_b> <base_a> <base_b> <out.prg>
Environment: CROSS (toolchain prefix, default m68k-linux-gnu-)
"""
import os
import struct
import subprocess
import sys
import tempfile

CROSS = os.environ.get("CROSS", "m68k-linux-gnu-")


def symbols(elf):
    out = subprocess.run([CROSS + "nm", elf], check=True,
                         capture_output=True, text=True).stdout
    syms = {}
    for line in out.splitlines():
        parts = line.split()
        if len(parts) == 3:
            syms[parts[2]] = int(parts[0], 16)
    return syms


def image(elf):
    with tempfile.NamedTemporaryFile(suffix=".bin", delete=False) as tmp:
        path = tmp.name
    try:
        subprocess.run([CROSS + "objcopy", "-O", "binary",
                        "--only-section=.text", "--only-section=.data",
                        elf, path], check=True)
        with open(path, "rb") as f:
            return f.read()
    finally:
        os.unlink(path)


def main():
    if len(sys.argv) != 6:
        sys.exit(__doc__)
    elf_a, elf_b, base_a, base_b, out = sys.argv[1:]
    base_a, base_b = int(base_a, 0), int(base_b, 0)
    delta = base_b - base_a

    sa, sb = symbols(elf_a), symbols(elf_b)
    if sa["__text_start"] != base_a or sb["__text_start"] != base_b:
        sys.exit("unexpected text base addresses")
    tsize = sa["__data_start"] - sa["__text_start"]
    dsize = sa["__data_end"] - sa["__data_start"]
    bsize = sa["__bss_end"] - sa["__bss_start"]

    img_a, img_b = image(elf_a), image(elf_b)
    size = tsize + dsize
    img_a = img_a[:size].ljust(size, b"\0")
    img_b = img_b[:size].ljust(size, b"\0")

    relocs = []
    i = 0
    while i + 4 <= size:
        if img_a[i:i + 4] != img_b[i:i + 4]:
            va = struct.unpack(">I", img_a[i:i + 4])[0]
            vb = struct.unpack(">I", img_b[i:i + 4])[0]
            if (vb - va) & 0xFFFFFFFF == delta:
                if va < base_a or va > sa["__bss_end"]:
                    sys.exit(f"reloc at {i:#x} points outside image: {va:#x}")
                relocs.append(i)
                i += 4
                continue
        i += 2

    # Rebase both images to address 0 (TOS adds the load address) and check
    # that they are now identical: any leftover difference is unrelocatable.
    def rebase(img, base):
        body = bytearray(img)
        for r in relocs:
            v = struct.unpack(">I", body[r:r + 4])[0] - base
            body[r:r + 4] = struct.pack(">I", v & 0xFFFFFFFF)
        return body

    body = rebase(img_a, base_a)
    if body != rebase(img_b, base_b):
        diff = next(k for k in range(size) if body[k] != rebase(img_b, base_b)[k])
        sys.exit(f"unrelocatable difference at offset {diff:#x}")

    table = bytearray()
    if relocs:
        table += struct.pack(">I", relocs[0])
        prev = relocs[0]
        for r in relocs[1:]:
            dist = r - prev
            while dist > 254:
                table.append(1)
                dist -= 254
            table.append(dist)
            prev = r
        table.append(0)
    else:
        table += struct.pack(">I", 0)

    # PRG header: magic, text, data, bss, symbols, reserved, prgflags, absflag
    header = struct.pack(">HIIIIIIH", 0x601A, tsize, dsize, bsize, 0, 0, 0, 0)
    with open(out, "wb") as f:
        f.write(header + bytes(body) + bytes(table))
    print(f"{out}: text={tsize} data={dsize} bss={bsize} relocs={len(relocs)}")


if __name__ == "__main__":
    main()
