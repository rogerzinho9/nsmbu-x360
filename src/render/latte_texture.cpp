// Untiling and level addresses are Cemu's address library's, as upstream's Vulkan renderer uses it
// (nsmbu-recomp/runtime/src/gfx/vulkan/surfaces.cpp: sampled_texture, mip_base, decode_level_slow_into).
#include "latte_texture.h"

#include <algorithm>
#include <cstring>
#include <type_traits>

#include "x360_prefetch.h"
#include "Cafe/HW/Latte/ISA/LatteReg.h"
#include "Cafe/HW/Latte/LatteAddrLib/LatteAddrLib.h"

Latte::E_GX2SURFFMT LatteTexture_ReconstructGX2Format(
	const Latte::LATTE_SQ_TEX_RESOURCE_WORD1_N &, const Latte::LATTE_SQ_TEX_RESOURCE_WORD4_N &);

namespace {

enum : uint32_t {
	FORMAT_HARDWARE = 0x3F,
	FORMAT_INTEGER = 0x100,
	FORMAT_SIGNED = 0x200,
	FORMAT_SRGB = 0x400,
	// The bits of a macro-tiled address that are its swizzle.
	SWIZZLE_BITS = 0x700,
};

// Where a slice's texels or blocks are from its level's start.
struct Elements {
	Elements(const LatteAddrLib::AddrSurfaceInfo_OUT &surface, uint32_t slices, uint32_t pitch, uint32_t slice, uint32_t bits,
		uint32_t swizzle)
		: mode((Latte::E_HWTILEMODE)surface.hwTileMode),
		  linear(mode == Latte::E_HWTILEMODE::TM_LINEAR_GENERAL || mode == Latte::E_HWTILEMODE::TM_LINEAR_ALIGNED),
		  macro(Latte::TM_IsMacroTiled(mode)), height(surface.height), slices(slices), pitch(pitch), slice(slice), bits(bits)
	{
		if (macro)
			LatteAddrLib::SetupCachedSurfaceAddrInfo(&cached, slice, 0, bits, pitch, height, slices, 1, mode, false,
				swizzle >> 8 & 1, swizzle >> 9 & 3);
	}

	uint32_t offset(uint32_t x, uint32_t y)
	{
		if (linear)
			return LatteAddrLib::ComputeSurfaceAddrFromCoordLinear(x, y, slice, 0, bits, pitch, height, slices);
		if (macro)
			return LatteAddrLib::ComputeSurfaceAddrFromCoordMacroTiledCached(x, y, &cached);
		return LatteAddrLib::ComputeSurfaceAddrFromCoordMicroTiled(x, y, slice, bits, pitch, height, mode, false);
	}

	const Latte::E_HWTILEMODE mode;
	const bool linear, macro;
	const uint32_t height, slices, pitch, slice, bits;
	LatteAddrLib::CachedSurfaceAddrInfo cached;
};

}

bool latte_texture_info(const uint32_t words[7], LatteTextureInfo &info)
{
	Latte::LATTE_SQ_TEX_RESOURCE_WORD0_N word0;
	Latte::LATTE_SQ_TEX_RESOURCE_WORD1_N word1;
	Latte::LATTE_SQ_TEX_RESOURCE_WORD4_N word4;
	Latte::LATTE_SQ_TEX_RESOURCE_WORD5_N word5;
	memcpy(&word0, &words[0], 4);
	memcpy(&word1, &words[1], 4);
	memcpy(&word4, &words[4], 4);
	memcpy(&word5, &words[5], 4);
	info = {};
	info.address = words[2] << 8;
	if (!info.address)
		return false;
	info.mip_address = words[3] << 8;
	info.width = word0.get_WIDTH() + 1;
	info.height = word1.get_HEIGHT() + 1;
	info.slices = word1.get_DEPTH() + 1;
	info.pitch = (word0.get_PITCH() + 1) << 3;
	if (Latte::IsCompressedFormat(word1.get_DATA_FORMAT()))
		info.pitch /= 4;
	info.levels = word5.get_LAST_LEVEL() + 1;
	info.format = (uint32_t)LatteTexture_ReconstructGX2Format(word1, word4);
	info.dimension = (uint32_t)word0.get_DIM();
	if (info.dimension == LATTE_DIMENSION_CUBE)
		info.slices *= 6;
	info.tile_mode = (uint32_t)word0.get_TILE_MODE();
	if (Latte::TM_IsMacroTiled(word0.get_TILE_MODE())) {
		info.swizzle = info.address & SWIZZLE_BITS;
		info.address &= ~SWIZZLE_BITS;
	}
	for (uint32_t channel = 0; channel < 4; channel++)
		info.selects[channel] = words[4] >> (16 + 3 * channel) & 7;
	return true;
}

