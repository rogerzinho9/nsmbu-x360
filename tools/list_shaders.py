#!/usr/bin/env python3
"""Lists every shader in your copy of the game, for make_shader_pack.py and tests/host/latte_shader_test.py.

usage: tools/list_shaders.py GAME OUTPUT        GAME: the disc's folder, with code, content and meta.

OUTPUT, little-endian: for each shader, 3 words, its kind (0 vertex, 1 pixel), its number of register words and of
microcode bytes; a byte a texture unit, its dimension; the register words; the microcode. It is made from the game, so
it stays on your computer.
"""
import pathlib
import struct
import sys

ROOT = pathlib.Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "nsmbu-recomp/recomp/shader"))
import shaderprep  # noqa: E402

UNITS, CUBE, ARRAY = 18, 2, 3
OP2_CUBE, SAMPLE_OPS, SAMPLE_LOD = 0x52, (0x10, 0x11), 0x11
LITERAL, ARRAY_COORDINATES = 253, 0xB


def dimensions(code):
    """The registers a file has don't name the textures, so their kind is told from how the shader samples them."""
    w = struct.unpack("<%dI" % (len(code) // 4), code[:len(code) // 4 * 4])
    result, samples, cube, at = [0] * UNITS, [], False, 0
    while True:
        a, b = w[at * 2], w[at * 2 + 1]
        at += 1
        kind = b >> 28 & 3
        if kind >= 2:
            i = (a & 0x3FFFFF) * 2
            end = i + ((b >> 18 & 0x7F) + 1) * 2
            while i < end:
                last = literals = 0
                while not last and i < end:
                    x, y = w[i], w[i + 1]
                    i += 2
                    last, three = x >> 31, y >> 15 & 7
                    cube |= not three and y >> 7 & 0x7FF == OP2_CUBE
                    sources = [(x & 0x1FF, x >> 10 & 3), (x >> 13 & 0x1FF, x >> 23 & 3)]
                    if three:
                        sources.append((y & 0x1FF, y >> 10 & 3))
                    literals = max([literals] + [c + 1 for s, c in sources if s == LITERAL])
                i += 2 * ((literals + 1) // 2)
        elif b >> 23 & 0x7F == 1:
            for k in range((b >> 10 & 7) + 1 + (b >> 19 & 1) * 8):
                q = w[a * 2 + k * 4:a * 2 + k * 4 + 3]
                samples.append((q[0] & 31, q[0] >> 8 & 255, q[1] >> 28, [q[2] >> (20 + 3 * j) & 7 for j in range(4)]))
        if kind < 2 and b >> 21 & 1:
            break
    for operation, unit, normalised, select in samples:
        if operation < 2 or operation == 14 or unit >= UNITS:
            continue
        if normalised == ARRAY_COORDINATES:
            result[unit] = ARRAY
        elif cube and operation in SAMPLE_OPS and select[2] < 4 and select[0] != select[2]:
            result[unit] = CUBE
    return bytes(result)


def write(game, output):
    shaders = shaderprep.game_shaders(str(game))
    with open(output, "wb") as file:
        for (kind, code), (registers, _) in shaders.items():
            file.write(struct.pack("<3I", kind, len(registers), len(code)) + dimensions(code) +
                       struct.pack("<%dI" % len(registers), *registers) + code)
    return len(shaders)


if __name__ == "__main__":
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    print("%d shaders" % write(pathlib.Path(sys.argv[1]), sys.argv[2]))
