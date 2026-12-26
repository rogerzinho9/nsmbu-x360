#!/usr/bin/env python3
"""Reports what a Wii U executable holds and what it needs: functions, imported libraries, exports and memory.

usage: tools/analyze_rpx.py FILE.rpx|FILE.rpl [--csv FUNCTIONS.csv]

It reads your own extracted copy and writes nothing from it but addresses and sizes. Function boundaries come from
nsmbu-recomp's recompiler, so the count is what recomp.py would translate. Imports are checked against the functions
nsmbu-recomp's runtime implements (its HLE() definitions).
"""
import argparse
import bisect
import collections
import csv
import os
import pathlib
import re
import struct
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
RECOMP = pathlib.Path(os.environ.get("NSMBU_RECOMP_DIR", ROOT.parent / "nsmbu-recomp"))
sys.path.insert(0, str(RECOMP / "recomp"))
from analyze import Program  # noqa: E402
from rpx import SHT_NOBITS  # noqa: E402

SHT_RPL_EXPORTS = 0x80000001
SHT_RPL_IMPORTS = 0x80000002
SHF_ALLOC = 2
MEM2_BASE = 0x10000000
LOADER_BASE = 0xC0000000


def implemented():
    """{(library, function)} the runtime defines."""
    found = set()
    for source in (RECOMP / "runtime/src").rglob("*.cpp"):
        found.update(re.findall(r"^\s*HLE\((\w+),\s*(\w+)\)", source.read_text(errors="replace"), re.M))
    return found


def imports(rpx):
    """{library: {name}} from the symbols placed in import sections."""
    needed = collections.defaultdict(set)
    for symbol in rpx.symbols:
        # Type 3 is the section's own symbol.
        if symbol.import_lib and symbol.name and symbol.type != 3:
            needed[symbol.import_lib.removesuffix(".rpl")].add(symbol.name)
    # A library can be needed with nothing named from it.
    for section in rpx.sections:
        if section.type == SHT_RPL_IMPORTS:
            needed[section.name.split("_", 1)[1].removesuffix(".rpl")]
    return needed


def exports(rpx):
    names = []
    for section in rpx.sections:
        if section.type != SHT_RPL_EXPORTS or len(section.data) < 8:
            continue
        count, = struct.unpack_from(">I", section.data)
        for i in range(count):
            address, name = struct.unpack_from(">II", section.data, 8 + 8 * i)
            # The top bit marks a thread-local.
            start = name & 0x7FFFFFFF
            names.append((address, section.data[start:section.data.index(b"\0", start)].decode("ascii", "replace")))
    return sorted(names)


def functions(program):
    """[(address, bytes)]: each entry up to the next."""
    program.discover()
    entries = set(program.call_targets) | {a for a in program.code_refs if program.in_text(a)}
    if program.in_text(program.entry):
        entries.add(program.entry)
    entries = sorted(entries)
    ends = entries[1:] + [program.text_hi]
    return list(zip(entries, (end - start for start, end in zip(entries, ends))))


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    parser.add_argument("file", type=pathlib.Path)
    parser.add_argument("--csv", type=pathlib.Path, help="write each function's address and size")
    args = parser.parse_args()
    program = Program(str(args.file))
    rpx = program.rpx

    print("sections")
    data_bytes = 0
    for section in rpx.sections:
        if not section.flags & SHF_ALLOC or not section.size:
            continue
        print("  %-22s %08X %9d bytes%s" % (section.name, section.addr, section.size,
                                            "  (zeroed)" if section.type == SHT_NOBITS else ""))
        if MEM2_BASE <= section.addr < LOADER_BASE:
            data_bytes += section.size

    found = functions(program)
    sizes = sorted(size for _, size in found)
    print("\ncode: entry %08X, %d functions, %d bytes" % (program.entry, len(found), program.text.size))
    if sizes:
        print("  median %d bytes, largest %d; %d of one instruction" %
              (sizes[len(sizes) // 2], sizes[-1], bisect.bisect_right(sizes, 4)))
    print("  addresses are upper bounds on functions: a boundary is an address something calls or points to")
    print("data: %.1f MB of MEM2 before the game allocates anything" % (data_bytes / (1 << 20)))

    done = implemented()
    needed = imports(rpx)
    total = sum(map(len, needed.values()))
    print("\ndependencies: %d libraries, %d symbols" % (len(needed), total))
    for library in sorted(needed):
        names = needed[library]
        missing = sorted(name for name in names if (library, name) not in done)
        print("  %-14s %4d used, %4d not in the runtime" % (library, len(names), len(missing)))
        for name in missing:
            print("      " + name)

    exported = exports(rpx)
    if exported:
        print("\nexports: %d" % len(exported))
        for address, name in exported:
            print("  %08X %s" % (address, name))
    if args.csv:
        with args.csv.open("w", newline="") as output:
            writer = csv.writer(output)
            writer.writerow(("address", "bytes"))
            writer.writerows(("%08X" % address, size) for address, size in found)


if __name__ == "__main__":
    main()