bool latte_texture_format(uint32_t gx2_format, LatteTextureFormat &format)
{
	const auto set = [&](uint32_t xsdk_format, uint32_t block_bytes, uint32_t unit_bytes, bool swapped = false) {
		format = { xsdk_format, block_bytes, unit_bytes, false, swapped, XSDK_SIGN_UNSIGNED };
	};
	if (gx2_format & FORMAT_INTEGER)
		return false;
	switch (gx2_format & FORMAT_HARDWARE) {
	case 0x01: set(XSDK_FORMAT_R8, 1, 1); break;
	case 0x05: set(XSDK_FORMAT_R16, 2, 2); break;
	case 0x06: set(XSDK_FORMAT_R16F, 2, 2); break;
	case 0x07: set(XSDK_FORMAT_R8G8, 2, 1); break;
	case 0x08: set(XSDK_FORMAT_R5G6B5, 2, 2, true); break;
	case 0x0A: set(XSDK_FORMAT_A1R5G5B5, 2, 2, true); break;
	case 0x0B: set(XSDK_FORMAT_A4R4G4B4, 2, 2, true); break;
	case 0x0E: set(XSDK_FORMAT_R32F, 4, 4); break;
	case 0x0F: set(XSDK_FORMAT_R16G16, 4, 2); break;
	case 0x10: set(XSDK_FORMAT_R16G16F, 4, 2); break;
	case 0x19: set(XSDK_FORMAT_A2B10G10R10, 4, 4); break;
	case 0x1A: set(XSDK_FORMAT_R8G8B8A8, 4, 1); break;
	case 0x1F: set(XSDK_FORMAT_R16G16B16A16, 8, 2); break;
	case 0x20: set(XSDK_FORMAT_R16G16B16A16F, 8, 2); break;
	case 0x23:
		set(XSDK_FORMAT_R16G16B16A16F, 16, 4);
		format.halved = true;
		break;
	case 0x31: set(XSDK_FORMAT_DXT1, 8, 2); break;
	case 0x32: set(XSDK_FORMAT_DXT3, 16, 2); break;
	case 0x33: set(XSDK_FORMAT_DXT5, 16, 2); break;
	case 0x34: set(XSDK_FORMAT_DXT5A, 8, 2); break;
	case 0x35: set(XSDK_FORMAT_DXN, 16, 2); break;
	default: return false;
	}
	format.blocks = (gx2_format & FORMAT_HARDWARE) >= 0x31;
	if (gx2_format & FORMAT_SIGNED)
		format.sign = XSDK_SIGN_SIGNED;
	else if (gx2_format & FORMAT_SRGB)
		format.sign = XSDK_SIGN_GAMMA;
	return true;
}

static uint32_t level_address(const LatteTextureInfo &info, uint32_t level)
{
	if (level == 0)
		return info.address;
	if (level == 1 || !info.mip_address)
		return info.mip_address;
	uint32_t address = 0, bytes = 0;
	int32_t sub_slice = 0;
	LatteAddrLib::CalculateMipAndSliceAddr(info.address, info.mip_address, (Latte::E_GX2SURFFMT)info.format, info.width,
		info.height, info.slices, (Latte::E_DIM)info.dimension, (Latte::E_HWTILEMODE)info.tile_mode, info.swizzle, 0,
		(int32_t)level, 0, &address, &bytes, &sub_slice);
	return address;
}

