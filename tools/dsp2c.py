#!/usr/bin/env python3
"""Convert an a56 object file (a56.out format) into a C header.

usage: dsp2c.py --image <words> <name> <file.out>   full P image from P:0
       dsp2c.py --module <name> <file.out>          contiguous P block

a56.out lines: "P <addr> <word>" for code, "I <value> <symbol>" for symbols.
Every symbol is exported as #define <NAME>_<SYMBOL> (upper case).
"""
import sys


def parse(path):
    code, syms = {}, {}
    with open(path) as f:
        for line in f:
            parts = line.split()
            if len(parts) != 3:
                continue
            kind, a, b = parts
            if kind == "P":
                code[int(a, 16)] = int(b, 16)
            elif kind == "I":
                syms[b] = int(a, 16)
            else:
                sys.exit(f"{path}: unsupported memory space {kind}")
    if not code:
        sys.exit(f"{path}: no P memory content")
    return code, syms


def main():
    if len(sys.argv) < 4:
        sys.exit(__doc__)
    mode = sys.argv[1]
    if mode == "--image":
        size, name, path = int(sys.argv[2], 0), sys.argv[3], sys.argv[4]
    elif mode == "--module":
        size, name, path = None, sys.argv[2], sys.argv[3]
    else:
        sys.exit(__doc__)

    code, syms = parse(path)
    lo, hi = min(code), max(code)
    if mode == "--image":
        if hi >= size:
            sys.exit(f"{path}: P:{hi:04x} beyond the {size}-word image")
        base, words = 0, [code.get(a, 0) for a in range(size)]
    else:
        missing = [a for a in range(lo, hi + 1) if a not in code]
        if missing:
            sys.exit(f"{path}: module is not contiguous (hole at P:{missing[0]:04x})")
        base, words = lo, [code[a] for a in range(lo, hi + 1)]

    up = name.upper()
    out = [f"/* Generated from {path} by tools/dsp2c.py - do not edit. */",
           f"#define {up}_ADDR 0x{base:04X}u",
           f"#define {up}_LEN {len(words)}u"]
    for sym, val in sorted(syms.items()):
        out.append(f"#define {up}_{sym.upper()} 0x{val:06X}u")
    out.append(f"static const uint32_t {name}[{len(words)}] = {{")
    for i in range(0, len(words), 8):
        out.append("    " + ", ".join(f"0x{w:06X}" for w in words[i:i + 8]) + ",")
    out.append("};")
    print("\n".join(out))


if __name__ == "__main__":
    main()
