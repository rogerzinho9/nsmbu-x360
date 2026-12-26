// Checks src/render/latte_texture.cpp on the PC: tools/run_texture_test.sh. The micro-tile order below is written out
// from R600's documented bit order, not taken from the library under test.
#include <cstdio>
#include <cstring>
#include <numeric>
#include <set>

#include "Cafe/HW/Latte/ISA/LatteReg.h"
#include "Cafe/HW/Latte/LatteAddrLib/LatteAddrLib.h"
#include "Cafe/HW/Latte/Renderer/Renderer.h"
#include "latte_texture.h"

// Cemu's shader code, linked for one format function, wants it.
std::unique_ptr<Renderer> g_renderer;

namespace {

int failures;

void check(bool passed, const char *what)
{
	printf("%s: %s\n", passed ? "PASS" : "FAIL", what);
	failures += !passed;
}

LatteTextureInfo texture(uint32_t format, uint32_t tile_mode, uint32_t width, uint32_t height, uint32_t pitch)
{
	LatteTextureInfo info{};
	info.address = 0x1000;
	info.width = width;
	info.height = height;
	info.slices = 1;
	info.pitch = pitch;
	info.levels = 1;
	info.format = format;
	info.dimension = 1;
	info.tile_mode = tile_mode;
	return info;
}

std::vector<uint8_t> guest_of_words(uint32_t words)
{
	std::vector<uint8_t> guest(0x1000 + words * 4);
	for (uint32_t i = 0; i < words; i++)
		memcpy(&guest[0x1000 + i * 4], &i, 4);
	return guest;
}

// 32 bits a texel: from the lowest, x0 x1 y0 x2 y1 y2.
uint32_t micro_index_32(uint32_t x, uint32_t y)
{
	return (x & 1) | (x >> 1 & 1) << 1 | (y & 1) << 2 | (x >> 2 & 1) << 3 | (y >> 1 & 1) << 4 | (y >> 2 & 1) << 5;
}

void test_micro_tiled()
{
	const auto guest = guest_of_words(16 * 16);
	std::vector<uint8_t> rows;
	bool passed = latte_texture_decode(texture(0x1A, 2, 16, 16, 16), 0, 0, guest.data(), rows) && rows.size() == 1024;
	for (uint32_t y = 0; passed && y < 16; y++)
		for (uint32_t x = 0; x < 16; x++) {
			uint32_t word;
			memcpy(&word, &rows[(y * 16 + x) * 4], 4);
			passed &= word == (y / 8 * 2 + x / 8) * 64 + micro_index_32(x % 8, y % 8);
		}
	check(passed, "micro-tiled texels land where R600 puts them");
}

void test_macro_tiled()
{
	const uint32_t side = 128;
	const auto guest = guest_of_words(side * side);
	std::vector<uint8_t> rows;
	bool passed = latte_texture_decode(texture(0x1A, 4, side, side, side), 0, 0, guest.data(), rows);
	std::set<uint32_t> seen;
	for (size_t i = 0; passed && i < rows.size(); i += 4) {
		uint32_t word;
		memcpy(&word, &rows[i], 4);
		passed = word < side * side && seen.insert(word).second;
	}
	check(passed && seen.size() == side * side, "macro-tiled texels are each read once");
}

void test_slices()
{
	const uint32_t side = 128, slices = 3;
	const auto guest = guest_of_words(side * side * slices);
	for (const uint32_t tile_mode : { 1u, 2u, 4u }) {
		LatteTextureInfo info = texture(0x1A, tile_mode, side, side, side);
		info.dimension = LATTE_DIMENSION_ARRAY;
		info.slices = slices;
		std::vector<uint8_t> rows;
		bool passed = true;
		for (uint32_t slice = 0; slice < slices; slice++) {
			passed &= latte_texture_decode(info, 0, slice, guest.data(), rows) && rows.size() == side * side * 4;
			std::set<uint32_t> seen;
			for (size_t i = 0; passed && i < rows.size(); i += 4) {
				uint32_t word;
				memcpy(&word, &rows[i], 4);
				passed = word / (side * side) == slice && seen.insert(word).second;
			}
		}
		check(passed, "each slice of an array reads its own texels, each once");
	}
}

void test_byte_order()
{
	std::vector<uint8_t> guest(0x1000 + 0x1000);
	std::iota(guest.begin() + 0x1000, guest.end(), 0);
	std::vector<uint8_t> rows;
	const bool pairs = latte_texture_decode(texture(0x31, 1, 256, 4, 64), 0, 0, guest.data(), rows) && rows.size() == 512 &&
		rows[0] == 1 && rows[1] == 0 && rows[2] == 3 && rows[3] == 2;
	check(pairs, "DXT blocks become big-endian halfwords");
	const bool bytes = latte_texture_decode(texture(0x1A, 1, 64, 1, 64), 0, 0, guest.data(), rows) && rows[0] == 0 &&
		rows[1] == 1 && rows[2] == 2 && rows[3] == 3;
	check(bytes, "RGBA bytes keep their order");
}

void test_registers()
{
	// A 256 by 128 DXT5 texture, macro-tiled, pitch 256, 9 levels, alpha read as 1.
	const uint32_t words[7] = { 1u | 4u << 3 | 31u << 8 | 255u << 19, 127u | 0x33u << 26, 0x100003, 0x200000,
		0u << 16 | 1u << 19 | 2u << 22 | 5u << 25, 8u, 0 };
	LatteTextureInfo info;
	const bool passed = latte_texture_info(words, info) && info.width == 256 && info.height == 128 && info.pitch == 64 &&
		info.levels == 9 && (info.format & 0x3F) == 0x33 && info.tile_mode == 4 && info.address == 0x10000000 &&
		info.swizzle == 0x300 && info.mip_address == 0x20000000 && info.selects[0] == 0 && info.selects[3] == 5;
	check(passed, "texture registers are read");
	const uint32_t empty[7] = {};
	check(!latte_texture_info(empty, info), "an empty slot is no texture");
}

}