static void swap_units(std::vector<uint8_t> &rows, uint32_t unit_bytes)
{
	if (unit_bytes == 2) {
		// Four at once: compressed textures are nearly all of these.
		constexpr uint64_t LOW = 0x00FF00FF00FF00FF;
		for (size_t i = 0; i + 8 <= rows.size(); i += 8) {
			uint64_t units;
			memcpy(&units, &rows[i], 8);
			units = (units & LOW) << 8 | (units >> 8 & LOW);
			memcpy(&rows[i], &units, 8);
		}
		for (size_t i = rows.size() & ~(size_t)7; i + 2 <= rows.size(); i += 2)
			std::swap(rows[i], rows[i + 1]);
		return;
	}
	const auto swap = [&](auto unit) {
		for (size_t i = 0; i + sizeof unit <= rows.size(); i += sizeof unit) {
			memcpy(&unit, &rows[i], sizeof unit);
			unit = __builtin_bswap32(unit);
			memcpy(&rows[i], &unit, sizeof unit);
		}
	};
	if (unit_bytes == 4)
		swap(uint32_t{});
	else if (unit_bytes > 1)
		for (size_t i = 0; i + unit_bytes <= rows.size(); i += unit_bytes)
			std::reverse(rows.begin() + i, rows.begin() + i + unit_bytes);
}

namespace {

// Tiles of 8 by 8 have their texels in one order all over a slice, so where a tile starts is asked once, not for each texel:
// that took 90 ms of the 4 MB a course's tiles are, twice as it opens.
constexpr uint32_t TILE = 8;

template <size_t BYTES>
void copy_tiled(Elements &elements, const uint8_t *from, uint32_t width, uint32_t first, uint32_t end, uint8_t *output)
{
	uint32_t places[TILE][TILE];
	const uint32_t origin = elements.offset(0, 0);
	for (uint32_t y = 0; y < TILE; y++)
		for (uint32_t x = 0; x < TILE; x++)
			places[y][x] = elements.offset(x, y) - origin;
	// How many follow each other in memory everywhere, for them to go as one.
	uint32_t run = TILE;
	for (; run > 1; run /= 2) {
		bool all = true;
		for (uint32_t y = 0; y < TILE; y++)
			for (uint32_t x = 0; x < TILE; x++)
				all &= x % run == 0 || places[y][x] == places[y][x - 1] + BYTES;
		if (all)
			break;
	}
	static std::vector<const uint8_t *> tiles;
	tiles.resize((width + TILE - 1) / TILE);
	const auto rows = [&]<size_t RUN>(std::integral_constant<size_t, RUN>) {
		for (uint32_t y = first; y < end; y++) {
			if (y == first || y % TILE == 0)
				for (uint32_t tile = 0; tile < tiles.size(); tile++)
					tiles[tile] = from + elements.offset(tile * TILE, y & ~(TILE - 1));
			const uint32_t *const place = places[y % TILE];
			uint32_t x = 0;
			for (uint32_t tile = 0; tile < width / TILE; tile++, x += TILE) {
				constexpr uint32_t AHEAD = 4;
				if (tile + AHEAD < tiles.size())
					x360_prefetch(tiles[tile + AHEAD] + place[0]);
				const uint8_t *const start = tiles[tile];
#pragma GCC unroll 8
				for (uint32_t i = 0; i < TILE; i += RUN, output += RUN * BYTES)
					if constexpr (RUN * BYTES >= 8)
						// Told so, it is a few whole loads and stores.
						memcpy(__builtin_assume_aligned(output, 8), __builtin_assume_aligned(start + place[i], 8), RUN * BYTES);
					else
						memcpy(output, start + place[i], RUN * BYTES);
			}
			for (; x < width; x++, output += BYTES)
				memcpy(output, tiles[x / TILE] + place[x % TILE], BYTES);
		}
	};
	switch (run) {
	case 8: rows(std::integral_constant<size_t, 8>{}); break;
	case 4: rows(std::integral_constant<size_t, 4>{}); break;
	case 2: rows(std::integral_constant<size_t, 2>{}); break;
	default: rows(std::integral_constant<size_t, 1>{}); break;
	}
}

}

