#!/usr/bin/env python3
"""Makes smaller copies of the game's archives, so that they take less memory once unpacked.

usage: tools/shrink_assets.py CONTENT OUTPUT        CONTENT: the game's content folder, only read. OUTPUT: gets the
archives that changed, under the same names; copy them over the ones the console has.

The archives hold each shader twice: compiled, in a .sharcfb, and as source text, in a .sharc whose table of variations the
game does read. The text goes, as neither the Wii U nor this port compiles it; the tables stay. Shader files are then put
closer together: only models and textures need the 8 KB the archives align everything to.

The world map draws nine worlds in one scene. What only the GPU reads of their models is moved to one file, worlds.gpu,
beside the archives, and the places that pointed to it get addresses in it (include/x360_streamed_data.h).
"""
import concurrent.futures
import ctypes
import operator
import pathlib
import struct
import subprocess
import sys
import tempfile

HERE = pathlib.Path(__file__).resolve().parent
SHADER_ALIGNMENT = 0x100
GPU_ALIGNMENT = 0x2000
# As in include/x360_streamed_data.h.
GPU_BASE, STREAMED_MARK, GEOMETRY_MARK = 0x30000000, b"XFIX", b"WGEO"
library = None


def load_library(path):
    global library
    library = ctypes.CDLL(str(path))


def unpack(data):
    size = struct.unpack(">I", data[4:8])[0]
    out = ctypes.create_string_buffer(size)
    if library.yaz0_unpack(data, len(data), out, size) != size:
        raise ValueError("bad Yaz0")
    return out.raw


