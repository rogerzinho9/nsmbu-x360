#!/usr/bin/env python3
"""From your disc image and its keys to the game's functions, in C.

usage: tools/decompile.py [IMAGE.wux]        without IMAGE: the one .wux or .wud beside nsmbu-x360

1. finds the keys: nsmbu-recomp/game/keys.txt ("common = ..." and "0005000010101e00 = ...", or "disc = ..."), or
   JWUDTool's files, common.key beside its .jar or the image, and game.key beside the image;
2. extracts the disc into nsmbu-recomp/game/disc (code, content, meta);
3. translates code/red-pro2.rpx to C in nsmbu-recomp/build/gen (recomp.py, then tools/post_recomp.py and
   tools/memory_patches.py);
4. lists every executable's sections, functions and imports in nsmbu-recomp/build/analysis.
The disc with New Super Luigi U too (its name says Luigi) has folders of its own, ending in -nslu; NSLU=1 ./build.sh takes that code.
A step already done is kept; delete its folder to redo it. All of it is made from the game: never publish it.
"""
import hashlib
import os
import pathlib
import re
import shutil
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
RECOMP = pathlib.Path(os.environ.get("NSMBU_RECOMP_DIR", ROOT.parent / "nsmbu-recomp")).resolve()
GAME = RECOMP / "game"
DISC = GAME / "disc"
GEN = RECOMP / "build/gen"
ANALYSIS = RECOMP / "build/analysis"
EXTRACTOR = ROOT / "build/host/nsmbu-extract"
KEY_BYTES = 16
sys.path[:0] = [str(RECOMP / "tools/lib"), str(RECOMP / "recomp")]
import builds  # noqa: E402
import game_keys  # noqa: E402
import memory_patches  # noqa: E402
import post_recomp  # noqa: E402


def find_image():
    if len(sys.argv) > 1:
        return pathlib.Path(sys.argv[1]).resolve()
    found = [path for folder in (GAME, ROOT.parent) for path in folder.iterdir()
             if path.suffix.lower() in game_keys.IMAGE_SUFFIXES]
    if len(found) != 1:
        sys.exit("decompile: %d disc images found, not 1; name yours: tools/decompile.py IMAGE.wux" % len(found))
    return found[0]


def key_file(name, *folders):
    """JWUDTool's key: 16 bytes, or 32 hexadecimal digits."""
    for folder in folders:
        path = folder / name
        if not path.is_file():
            continue
        data = path.read_bytes()
        try:
            key = data if len(data) == KEY_BYTES else bytes.fromhex(data.decode("ascii").strip())
        except ValueError:
            key = b""
        if len(key) != KEY_BYTES:
            sys.exit("decompile: %s isn't a key of 16 bytes or 32 hexadecimal digits" % path)
        return key
    return None


def find_keys(image):
    disc = key_file("game.key", image.parent) or game_keys.find_disc_key(str(image), str(GAME))[0]
    common = (key_file("common.key", image.parent, *ROOT.parent.glob("JWUDTool*"))
              or game_keys.find_common_key(str(image), str(GAME))[0])
    missing = [what for what, key in (("the disc's key", disc), ("the Wii U common key", common)) if not key]
    if missing:
        sys.exit("decompile: missing %s. Put them, dumped from your own console and disc, in %s:\n"
                 "  common = <32 hexadecimal digits>\n  disc = <32 hexadecimal digits>"
                 % (" and ".join(missing), GAME / "keys.txt"))
    return disc, common


def build_extractor():
    if EXTRACTOR.exists():
        return
    EXTRACTOR.parent.mkdir(parents=True, exist_ok=True)
    source = RECOMP / "recomp/extract"
    subprocess.run(["g++", "-std=c++20", "-O2", "-w", "-I", source, source / "nsmbu_extract.cpp",
                    source / "zarchive.cpp", source / "crypto.cpp", "-lzstd", "-o", EXTRACTOR], check=True)


def extract(image):
    if (DISC / "code/red-pro2.rpx").exists():
        print("decompile: %s is extracted already" % DISC)
        return
    disc, common = find_keys(image)
    print("decompile: extracting %s" % image.name, flush=True)
    # The keys go in by stdin, so no process list shows them.
    subprocess.run([EXTRACTOR, "--keys-stdin", "extract", image, DISC], check=True,
                   input=("disc %s\ncommon %s\n" % (disc.hex(), common.hex())).encode())


