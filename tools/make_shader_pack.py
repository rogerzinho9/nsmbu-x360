#!/usr/bin/env python3
"""Compiles and optimises your copy of the game's shaders for the 360, ahead of playing.

usage: tools/make_shader_pack.py GAME OUTPUT [LOG...]

GAME is the disc's folder, with code, content and meta. OUTPUT, shaders.bin, goes beside the .xex. LOGs are the game's
own, nsmbu_game.log: a shader it used in a way this didn't foresee is in them, and is made that way too, so play once,
then make it again with the log. The file is made from the game, so it stays with your copy; don't share it.
"""
import os
import pathlib
import re
import struct
import subprocess
import sys
import tempfile

import list_shaders

ROOT = pathlib.Path(__file__).resolve().parents[1]
XSDK = pathlib.Path(os.environ.get("XSDK", ROOT.parents[1] / "tools/xsdk"))
MAGIC = 0x4E535031
CODE = re.compile(rb"shader (header|code) ([0-9A-F]{16}) (\d) ([0-9A-F]+) ([0-9A-F]+)")
VARIANT = re.compile(rb"shader variant ([0-9A-F]{16} \d \d \d+ [0-9A-F]+ [0-9A-F,]+ [-0-9A-F:,]+)")


def variants(logs, kept):
    """Those of the logs and of earlier runs."""
    lines = set(kept.read_text().splitlines()) if kept.exists() else set()
    for log in logs:
        lines |= {found.decode() for found in VARIANT.findall(pathlib.Path(log).read_bytes())}
    kept.write_text("".join(line + "\n" for line in sorted(lines)))
    return len(lines)


def add_logged(logs, shaders):
    """Adds the shaders the logs have the microcode of: the layouts' are made by the game and in none of its files."""
    parts = {}
    for log in logs:
        for what, key, kind, at, words in CODE.findall(pathlib.Path(log).read_bytes()):
            pieces = parts.setdefault((key, int(kind)), {}).setdefault(what, [])
            # One microcode is used with several headers, each logged from its start.
            if int(at, 16) == 0 or not pieces:
                pieces.append({})
            pieces[-1][int(at, 16)] = bytes.fromhex(words.decode())
    have, codes, data, at = set(), {}, shaders.read_bytes(), 0
    while at < len(data):
        kind, registers, size = struct.unpack_from("<3I", data, at)
        words = at + 12 + list_shaders.UNITS
        code = words + registers * 4
        have.add((kind, struct.unpack_from("<%dI" % registers, data, words), data[code:code + size]))
        codes[code_hash(data[code:code + size])] = data[code:code + size]
        at = code + size
    added = 0
    with open(shaders, "ab") as file:
        for (key, kind), found in parts.items():
            # A microcode the pack had is not logged again.
            code = next((code for code in map(join, found.get(b"code", [])) if code_hash(code) == int(key, 16)), codes.get(int(key, 16)))
            for header in map(join, found.get(b"header", [])):
                registers = struct.unpack(">%dI" % (len(header) // 4), header)
                if not code or not registers or (kind, registers, code) in have:
                    continue
                have.add((kind, registers, code))
                file.write(struct.pack("<3I", kind, len(registers), len(code)) + list_shaders.dimensions(code) +
                           struct.pack("<%dI" % len(registers), *registers) + code)
                added += 1
    return added


def join(pieces):
    """The bytes of a shader's lines; none if the log lost one."""
    joined = b""
    for place, piece in sorted(pieces.items()):
        if place * 4 != len(joined):
            return b""
        joined += piece
    return joined


def code_hash(code):
    """src/render/shader_pack.h's shader_hash."""
    value = 0xCBF29CE484222325
    code += bytes(-len(code) % 8)
    for word in struct.unpack(">%dI" % (len(code) // 4), code):
        value = (value ^ word) * 0x100000001B3 & 0xFFFFFFFFFFFFFFFF
        value ^= value >> 29
    return value


def keep_old(pack, records):
    """The shaders of a pack of version 2, from before they were kept in a file of their own."""
    data = pack.read_bytes() if pack.exists() and not records.exists() else b""
    if len(data) < 16 or struct.unpack_from(">2I", data) != (MAGIC, 2):
        return
    with open(records, "wb") as file:
        for i in range(struct.unpack_from(">I", data, 8)[0]):
            key, at, size = struct.unpack_from(">Q2I", data, 16 + i * 16)
            words = struct.unpack_from(">%dI" % (size // 4), data, at)
            file.write(struct.pack("<Q4I%dI" % len(words), key, 0, 0, len(words), 0, *words))


def main():
    if len(sys.argv) < 3:
        sys.exit(__doc__)
    game, output = pathlib.Path(sys.argv[1]), pathlib.Path(sys.argv[2])
    shaders, seen, made = (output.with_suffix(end) for end in (".list", ".variants", ".records"))
    keep_old(output, made)
    if not shaders.exists():
        print("%d shaders in the game" % list_shaders.write(game, shaders))
    print("%d shaders more in the logs" % add_logged(sys.argv[3:], shaders))
    print("%d variants seen in play" % variants(sys.argv[3:], seen))
    with tempfile.TemporaryDirectory() as folder:
        folder = pathlib.Path(folder)
        program, library = folder / "maker", XSDK / "build/host"
        subprocess.run(["g++", "-std=c++20", "-O2", "-I", XSDK / "include", "-I", ROOT / "src/render",
                        ROOT / "tools/shader_pack_maker.cpp", ROOT / "src/render/shader_pack.cpp",
                        ROOT / "src/render/latte_shader.cpp", library / "libxsc.so", "-lm",
                        "-Wl,-rpath,%s" % library, "-o", program], check=True)
        jobs = max(1, (os.cpu_count() or 2) - 1)
        parts = [folder / str(i) for i in range(jobs)]
        running = [subprocess.Popen([program, shaders, seen, str(i), str(jobs), part, made], stdout=subprocess.PIPE, text=True)
                   for i, part in enumerate(parts)]
        counts = [[int(x) for x in process.communicate()[0].split()] for process in running]
        if any(process.returncode for process in running):
            sys.exit("shader_pack_maker failed")
        joined = subprocess.run([program, "join", output, made, *parts], check=True, stdout=subprocess.PIPE, text=True)
    count, known, packed, size = joined.stdout.split()
    print("%s: %s shaders and %s translations, %s KB of %s; %d can't be done, %d left as they are for taking too long" % (
        output, count, known, packed, size, sum(c[1] for c in counts), sum(c[2] for c in counts)))


if __name__ == "__main__":
    main()
