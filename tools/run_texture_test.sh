#!/usr/bin/env bash
# Builds and runs tools/test_latte_texture.cpp on the PC. usage: tools/run_texture_test.sh
set -euo pipefail
cd "$(dirname "$0")/.."
cemu="$(realpath "${NSMBU_RECOMP_DIR:-../nsmbu-recomp}")/vendor/cemu"
xsdk="${XSDK_ROOT:-../../tools/xsdk}"
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
g++ -std=c++20 -O1 -w -include "$cemu/cemu_shim.h" -I"$cemu" -I"$cemu/Cafe" -Isrc/render -I"$xsdk/include" \
	-I"$cemu/../fmt/include" -DFMT_HEADER_ONLY tools/test_latte_texture.cpp src/render/latte_texture.cpp \
	"$cemu/latte_support.cpp" "$cemu"/Cafe/HW/Latte/LatteAddrLib/*.cpp -o "$work/test"
"$work/test"