def data_imports_base():
    """Where the 360 has room for the variables the game imports (include/x360_memory_map.h)."""
    found = re.search(r"X360_DATA_IMPORTS_BASE = (0x[0-9A-F]+),", (ROOT / "include/x360_memory_map.h").read_text())
    if not found:
        sys.exit("decompile: no X360_DATA_IMPORTS_BASE in include/x360_memory_map.h")
    return int(found[1], 16)


def has_data_imports_at(base):
    table = GEN / "table.c"
    return table.exists() and (", 0x%08Xu, " % base) in table.read_text()


def use_folders(image):
    global DISC, GEN, ANALYSIS
    if "luigi" in image.name.lower():
        DISC, GEN, ANALYSIS = (path.with_name(path.name + "-nslu") for path in (DISC, GEN, ANALYSIS))


def post_recomp_version():
    parts = [pathlib.Path(module.__file__).read_bytes() for module in (post_recomp, memory_patches)]
    return hashlib.sha256(b"".join(parts)).hexdigest() + "\n"


def translate():
    done = GEN / "table.c"
    version = GEN / "post_recomp.txt"
    rpx = DISC / "code/red-pro2.rpx"
    base = data_imports_base()
    if done.exists() and done.stat().st_mtime > rpx.stat().st_mtime and has_data_imports_at(base) \
            and version.exists() and version.read_text() == post_recomp_version():
        print("decompile: %s is up to date" % GEN)
        return
    # Into a folder of its own, then only what changed: the compile takes an hour, and goes by the files' times.
    build = builds.by_sha256(hashlib.sha256(rpx.read_bytes()).hexdigest())
    if not build:
        sys.exit("decompile: %s isn't an executable nsmbu-recomp knows" % rpx)
    fresh = GEN.with_name(GEN.name + ".new")
    shutil.rmtree(fresh, ignore_errors=True)
    fresh.mkdir(parents=True)
    # Its big outputs come from one process a core; two cores stay free.
    jobs = max(1, (os.cpu_count() or 2) - 2)
    # recomp.py takes no option for where the data imports go, so its constant is set before it runs. It runs as
    # __main__ itself, since its worker processes find its functions there.
    source = (RECOMP / "recomp/recomp.py").read_text()
    if len(re.findall(r"^DATA_IMPORT_BASE = 0x[0-9A-F]+$", source, re.M)) != 1:
        sys.exit("decompile: recomp.py no longer has DATA_IMPORT_BASE; look at where it puts data imports")
    run = ("import re, sys; path, base = sys.argv[1:3]; sys.argv = [path] + sys.argv[3:]; "
           "source = re.sub(r'(?m)^DATA_IMPORT_BASE = .*$', 'DATA_IMPORT_BASE = ' + base, open(path).read()); "
           "__file__ = path; exec(compile(source, path, 'exec'))")
    subprocess.run([sys.executable, "-c", run, RECOMP / "recomp/recomp.py", hex(base), rpx, fresh, "--jobs", str(jobs)],
                   check=True, env=os.environ | {"PYTHONPATH": str(RECOMP / "recomp")})
    post_recomp.process_folder(fresh)
    memory_patches.process_folder(fresh, build.name)
    (fresh / version.name).write_text(post_recomp_version())
    GEN.mkdir(parents=True, exist_ok=True)
    changed = 0
    for path in GEN.iterdir():
        if not (fresh / path.name).exists():
            path.unlink()
    for path in sorted(fresh.iterdir()):
        old = GEN / path.name
        if not old.exists() or old.read_bytes() != path.read_bytes():
            shutil.move(path, old)
            changed += 1
    shutil.rmtree(fresh)
    done.touch()
    if not has_data_imports_at(base):
        sys.exit("decompile: the data imports are not at 0x%08X" % base)
    print("decompile: %d files changed in %s" % (changed, GEN))


def analyse():
    ANALYSIS.mkdir(parents=True, exist_ok=True)
    for path in sorted(p for p in (DISC / "code").iterdir() if p.suffix in (".rpx", ".rpl")):
        with open(ANALYSIS / (path.name + ".txt"), "w") as output:
            subprocess.run([sys.executable, ROOT / "tools/analyze_rpx.py", path], check=True, stdout=output)
        print("decompile: %s" % (ANALYSIS / (path.name + ".txt")))


def main():
    image = find_image()
    use_folders(image)
    build_extractor()
    extract(image)
    translate()
    analyse()
    print("decompile: done. The C is in %s; ./build.sh gamecode compiles it for the 360" % GEN)


if __name__ == "__main__":
    main()
