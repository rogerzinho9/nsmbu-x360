#!/usr/bin/env python3
"""Sends each function's jumps forward into another function through a trampoline behind it, in the linked ELF.

usage: tools/tail_branches.py ELF

A call made last is a plain branch. Xenia finds a function's end by reading on from its start, and takes a branch
forward for one within the function: it goes on to the target, and past it to what that jumps to, and translates
hundreds of KB as one function, which made X360 Mobile write past its buffer. A branch back past the start does end one.
The trampolines are the linker's own way round for far branches, through r12 and ctr, which are free at a call. They go
in the room src/tail_island_low.c and src/tail_island_high.c leave. A console runs either form.
"""
import bisect
import pathlib
import struct
import sys

REACH = 1 << 25
ISLANDS = ("tail_island_low", "tail_island_high")


def main():
    path = pathlib.Path(sys.argv[1])
    data = bytearray(path.read_bytes())
    phoff, shoff = struct.unpack_from(">2I", data, 28)
    phsize, phcount, shsize, shcount = struct.unpack_from(">4H", data, 42)
    segments = [struct.unpack_from(">8I", data, phoff + i * phsize) for i in range(phcount)]
    sections = [struct.unpack_from(">10I", data, shoff + i * shsize) for i in range(shcount)]
    code = next(s for s in segments if s[0] == 1 and s[6] & 1)

    def place(address):
        return code[1] + address - code[2]

    def word(address):
        return struct.unpack_from(">I", data, place(address))[0]

    table = next(s for s in sections if s[1] == 2)
    names = sections[table[6]]
    functions, islands = set(), {}
    for at in range(table[4], table[4] + table[5], 16):
        name, value, _, info, _, section = struct.unpack_from(">3I2BH", data, at)
        if section == 0 or section >= shcount or not sections[section][2] & 4:
            continue
        if info & 15 == 2:
            functions.add(value)
        text = data[names[4] + name:data.index(0, names[4] + name)].decode()
        if text.startswith("tail_island"):
            islands[text] = value
    starts = sorted(functions)
    text = next(s for s in sections if s[3] <= starts[0] < s[3] + s[5] and s[2] & 4)
    ends = starts[1:] + [text[3] + text[5]]
    rooms = [[islands[name], islands[name + "_end"], {}] for name in ISLANDS]
    if any(word(a) for start, end, _ in rooms for a in range(start, end, 4)):
        sys.exit("tail_branches: the islands are filled already; link again first")

    moved = 0
    for start, end in zip(starts, ends):
        for at in range(start, end, 4):
            instruction = word(at)
            if instruction >> 26 != 18 or instruction & 3:
                continue
            target = at + ((instruction & 0x3FFFFFC) ^ 0x2000000) - 0x2000000
            if target < end:
                continue
            # The linker's own trampoline is taken to where it goes.
            if target not in functions:
                high, low, to_ctr, jump = (word(target + 4 * i) for i in range(4))
                if (high >> 16, low >> 16, to_ctr, jump) != (0x3D80, 0x398C, 0x7D8903A6, 0x4E800420):
                    sys.exit("tail_branches: %08X jumps to %08X, which isn't a function" % (at, target))
                target = ((high & 0xFFFF) << 16) + ((low & 0xFFFF) ^ 0x8000) - 0x8000 & 0xFFFFFFFF
            for room in rooms:
                if room[0] < start and at - room[0] < REACH:
                    break
            else:
                sys.exit("tail_branches: no island behind %08X in reach" % at)
            if target not in room[2]:
                to = room[0] + 16 * len(room[2])
                if to + 16 > room[1]:
                    sys.exit("tail_branches: an island is full")
                room[2][target] = to
                struct.pack_into(">4I", data, place(to), 0x3D800000 | (target + 0x8000 >> 16) & 0xFFFF,
                                 0x398C0000 | target & 0xFFFF, 0x7D8903A6, 0x4E800420)
            struct.pack_into(">I", data, place(at), 0x48000000 | (room[2][target] - at) & 0x3FFFFFC)
            moved += 1
    path.write_bytes(data)
    print("tail_branches: %d jumps through %d and %d trampolines" % (moved, len(rooms[0][2]), len(rooms[1][2])))


if __name__ == "__main__":
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    main()
