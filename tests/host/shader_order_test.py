#!/usr/bin/env python3
"""Checks that two compilers make the same SPIR-V of the game's shaders.

usage: tests/host/shader_order_test.py SHADERS

SHADERS is a file tools/list_shaders.py made. The 360 finds a shader in shaders.bin by a hash of its SPIR-V, so the PC
has to make it word for word. GCC on the PC and clang evaluate arguments in opposite orders, clang in the 360's.
"""
import os
import pathlib
import subprocess
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parents[2]
XSDK = pathlib.Path(os.environ.get("XSDK", ROOT.parents[1] / "tools/xsdk"))


def main():
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    library, made = XSDK / "build/host", []
    with tempfile.TemporaryDirectory() as folder:
        for compiler in "g++", "clang++":
            program = pathlib.Path(folder) / compiler
            subprocess.run([compiler, "-std=c++20", "-O2", "-I", XSDK / "include", "-I", ROOT / "src/render",
                            ROOT / "tests/host/shader_order_test.cpp", ROOT / "src/render/shader_pack.cpp",
                            ROOT / "src/render/latte_shader.cpp", library / "libxsc.so", "-lm",
                            "-Wl,-rpath,%s" % library, "-o", program], check=True)
            made.append(subprocess.run([program, sys.argv[1]], check=True, stdout=subprocess.PIPE).stdout.split())
    different = sum(a != b for a, b in zip(*made))
    print("%d shaders, %d different" % (len(made[0]), different))
    sys.exit(different != 0 or not made[0])


if __name__ == "__main__":
    main()
