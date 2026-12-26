#!/usr/bin/env python3
"""Translates and compiles the game's shaders, and compares what they do before and after.

usage: tests/host/latte_shader_test.py SHADERS [STEP [START]]

SHADERS is a file tools/list_shaders.py made. Every STEPth shader from START is translated by src/render/latte_shader.cpp
and compiled by xsdk's compiler, then runs both ways on random inputs: its Latte microcode on latte_interpreter.py, and
the Xenos microcode on xsdk's simulator. The exports must be equal but for rounding.
"""
import os
import pathlib
import random
import re
import struct
import subprocess
import sys
import tempfile
from collections import Counter
from multiprocessing import Pool

ROOT = pathlib.Path(__file__).resolve().parents[2]
XSDK = pathlib.Path(os.environ.get("XSDK", ROOT.parents[1] / "tools/xsdk"))
sys.path[:0] = [str(XSDK / "xenos-toolchain"), str(ROOT / "tests/host")]
import latte_interpreter as latte  # noqa: E402
from xdis import simulate  # noqa: E402

UNITS, BLOCK_SIZE, RUNS, POSITION, DEPTH = 18, 64, 6, 62, 61
RECORD_OFFSET = 6
# The alpha test the pixel shaders are made with, by GX2's number; ALPHA=6 is what the game's cut-out materials have.
ALPHA, ALWAYS, ALPHA_KIND, ALPHA_REFERENCE = int(os.environ.get("ALPHA", 7)), 7, 4, 0.4
SIZES = (64, 32, 4, 5)
FILE, WORK = None, None


def read(path):
    data, at, shaders = path.read_bytes(), 0, []
    while at < len(data):
        pixel, registers, size = struct.unpack_from("<3I", data, at)
        at += 12
        dimensions = data[at:at + UNITS]
        at += UNITS
        header = struct.unpack_from("<%dI" % registers, data, at)
        at += registers * 4
        shaders.append((pixel, header, data[at:at + size], dimensions))
        at += size
    return shaders


def colour(unit, at):
    """What a texture holds: smooth, so rounding doesn't show."""
    import math
    phase = unit * 1.7 + sum(x * k for x, k in zip(at, (1.3, 0.7, 0.9)))
    return [0.5 + 0.4 * math.sin(phase + c * 1.1) for c in range(4)]


def as_uploaded(bits):
    """The renderer's rule for constants of a shader with integer operations."""
    exponent, mantissa = bits >> 23 & 255, bits & 0x7FFFFF
    if mantissa and exponent in (0, 255):
        return float(latte.signed(bits))
    return latte.number(bits)


