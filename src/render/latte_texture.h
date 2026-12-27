// The game's textures: described by Latte's texture registers, untiled from guest memory, and put in Xenos's form.
#ifndef X360_LATTE_TEXTURE_H
#define X360_LATTE_TEXTURE_H

#include <cstdint>
#include <vector>

#include "xsdk/texture.h"

struct LatteTextureInfo {
	uint32_t address, mip_address;
	// slices: a 3D texture's or an array's, 6 for a cube.
	uint32_t width, height, slices;
	// Texels or blocks from one row to the next of the base level.
	uint32_t pitch;
	uint32_t levels;
	// GX2's surface format, dimension and tile mode, and the address bits that pick a macro tile's pipe and bank.
	uint32_t format, dimension, tile_mode, swizzle;
	// Latte's channel selects: 0 to 3 for red to alpha, 4 for 0, 5 for 1.
	uint32_t selects[4];

	bool operator==(const LatteTextureInfo &) const = default;
};

struct LatteTextureFormat {
	uint32_t xsdk_format;
	uint32_t block_bytes;
	// Guest texels are little-endian numbers this many bytes long; the 360 takes them big-endian.
	uint32_t unit_bytes;
	bool blocks;
	// Latte has red in the low bits where Xenos's format has blue.
	bool red_blue_swapped;
	uint32_t sign;
	// Latte's floats are of 32 bits, and are made the 16 that Xenos has for four channels.
	bool halved;
};

// info.dimension's values.
enum { LATTE_DIMENSION_2D = 1, LATTE_DIMENSION_3D = 2, LATTE_DIMENSION_CUBE = 3, LATTE_DIMENSION_ARRAY = 5 };

// How many of an array's slices are kept. Only the text's font has so many of this size: 24 sheets, 12 MB, the first two
// with the letters and signs of the languages this version of the game has, and the others with Japanese ones.
inline uint32_t latte_kept_slices(uint32_t dimension, uint32_t width, uint32_t height, uint32_t slices)
{
	constexpr uint32_t FONT_SHEETS = 24, FONT_SIDE = 1024, KEPT = 4;
	return dimension == LATTE_DIMENSION_ARRAY && slices == FONT_SHEETS && width == FONT_SIDE && height == FONT_SIDE ? KEPT : slices;
}

// words are a texture's seven registers. False for an empty slot.
bool latte_texture_info(const uint32_t words[7], LatteTextureInfo &info);
// False for a format the 360 lacks, or that isn't done here.
bool latte_texture_format(uint32_t gx2_format, LatteTextureFormat &format);
// Rows of one slice of a level, tightly packed, its units big-endian: `count` of them from `first`, or all there are.
// guest_base is where guest address 0 is.
bool latte_texture_decode(const LatteTextureInfo &info, uint32_t level, uint32_t slice, const uint8_t *guest_base,
	std::vector<uint8_t> &rows, uint32_t first = 0, uint32_t count = UINT32_MAX);
// Decodes every level into a new texture. An array becomes a 3D texture, as the shaders sample it; both get the base
// level only, all that Xenos's 3D textures have here. STATUS_NOT_SUPPORTED for what isn't done.
// first: the largest level to take, for a smaller texture; more than 0 only for a 2D one that has it.
NTSTATUS latte_texture_create(const LatteTextureInfo &info, const uint8_t *guest_base, XsdkTexture &texture, uint32_t first = 0);
// Gives back the memory of the fonts kept encoded, when there is little.
void latte_texture_forget_encoded();

// A GX2Surface's fields; tile_mode is GX2's here.
struct LatteSurface {
	uint32_t dimension, width, height, slices, format, address, tile_mode, swizzle;
};
// Copies the first slice of the base level from one place in guest memory to another, each tiled in its own way: how the
// game hands over what its CPU made. False for formats that don't hold the same.
bool latte_surface_copy(const LatteSurface &from, const LatteSurface &to, uint8_t *guest_base);

#endif
