// Runs src/render/latte_texture.cpp on the PC: what it untiles a tile at a time must be what the address library gives texel
// by texel, in every format, tile mode, level and slice. usage, after a build has made build/stage:
// C=build/stage/cemu; c++ -std=c++20 -O1 -w -Iinclude -Isrc -Isrc/render -Ibuild/stage/include -Ibuild/stage/src -I$C
// -I$C/Cafe -I../nsmbu-recomp/vendor/fmt/include -idirafter ../../tools/xsdk/include -include $C/cemu_shim.h
// tests/host/latte_texture_test.cpp $C/Cafe/HW/Latte/LatteAddrLib/*.cpp -o T && T
#include <chrono>
#include <cstdio>
#include <cstdlib>

#include "../../src/render/latte_texture.cpp"

Latte::E_GX2SURFFMT LatteTexture_ReconstructGX2Format(
	const Latte::LATTE_SQ_TEX_RESOURCE_WORD1_N &, const Latte::LATTE_SQ_TEX_RESOURCE_WORD4_N &)
{
	return {};
}

static std::vector<uint8_t> texel_by_texel(const LatteTextureInfo &info, uint32_t level, uint32_t slice, const uint8_t *base)
{
	LatteTextureFormat format;
	latte_texture_format(info.format, format);
	LatteAddrLib::AddrSurfaceInfo_OUT surface{};
	LatteAddrLib::GX2CalculateSurfaceInfo((Latte::E_GX2SURFFMT)info.format, info.width, info.height, info.slices,
		(Latte::E_DIM)info.dimension, Latte::MakeGX2TileMode((Latte::E_HWTILEMODE)info.tile_mode), 0, level, &surface);
	uint32_t width = std::max(info.width >> level, 1u), height = std::max(info.height >> level, 1u);
	if (format.blocks)
		width = (width + 3) / 4, height = (height + 3) / 4;
	Elements elements(surface, info.slices, level ? surface.pitch : info.pitch, slice, format.block_bytes * 8,
		level ? info.mip_address & SWIZZLE_BITS : info.swizzle);
	uint32_t address = level_address(info, level);
	if (level == 1 && elements.macro)
		address &= ~SWIZZLE_BITS;
	std::vector<uint8_t> rows;
	for (uint32_t y = 0; y < height; y++)
		for (uint32_t x = 0; x < width; x++) {
			const uint8_t *const from = base + address + elements.offset(x, y);
			for (uint32_t i = 0; i < format.block_bytes; i++)
				rows.push_back(from[i ^ (format.unit_bytes - 1)]);
		}
	return rows;
}

int main()
{
	std::vector<uint8_t> memory(64 << 20);
	uint32_t seed = 1;
	for (uint8_t &byte : memory)
		byte = (uint8_t)((seed = seed * 1664525 + 1013904223) >> 24);
	static const uint32_t formats[] = { 0x01, 0x07, 0x08, 0x1A, 0x0E, 0x1F, 0x23, 0x31, 0x33, 0x34 };
	uint32_t compared = 0, wrong = 0, tiled = 0;
	for (const uint32_t format : formats)
		for (uint32_t mode = 1; mode <= 15; mode++)
			for (const uint32_t dimension : { LATTE_DIMENSION_2D, LATTE_DIMENSION_3D, LATTE_DIMENSION_CUBE, LATTE_DIMENSION_ARRAY })
				for (const auto &[width, height] : { std::pair(256u, 128u), std::pair(100u, 60u), std::pair(64u, 64u), std::pair(516u, 260u) }) {
					LatteTextureInfo info = {};
					info.address = 1 << 20;
					info.mip_address = (24 << 20) | (compared % 8) << 8;
					info.width = width;
					info.height = dimension == LATTE_DIMENSION_CUBE ? width : height;
					info.slices = dimension == LATTE_DIMENSION_2D ? 1 : dimension == LATTE_DIMENSION_CUBE ? 6 : 8;
					info.levels = 3;
					info.format = format;
					info.dimension = dimension;
					info.tile_mode = mode;
					info.swizzle = (compared % 8) << 8;
					LatteAddrLib::AddrSurfaceInfo_OUT surface{};
					LatteAddrLib::GX2CalculateSurfaceInfo((Latte::E_GX2SURFFMT)format, info.width, info.height, info.slices,
						(Latte::E_DIM)dimension, Latte::MakeGX2TileMode((Latte::E_HWTILEMODE)mode), 0, 0, &surface);
					info.pitch = surface.pitch;
					for (uint32_t level = 0; level < 3; level++)
						for (const uint32_t slice : { 0u, info.slices - 1 }) {
							if (dimension == LATTE_DIMENSION_3D && slice >> level != slice)
								continue;
							const std::vector<uint8_t> right = texel_by_texel(info, level, slice, memory.data());
							std::vector<uint8_t> got, part;
							// In parts too, which start and end anywhere.
							LatteTextureFormat about;
							latte_texture_format(format, about);
							const uint32_t level_height = std::max(info.height >> level, 1u);
							const uint32_t rows = about.blocks ? (level_height + 3) / 4 : level_height;
							for (uint32_t row = 0; row < rows; row += 37) {
								latte_texture_decode(info, level, slice, memory.data(), part, row, 37);
								got.insert(got.end(), part.begin(), part.end());
							}
							compared++;
							tiled += mode > 1;
							if (got != right && wrong++ < 10)
								printf("wrong: format %X, mode %u, dimension %u, %ux%u, level %u, slice %u\n", format, mode, dimension,
									info.width, info.height, level, slice);
						}
				}
	LatteTextureInfo large = { 1 << 20, 0, 2048, 512, 1, 2048, 1, 0x1A, LATTE_DIMENSION_2D, 4, 0 };
	std::vector<uint8_t> rows;
	const auto began = std::chrono::steady_clock::now();
	const std::vector<uint8_t> right = texel_by_texel(large, 0, 0, memory.data());
	const auto between = std::chrono::steady_clock::now();
	latte_texture_decode(large, 0, 0, memory.data(), rows);
	const auto ended = std::chrono::steady_clock::now();
	const auto us = [](auto time) { return (long)std::chrono::duration_cast<std::chrono::microseconds>(time).count(); };
	printf("a course's tiles: %ld us texel by texel, %ld us here\n", us(between - began), us(ended - between));
	wrong += rows != right;
	printf("%s: %u pictures, %u of them tiled, %u wrong\n", wrong ? "FAIL" : "PASS", compared, tiled, wrong);
	return wrong != 0;
}