def fetch_locations(blob):
    """The input location each vertex fetch reads, in the program's order, from the container's patch records
    (xsdk:src/shader.c): xsc gives location 0 the usage POSITION, 1 COLOR and the others TEXCOORD."""
    words = struct.unpack(">%dI" % (len(blob) // 4), blob)
    record = words[RECORD_OFFSET] // 4
    first = record + 8 + words[record + 6] * 2
    fetches = sorted((w & 0xFFF, w >> 12 & 15, w >> 16 & 15) for w in words[first:first + words[record + 7]])
    return [0 if usage == 0 else 1 if usage == 10 else index + 2 for _, usage, index in fetches]


def field_value(field, word):
    """What latte_shader.h's LatteBitField::value gives."""
    low, width, up, signed = field[4:]
    value = (word >> low & (1 << width) - 1) << up
    if signed and value >> (up + width - 1) & 1:
        value -= 1 << (up + width)
    return float(value - (1 << 32) if value >> 31 & 1 and value > 0 else value)


def check(number):
    pixel, header, microcode, dimensions = SHADERS[number]
    container = WORK / ("%d.bin" % number)
    if not container.exists():
        return number, "not compiled", ""
    facts = [line.split() for line in (WORK / ("%d.txt" % number)).read_text().splitlines()]
    shader, blob = latte.Shader(microcode), container.read_bytes()
    integers = shader.integer_constants()
    locations = [] if pixel else fetch_locations(blob)
    fixed = [tuple(map(int, f[1:])) for f in facts if f[0] == "fixed"]
    fields = [tuple(map(int, f[1:])) for f in facts if f[0] == "field"]
    # Constants taken apart bit by bit get all sorts of bits.
    packed = {(("block", bank, index) if kind == 0 else ("register", index), channel) for kind, bank, index, channel, *_ in fields}
    outcomes = Counter()
    for run in range(RUNS):
        rng = random.Random(number * 100 + run)
        values = {}

        def constants(place):
            if place[0] == "block" and not 0 <= place[2] < BLOCK_SIZE:
                raise latte.Unknown()
            if place not in values:
                values[place] = [rng.getrandbits(32) if (place, c) in packed else rng.randrange(4) if (place, c) in integers else latte.bits(rng.uniform(-2, 2)) for c in range(4)]
                for kind, bank, index, channel, value in fixed:
                    if place == (("block", bank, index) if kind == 0 else ("register", index)):
                        values[place][channel] = value
            return values[place]

        def sizes(unit):
            return SIZES + (dimensions[unit] in (1, 3),)

        def sample(unit, at, level):
            at = list(at[:3 if dimensions[unit] else 2])
            if dimensions[unit] == 3:
                import math
                at[2] = (math.floor(at[2] + 0.5) + 0.5) / SIZES[2]
            return colour(unit, at)

        # A skinned vertex's inputs number its bones, so there they aren't below 0.
        lowest = 0 if fixed else -1.5
        inputs = [[rng.uniform(lowest, 1.5) for _ in range(4)] for _ in range(32)]
        registers, xenos = {}, {}
        if pixel:
            for i in range(header[2] & 63):
                location = header[5 + i] & 255
                if location < 16:
                    registers[i] = [latte.bits(x) for x in inputs[location]]
                    xenos[location] = inputs[location]
        else:
            for i in range(header[16]):
                registers[i + 1] = [latte.bits(x) for x in inputs[i]]
        try:
            wanted = shader.run(registers, constants, sample, sizes)
            if pixel and ALPHA != ALWAYS and (0, 0) in wanted.exports:
                a, b = wanted.exports[0, 0][3], ALPHA_REFERENCE
                if abs(a - b) < 1e-3:
                    raise latte.Unknown()
                wanted.killed = wanted.killed or not (ALPHA & 1 and a < b or ALPHA & 4 and a > b)
        except (latte.Unknown, OverflowError, ZeroDivisionError):
            outcomes["unknown"] += 1
            continue
        registers, loops, slots = {}, {}, {}
        base = next((int(f[3]) for f in facts if f[0] == "resource" and f[1] in "01" and int(f[2]) == UNITS), 0)
        for f in facts:
            if f[0] == "need" and int(f[1]) == 0:
                registers[int(f[2])] = [float(x) for x in f[4:8]]
            elif f[0] == "need" and int(f[1]) == 5:
                loops[int(f[2])] = int(f[3])
            elif f[0] == "resource" and int(f[1]) == 2:
                slots[int(f[3])] = int(f[2])
            elif f[0] == "resource" and int(f[1]) == 3:
                registers[int(f[3])] = [1.0, 1.0, 0.0, 0.0]
            elif f[0] == "constant":
                kind, bank, index, count, slot = map(int, f[1:])
                for i in range(count):
                    if kind < 2:
                        words = constants(("block", bank, index + i) if kind == 0 else ("register", index + i))
                        value = [as_uploaded(w) if ["integers", "1"] in facts else latte.number(w) for w in words]
                    elif kind == 2:
                        value = [SIZES[0], SIZES[1], 1 / SIZES[0], 1 / SIZES[1]]
                    elif kind == 3:
                        value = [1 / SIZES[2], SIZES[3], SIZES[2], 0.0]
                    elif kind == 6:
                        value = [field_value(field, constants(("block",) + field[1:3] if field[0] == 0 else ("register", field[2]))[field[3]])
                                 for field in fields[(index + i) * 4:(index + i) * 4 + 4]]
                        value += [0.0] * (4 - len(value))
                    elif kind == ALPHA_KIND:
                        value = [ALPHA_REFERENCE, 0.0, 0.0, 0.0]
                    else:
                        value = [1.0, 0.0, 0.0, 0.0]
                    registers[base + slot + i] = [float(x) for x in value]

        def fetch(slot, at):
            unit = slots[slot]
            return colour(unit, at[:3 if dimensions[unit] else 2])

        try:
            got = simulate.run(blob, xenos, registers, lambda n, f, i: inputs[locations[n]], fetch, loops)
        except (OverflowError, NotImplementedError, RuntimeError, ValueError, KeyError) as error:
            return number, "simulator: %r" % error, ""
        if pixel and wanted.killed != got.killed:
            return number, "FAIL", "killed %s, was %s" % (got.killed, wanted.killed)
        if pixel and wanted.killed:
            outcomes["killed"] += 1
            continue
        for (kind, place), want in wanted.exports.items():
            export = place
            if not pixel:
                if kind == 1 and place != 60 or kind == 2 and place >= 32:
                    continue
                semantic = header[4 + place // 4] >> place % 4 * 8 & 255 if kind == 2 else POSITION
                if kind == 2 and semantic >= 16:
                    continue
                export = semantic
            elif place > 3 and place != DEPTH:
                continue
            have = got.exports.get(export)
            channels = 1 if pixel and place == DEPTH else 4
            if have is None or any(abs(a - b) > 4e-3 * max(1, abs(a)) for a, b in list(zip(want, have))[:channels]):
                return number, "FAIL", "run %d export %d of kind %d: %s, was %s" % (
                    run, place, kind, have and [round(x, 4) for x in have], [round(x, 4) for x in want])
        outcomes["equal"] += 1
    return number, "equal" if outcomes["equal"] else "killed" if outcomes["killed"] else "unknown", ""


def main():
    global SHADERS, WORK
    path = pathlib.Path(sys.argv[1])
    step, start = (int(x) for x in (sys.argv[2:4] + ["1", "0"][len(sys.argv) - 2:])[:2])
    SHADERS = read(path)
    numbers = range(start, len(SHADERS), step)
    with tempfile.TemporaryDirectory() as folder:
        WORK = pathlib.Path(os.environ.get("WORK", folder))
        program = pathlib.Path(folder) / "latte_shader_test"
        library = XSDK / "build/host"
        subprocess.run(["g++", "-std=c++20", "-O2", "-I", XSDK / "include", "-I", ROOT / "src/render",
                        ROOT / "tests/host/latte_shader_test.cpp", ROOT / "src/render/latte_shader.cpp",
                        library / "libxsc.so", "-Wl,-rpath,%s" % library, "-o", program], check=True)
        jobs = min(3, os.cpu_count() or 1)
        parts = [subprocess.Popen([program, path, str(start + i * step), str(step * jobs), WORK], stdout=subprocess.PIPE,
                                  text=True) for i in range(jobs)]
        reasons = Counter(re.sub(r"\d+", "N", line.split(" ", 1)[1]) for part in parts for line in part.communicate()[0].splitlines()
                          if not line.startswith("RESULT"))
        for reason, count in reasons.most_common(12):
            print("%5d not compiled: %s" % (count, reason[:150]))
        with Pool(jobs) as pool:
            results = pool.map(check, numbers, 4)
    totals, vertex = Counter(), Counter()
    for number, outcome, detail in results:
        totals[outcome] += 1
        vertex[outcome] += not SHADERS[number][0]
        if outcome not in ("equal", "killed", "unknown", "not compiled") and totals[outcome] <= 12:
            print("%d %s: %s %s" % (number, "pixel" if SHADERS[number][0] else "vertex", outcome, detail))
    print("%s: %s" % ("FAIL" if totals["FAIL"] else "PASS", ", ".join("%d %s" % (n, o) for o, n in totals.most_common())))
    print("of them vertex shaders: %s" % ", ".join("%d %s" % (n, o) for o, n in vertex.most_common() if n))
    return 1 if totals["FAIL"] else 0


if __name__ == "__main__":
    sys.exit(main())
