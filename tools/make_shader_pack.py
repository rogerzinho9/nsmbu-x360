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
            parts.setdefault((key, int(kind)), {}).setdefault(what, {})[int(at, 16)] = bytes.fromhex(words.decode())
    have, data, at = set(), shaders.read_bytes(), 0
    while at < len(data):
        kind, registers, size = struct.unpack_from("<3I", data, at)
        code = at + 12 + list_shaders.UNITS + registers * 4
        have.add((kind, data[code:code + size]))
        at = code + size
    added = 0
    with open(shaders, "ab") as file:
        for (key, kind), found in parts.items():
            if len(found) < 2:
                continue
            whole = []
            for pieces in (found[b"header"], found[b"code"]):
                joined = b""
                for place, piece in sorted(pieces.items()):
                    # A line the log lost leaves a hole.
                    joined = joined + piece if place * 4 == len(joined) else b""
                whole.append(joined)
            header, code = whole
            if code_hash(code) != int(key, 16) or (kind, code) in have:
                continue
            registers = struct.unpack(">%dI" % (len(header) // 4), header)
            file.write(struct.pack("<3I", kind, len(registers), len(code)) + list_shaders.dimensions(code) +
                       struct.pack("<%dI" % len(registers), *registers) + code)
            added += 1
    return added


def code_hash(code):
    """src/render/shader_pack.h's shader_hash."""
    value = 0xCBF29CE484222325
    for word in struct.unpack(">%dI" % (len(code) // 4), code):
        value = (value ^ word) * 0x100000001B3 & 0xFFFFFFFFFFFFFFFF
        value ^= value >> 29
    return value


def records(path):
    data, at = path.read_bytes(), 0
    while at < len(data):
        high, low, words = struct.unpack_from("<3I", data, at)
        at += 12
        yield high << 32 | low, struct.pack(">%dI" % words, *struct.unpack_from("<%dI" % words, data, at))
        at += words * 4


def main():
    if len(sys.argv) < 3:
        sys.exit(__doc__)
    game, output = pathlib.Path(sys.argv[1]), pathlib.Path(sys.argv[2])
    shaders, seen = output.with_suffix(".list"), output.with_suffix(".variants")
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
        running = [subprocess.Popen([program, shaders, seen, str(i), str(jobs), part], stdout=subprocess.PIPE, text=True)
                   for i, part in enumerate(parts)]
        counts = [[int(x) for x in process.communicate()[0].split()] for process in running]
        if any(process.returncode for process in running):
            sys.exit("shader_pack_maker failed")
        packed = dict(sorted(item for part in parts for item in records(part)))
    offset, table, blobs = 16 + 16 * len(packed), [], []
    for key, blob in packed.items():
        table.append(struct.pack(">Q2I", key, offset, len(blob)))
        blobs.append(blob)
        offset += len(blob)
    version = int(re.search(r"SHADER_PACK_VERSION = (\d+)", (ROOT / "src/render/shader_pack.h").read_text())[1])
    output.write_bytes(struct.pack(">4I", MAGIC, version, len(packed), 0) + b"".join(table + blobs))
    print("%s: %d shaders, %d KB; %d can't be done, %d left as they are for taking too long" % (
        output, len(packed), offset // 1024, sum(c[1] for c in counts), sum(c[2] for c in counts)))


if __name__ == "__main__":
    main()
