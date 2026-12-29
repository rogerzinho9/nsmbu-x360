#!/usr/bin/env bash
# Builds nsmbu-x360. usage: ./build.sh [cmake target]; the .xex lands in build/nsmbu.xex.
# XSDK_ROOT and XSDK_GCC override where xsdk and its compiler are.
# NSLU=1 builds the disc with New Super Luigi U too, in build-nslu.
set -euo pipefail
cd "$(dirname "$0")"
tools_dir="$(realpath -m ../../tools)"
xsdk="${XSDK_ROOT:-$tools_dir/xsdk}"
gcc="${XSDK_GCC:-$tools_dir/xsdk-gcc}"
[ -x "$gcc/bin/powerpc-xsdk-elf-gcc" ] || { echo "no compiler in $gcc (set XSDK_GCC)" >&2; exit 1; }
[ -f "$xsdk/build/libxsdk.a" ] || { echo "no built xsdk in $xsdk (run make there, or set XSDK_ROOT)" >&2; exit 1; }
if [ ! -f third_party/zlib/zlib.h ]; then
	git clone -q --depth 1 --branch v1.3.1 https://github.com/madler/zlib.git third_party/zlib
fi
folder=build
code=()
if [ -n "${NSLU:-}" ]; then
	folder=build-nslu
	code=("-DGEN_DIR=$(realpath -m ../nsmbu-recomp/build/gen-nslu)")
fi
cmake -S . -B "$folder" -G Ninja -DCMAKE_TOOLCHAIN_FILE="$xsdk/cmake/xsdk.cmake" -DXSDK_TOOLCHAIN="$gcc" \
	-DCMAKE_BUILD_TYPE=RelWithDebInfo "${code[@]}"
cmake --build "$folder" ${1:+--target "$1"}