// What the CPU made in rows, tiled by a surface copy and read back as a texture is.
static void test_surface_copy()
{
	const uint32_t width = 48, height = 48, from = 0x1000, to = 0x80000;
	std::vector<uint8_t> memory(0x100000);
	LatteAddrLib::AddrSurfaceInfo_OUT surface{};
	LatteAddrLib::GX2CalculateSurfaceInfo((Latte::E_GX2SURFFMT)0x01A, width, height, 1, (Latte::E_DIM)1,
		(Latte::E_GX2TILEMODE)16, 0, 0, &surface);
	for (uint32_t y = 0; y < height; y++)
		for (uint32_t x = 0; x < width; x++)
			for (uint32_t k = 0; k < 4; k++)
				memory[from + (y * surface.pitch + x) * 4 + k] = (uint8_t)(x * 5 + y * 3 + k);
	const LatteSurface rows = { 1, width, height, 1, 0x01A, from, 16, 0 }, tiled = { 1, width, height, 1, 0x01A, to, 4, 0 };
	bool same = latte_surface_copy(rows, tiled, memory.data());
	LatteAddrLib::GX2CalculateSurfaceInfo((Latte::E_GX2SURFFMT)0x01A, width, height, 1, (Latte::E_DIM)1,
		(Latte::E_GX2TILEMODE)4, 0, 0, &surface);
	const LatteTextureInfo info = { to, 0, width, height, 1, surface.pitch, 1, 0x01A, 1, 4, 0, { 0, 1, 2, 3 } };
	std::vector<uint8_t> read;
	same = same && latte_texture_decode(info, 0, 0, memory.data(), read) && read.size() == width * height * 4;
	LatteTextureFormat format;
	latte_texture_format(0x01A, format);
	for (uint32_t i = 0; same && i < read.size(); i++) {
		const uint32_t k = i % 4 ^ (format.unit_bytes == 4 ? 3 : 0), x = i / 4 % width, y = i / 4 / width;
		same = read[i] == (uint8_t)(x * 5 + y * 3 + k);
	}
	check(same, "a surface copy tiles what the CPU made in rows");
	const LatteSurface other = { 1, width, height, 1, 0x001, to, 4, 0 };
	check(!latte_surface_copy(rows, other, memory.data()), "a surface copy to texels of another size is refused");
}

int main()
{
	test_surface_copy();
	test_micro_tiled();
	test_macro_tiled();
	test_slices();
	test_byte_order();
	test_registers();
	return failures != 0;
}
