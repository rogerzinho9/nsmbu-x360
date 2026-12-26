#!/usr/bin/env bash
# Tries nsmbu-recomp's runtime, as tools/stage.py lays it out, against the Xbox 360 compiler, syntax only, and lists
# what blocks each file. usage: tools/check_upstream.sh [path filter]
# "OK" means it compiles. It says nothing about byte order, which stays to be checked by hand (docs/ARQUITETURA.md).
set -uo pipefail
cd "$(dirname "$0")/.."
tools_dir="$(realpath -m ../../tools)"
export CXX="${XSDK_GCC:-$tools_dir/xsdk-gcc}/bin/powerpc-xsdk-elf-g++"
export XSDK_INCLUDE="${XSDK_ROOT:-$tools_dir/xsdk}/include" OURS="$PWD"
export VENDOR="$(realpath "${NSMBU_RECOMP_DIR:-../nsmbu-recomp}")/vendor"
export STAGE="$PWD/build/stage"
tools/stage.py || exit 1

check() {
	local shim=() errors
	case "$1" in */cemu/* | */gx2/*) shim=(-include "$STAGE/cemu/cemu_shim.h") ;; esac
	if errors=$("$CXX" -std=gnu++20 -mcpu=cell -fsyntax-only -w -DFMT_HEADER_ONLY "${shim[@]}" -I"$STAGE/include" \
		-I"$STAGE/src" -I"$OURS/include" -I"$OURS/src" -I"$OURS/src/platform" -I"$OURS/src/render" -I"$OURS/third_party/zlib" \
		-I"$STAGE/cemu" -I"$STAGE/cemu/Cafe" -I"$VENDOR/fmt/include" -I"$VENDOR/xxHash" -I"$XSDK_INCLUDE" "$1" 2>&1); then
		echo "OK    ${1##*/nsmbu-*/}"
	else
		echo "FAIL  ${1##*/nsmbu-*/}: $(grep -m1 'error:' <<<"$errors" | sed 's/.*error: //' | cut -c1-110)"
	fi
}
export -f check
results=$(find "$STAGE"/src/{core,hle,gx2,audio,save} "$STAGE/cemu" -name '*.cpp' ! -name '*MSL*' | grep -e "${1:-.}" |
	xargs -P "$(($(nproc) / 2 + 1))" -I{} bash -c 'check {}' | sort -k2)
echo "$results"
awk '{ n[$1]++ } END { printf "%d OK, %d FAIL\n", n["OK"], n["FAIL"] }' <<<"$results"
