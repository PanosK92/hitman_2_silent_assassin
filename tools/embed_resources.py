"""Puts the RCDATA files of Windows resource scripts into a Linux program: an assembly file with the bytes and a C++ list of them."""
from pathlib import Path
import argparse
import re


def entries(script, defines):
    active = [True]
    for line in script.read_text(encoding="utf-8").splitlines():
        line = line.strip()
        if match := re.match(r"#\s*(ifdef|ifndef)\s+(\w+)", line):
            active.append((match[2] in defines) == (match[1] == "ifdef"))
        elif re.match(r"#\s*else", line):
            active[-1] = not active[-1]
        elif re.match(r"#\s*endif", line):
            active.pop()
        elif all(active) and (match := re.match(r'(\w+)\s+RCDATA\s+"([^"]+)"', line)):
            yield match[1], match[2]


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("scripts", nargs="+", type=Path)
    parser.add_argument("--out", required=True, type=Path)
    parser.add_argument("--define", action="append", default=[])
    parser.add_argument("--include", action="append", default=[], type=Path)
    args = parser.parse_args()
    assembly, declarations, rows = ['.section .rodata'], [], []
    for script in args.scripts:
        for name, file in entries(script, args.define):
            folders = [script.parent, *args.include]
            path = next((folder / file for folder in folders if (folder / file).is_file()), None)
            if not path:
                raise SystemExit(f"{script}: {file} was not found")
            symbol = f"embedded_{len(rows)}"
            assembly += [".balign 16", f".globl {symbol}", f"{symbol}:", f'.incbin "{path.resolve().as_posix()}"', f".globl {symbol}_end", f"{symbol}_end:", ".byte 0"]
            declarations.append(f'extern "C" const unsigned char {symbol}[], {symbol}_end[];')
            label = "nullptr, " + name if name.isdigit() else f'"{name}", 0'
            rows.append(f"    {{{label}, {symbol}, {symbol}_end}},")
    assembly += ['.section .note.GNU-stack,"",@progbits', ""]
    args.out.mkdir(parents=True, exist_ok=True)
    (args.out / "embedded.S").write_text("\n".join(assembly), encoding="utf-8", newline="\n")
    listing = ['#include "linux/embedded.h"', *declarations, "const Embedded_file embedded_files[] =", "{", *rows, "    {nullptr, 0, nullptr, nullptr},", "};", ""]
    (args.out / "embedded.cpp").write_text("\n".join(listing), encoding="utf-8", newline="\n")


if __name__ == "__main__":
    main()