def pack(data, alignment):
    out = ctypes.create_string_buffer(len(data) + len(data) // 8 + 32)
    size = library.yaz0_pack(data, len(data), alignment, out)
    return out.raw[:size]


def strip_sharc(data):
    """The same .sharc with every source's text empty."""
    if data[:4] != b"AAHS":
        return data
    word = lambda at: struct.unpack("<I", data[at : at + 4])[0]
    programs = 20 + word(16)
    codes = programs + word(programs)
    if word(8) != len(data) or codes + word(codes) != len(data):
        raise ValueError("a .sharc of another form")
    at, kept = codes + 8, b""
    for _ in range(word(codes + 4)):
        size, name, text, raw = struct.unpack("<4I", data[at : at + 16])
        if 16 + name + text != size:
            raise ValueError("a source of another form")
        kept += struct.pack("<4I", 16 + name + 1, name, 1, 1) + data[at + 16 : at + 16 + name] + b"\0"
        at += size
    if at != len(data):
        raise ValueError("bytes left after the sources")
    out = data[:codes] + struct.pack("<2I", 8 + len(kept), word(codes + 4)) + kept
    return out[:8] + struct.pack("<I", len(out)) + out[12:]


def shrink_sarc(data):
    header, = struct.unpack(">H", data[4:6])
    start, = struct.unpack(">I", data[12:16])
    count, = struct.unpack(">H", data[header + 6 : header + 8])
    nodes = header + 12
    names = nodes + 16 * count + 8
    table = bytearray(data[:start])
    files, changed = [], False
    for i in range(count):
        _, name, begin, end = struct.unpack(">4I", data[nodes + 16 * i : nodes + 16 * i + 16])
        at = names + (name & 0xFFFFFF) * 4
        label = data[at : data.index(b"\0", at)] if name else b""
        body = data[start + begin : start + end]
        new = body
        if body[:4] == b"SARC":
            new = shrink_sarc(body)
        elif label.endswith(b".sharc"):
            new = strip_sharc(body)
        changed |= new != body
        shader = body[:4] in (b"AAHS", b"BAHS")
        # The start of the data is itself aligned to what the archive was made with.
        alignment = SHADER_ALIGNMENT if shader else max(SHADER_ALIGNMENT, (start + begin) & -(start + begin))
        files.append((not shader, begin, i, new, min(alignment, 0x2000)))
    if not changed:
        return data
    out = bytearray()
    for _, _, i, body, alignment in sorted(files, key=lambda item: item[:3]):
        while (start + len(out)) % alignment:
            out += bytes(alignment - (start + len(out)) % alignment)
        table[nodes + 16 * i + 8 : nodes + 16 * i + 16] = struct.pack(">2I", len(out), len(out) + len(body))
        out += body
    table[8:12] = struct.pack(">I", start + len(out))
    return bytes(table) + bytes(out)


def models(data):
    """A .bfres's buffers and textures: (place, kind, start, bytes), each place holding the start less its own offset."""
    word = lambda at: struct.unpack(">I", data[at : at + 4])[0]
    target = lambda at: at + struct.unpack(">i", data[at : at + 4])[0] if word(at) else 0

    def group(at):
        return [target(at + 8 + 16 * i + 12) for i in range(1, word(at + 4) + 1)] if at else []

    def buffer(at):
        frames = max(1, struct.unpack(">H", data[at + 0xE : at + 0x10])[0])
        return at + 0x14, "buffer", target(at + 0x14), word(at + 4) * frames

    def tagged(at, tag):
        if data[at : at + 4] != tag:
            raise ValueError("a model of another form")
        return at

    found = []
    for model in group(target(0x20)):
        tagged(model, b"FMDL")
        first = target(model + 0x10)
        for i in range(struct.unpack(">H", data[model + 0x20 : model + 0x22])[0]):
            vertices = tagged(first + 0x20 * i, b"FVTX")
            buffers = target(vertices + 0x18)
            found += [buffer(buffers + 0x18 * k) for k in range(data[vertices + 5])]
        for shape in group(target(model + 0x14)):
            meshes = target(tagged(shape, b"FSHP") + 0x24)
            found += [buffer(target(meshes + 0x1C * k + 0x14)) for k in range(data[shape + 0x17])]
    for texture in group(target(0x24)):
        tagged(texture, b"FTEX")
        found.append((texture + 0xB0, "image", target(texture + 0xB0), word(texture + 0x24)))
        if word(texture + 0x2C):
            found.append((texture + 0xB4, "levels", target(texture + 0xB4), word(texture + 0x2C)))
    return found


def split_world(whole, gpu):
    """A world's archive without its models' GPU data, which goes to the end of gpu: all vertices and indices first, so
    that the port reads them in one go, then the textures. Also returns where those vertices and indices begin and end."""
    header, = struct.unpack(">H", whole[4:6])
    start, = struct.unpack(">I", whole[12:16])
    count, = struct.unpack(">H", whole[header + 6 : header + 8])
    table, out, places = bytearray(whole[:start]), bytearray(), []
    moved = {}

    def move(textures):
        for i in range(count):
            begin, end = struct.unpack(">2I", whole[header + 12 + 16 * i + 8 : header + 12 + 16 * i + 16])
            data = whole[start + begin : start + end]
            for _, kind, at, size in models(data) if data[:4] == b"FRES" else ():
                # A texture's levels come right after its image, as the port reads both at once.
                if (kind != "buffer") == textures and (i, kind, at) not in moved:
                    gpu.extend(bytes(-len(gpu) % (GPU_ALIGNMENT if textures else 0x40)))
                    moved[i, kind, at] = GPU_BASE + len(gpu)
                    gpu.extend(data[at : at + size])

    geometry = len(gpu)
    move(False)
    geometry_end = len(gpu)
    move(True)
    for i in range(count):
        node = header + 12 + 16 * i
        begin, end = struct.unpack(">2I", whole[node + 8 : node + 16])
        body = bytearray(whole[start + begin : start + end])
        out += bytes(-(start + len(out)) % GPU_ALIGNMENT)
        if body[:4] == b"FRES":
            data = bytes(body)
            parts = models(data)
            cut = min(part[2] for part in parts)
            covered = cut
            for _, _, at, size in sorted(parts, key=lambda part: part[2]):
                if at > covered and data[covered:at].strip(b"\0"):
                    raise ValueError("something else is among the GPU's data")
                covered = max(covered, at + size)
            if data[covered:].strip(b"\0") or any(part[0] >= cut for part in parts):
                raise ValueError("something else is after the GPU's data")
            for place, kind, at, size in parts:
                body[place : place + 4] = struct.pack(">I", moved[i, kind, at])
                places.append(start + len(out) + place)
            del body[cut:]
            body[12:16] = struct.pack(">I", cut)
        table[node + 8 : node + 16] = struct.pack(">2I", len(out), len(out) + len(body))
        out += body
    out += bytes(-(start + len(out)) % 4)
    out += struct.pack(">%dI" % len(places), *places) + struct.pack(">I", len(places)) + STREAMED_MARK
    table[8:12] = struct.pack(">I", start + len(out))
    return bytes(table) + bytes(out), geometry, geometry_end


def sums(gpu):
    """What src/render/streamed_data.cpp tells a block that came wrong by: a sum of each 64 KB, with zeros past the end."""
    block, step, out = 0x10000, 0x9E3779B1, []
    powers = [pow(step, block // 4 - 1 - i, 1 << 32) for i in range(block // 4)]
    for at in range(0, len(gpu), block):
        words = struct.unpack(">%dI" % (block // 4), bytes(gpu[at : at + block]).ljust(block, b"\0"))
        out.append(sum(map(operator.mul, words, powers)) & 0xFFFFFFFF)
    return struct.pack(">%dI" % (len(out) + 1), len(out), *out)


def split_worlds(content, output):
    # The file starts with a list of where each world's vertices and indices are in it.
    folder, gpu, before, after = pathlib.Path("Common/course_select"), bytearray(GPU_ALIGNMENT), 0, 0
    geometry = []
    (output / folder).mkdir(parents=True, exist_ok=True)
    for path in sorted((content / folder).glob("CS_W[0-9]*.szs")):
        data = path.read_bytes()
        whole = unpack(data)
        try:
            new, *part = split_world(whole, gpu)
            geometry.append(part)
        except ValueError as error:
            sys.exit("shrink_assets: %s: %s" % (path, error))
        (output / folder / path.name).write_bytes(pack(new, struct.unpack(">I", data[8:12])[0]))
        before, after = before + len(whole), after + len(new)
    struct.pack_into(">4sI%dI" % (2 * len(geometry)), gpu, 0, GEOMETRY_MARK, len(geometry), *sum(geometry, []))
    (output / folder / "worlds.gpu").write_bytes(gpu)
    (output / folder / "worlds.gpu.sum").write_bytes(sums(gpu))
    print("shrink_assets: the worlds, %d KB, are %d KB and a file of %d KB" % (before >> 10, after >> 10, len(gpu) >> 10))


def shrink_file(source, target):
    data = source.read_bytes()
    if data[:4] != b"Yaz0":
        return None
    whole = unpack(data)
    if whole[:4] != b"SARC":
        return None
    new = shrink_sarc(whole)
    if new == whole:
        return None
    packed = pack(new, struct.unpack(">I", data[8:12])[0])
    if unpack(packed) != new:
        raise ValueError("packing failed")
    target.parent.mkdir(parents=True, exist_ok=True)
    target.write_bytes(packed)
    return len(whole), len(new)


def main():
    content, output = map(pathlib.Path, sys.argv[1:3])
    with tempfile.TemporaryDirectory() as folder:
        built = pathlib.Path(folder) / "yaz0.so"
        subprocess.run(["cc", "-O2", "-shared", "-fPIC", "-o", str(built), str(HERE / "yaz0.c")], check=True)
        load_library(built)
        split_worlds(content, output)
        sources = sorted(path for path in content.rglob("*.szs") if not path.match("CS_W[0-9]*.szs"))
        before = after = changed = 0
        with concurrent.futures.ProcessPoolExecutor(3, initializer=load_library, initargs=(built,)) as pool:
            jobs = {pool.submit(shrink_file, path, output / path.relative_to(content)): path for path in sources}
            for job in concurrent.futures.as_completed(jobs):
                try:
                    sizes = job.result()
                except Exception as error:
                    sys.exit("shrink_assets: %s: %s" % (jobs[job], error))
                if sizes:
                    changed, before, after = changed + 1, before + sizes[0], after + sizes[1]
    print("shrink_assets: %d of %d archives changed, %d KB unpacked to %d KB" % (changed, len(sources), before >> 10, after >> 10))


if __name__ == "__main__":
    main()