bool latte_texture_decode(const LatteTextureInfo &info, uint32_t level, uint32_t slice, const uint8_t *guest_base,
	std::vector<uint8_t> &rows, uint32_t first, uint32_t count)
{
	LatteTextureFormat format;
	uint32_t address = level_address(info, level);
	if (!latte_texture_format(info.format, format) || !address || level >= info.levels)
		return false;
	LatteAddrLib::AddrSurfaceInfo_OUT surface{};
	LatteAddrLib::GX2CalculateSurfaceInfo((Latte::E_GX2SURFFMT)info.format, info.width, info.height, info.slices,
		(Latte::E_DIM)info.dimension, Latte::MakeGX2TileMode((Latte::E_HWTILEMODE)info.tile_mode), 0, level, &surface);
	const uint32_t pitch = level == 0 ? info.pitch : surface.pitch;
	uint32_t width = std::max(info.width >> level, 1u);
	uint32_t height = std::max(info.height >> level, 1u);
	if (format.blocks) {
		width = (width + 3) / 4;
		height = (height + 3) / 4;
	}

	first = std::min(first, height);
	const uint32_t end = first + std::min(count, height - first);
	rows.resize((size_t)width * (end - first) * format.block_bytes);
	uint8_t *output = rows.data();
	// The smaller levels have a swizzle of their own, in their address, while they're macro-tiled.
	Elements elements(surface, info.slices, pitch, slice, format.block_bytes * 8,
		level ? info.mip_address & SWIZZLE_BITS : info.swizzle);
	if (level == 1 && elements.macro)
		address &= ~SWIZZLE_BITS;
	// A copy of a size known here is a load and a store; of any other, a call for each of a million texels.
	const auto copy = [&]<size_t BYTES>(std::integral_constant<size_t, BYTES>) {
		if (!elements.linear) {
			copy_tiled<BYTES>(elements, guest_base + address, width, first, end, output);
			return;
		}
		for (uint32_t y = first; y < end; y++)
			for (uint32_t x = 0; x < width; x++, output += BYTES)
				memcpy(output, guest_base + address + elements.offset(x, y), BYTES);
	};
	switch (format.block_bytes) {
	case 1: copy(std::integral_constant<size_t, 1>{}); break;
	case 2: copy(std::integral_constant<size_t, 2>{}); break;
	case 4: copy(std::integral_constant<size_t, 4>{}); break;
	case 8: copy(std::integral_constant<size_t, 8>{}); break;
	case 16: copy(std::integral_constant<size_t, 16>{}); break;
	default: return false;
	}
	swap_units(rows, format.unit_bytes);
	return true;
}

bool latte_surface_copy(const LatteSurface &from, const LatteSurface &to, uint8_t *guest_base)
{
	const auto format = (Latte::E_GX2SURFFMT)from.format;
	const uint32_t bits = Latte::GetFormatBits(format);
	const bool blocks = Latte::IsCompressedFormat(format);
	if (!from.address || !to.address || bits != Latte::GetFormatBits((Latte::E_GX2SURFFMT)to.format) ||
		blocks != Latte::IsCompressedFormat((Latte::E_GX2SURFFMT)to.format))
		return false;
	const auto elements = [&](const LatteSurface &side) {
		LatteAddrLib::AddrSurfaceInfo_OUT surface{};
		LatteAddrLib::GX2CalculateSurfaceInfo((Latte::E_GX2SURFFMT)side.format, side.width, side.height, side.slices,
			(Latte::E_DIM)side.dimension, (Latte::E_GX2TILEMODE)side.tile_mode, 0, 0, &surface);
		return Elements(surface, side.slices, surface.pitch, 0, bits, side.swizzle);
	};
	Elements source = elements(from), target = elements(to);
	uint32_t width = std::min(from.width, to.width), height = std::min(from.height, to.height);
	if (blocks) {
		width = (width + 3) / 4;
		height = (height + 3) / 4;
	}
	for (uint32_t y = 0; y < height; y++)
		for (uint32_t x = 0; x < width; x++)
			memcpy(guest_base + to.address + target.offset(x, y), guest_base + from.address + source.offset(x, y), bits / 8);
	return true;
}
