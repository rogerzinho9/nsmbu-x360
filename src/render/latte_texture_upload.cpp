#include <algorithm>
#include <bit>
#include <utility>

#include "dxt5.h"
#include "gpu_pool.h"
#include "latte_texture.h"
#include "xsdk/gpu.h"
#include "x360_prefetch.h"

namespace {

void set_channels(const LatteTextureInfo &info, const LatteTextureFormat &format, XsdkTexture &texture)
{
	static const uint32_t channels[8] = { XSDK_CHANNEL_RED, XSDK_CHANNEL_GREEN, XSDK_CHANNEL_BLUE, XSDK_CHANNEL_ALPHA,
		XSDK_CHANNEL_ZERO, XSDK_CHANNEL_ONE, XSDK_CHANNEL_ZERO, XSDK_CHANNEL_ZERO };
	uint32_t swizzle[4];
	for (uint32_t i = 0; i < 4; i++) {
		uint32_t select = info.selects[i];
		if (format.red_blue_swapped && (select == 0 || select == 2))
			select = 2 - select;
		swizzle[i] = channels[select];
	}
	xsdk_texture_swizzle(&texture, swizzle);
	// sRGB's alpha is linear.
	const uint32_t alpha = format.sign == XSDK_SIGN_GAMMA ? (uint32_t)XSDK_SIGN_UNSIGNED : format.sign;
	const uint32_t signs[4] = { format.sign, format.sign, format.sign, alpha };
	xsdk_texture_signs(&texture, signs);
}

uint32_t half(uint32_t bits)
{
	const uint32_t sign = bits >> 16 & 0x8000;
	const int32_t exponent = (int32_t)(bits >> 23 & 0xFF) - 112;
	const uint32_t mantissa = bits & 0x7FFFFF;
	if (exponent >= 31)
		return sign | 0x7BFF;
	if (exponent <= 0)
		return exponent < -10 ? sign : sign | (mantissa | 0x800000) >> (14 - exponent);
	return sign | (uint32_t)exponent << 10 | mantissa >> 13;
}

// Rows of big-endian floats, in place.
void halve(std::vector<uint8_t> &rows)
{
	for (size_t i = 0; i + 4 <= rows.size(); i += 4) {
		const uint32_t value =
			half((uint32_t)rows[i] << 24 | (uint32_t)rows[i + 1] << 16 | (uint32_t)rows[i + 2] << 8 | rows[i + 3]);
		rows[i / 2] = (uint8_t)(value >> 8);
		rows[i / 2 + 1] = (uint8_t)value;
	}
}

// The text's font and the one with pictures come again with every course, menu and map, the same each time, and encoding
// one stops the picture for 130 ms. What was made of the last ones stays, 1 MB each, known by the texels.
struct Encoded {
	uint64_t contents, used;
	std::vector<uint8_t> rows;
};
Encoded g_encoded[2];

uint64_t contents_of(const LatteTextureInfo &info, const uint8_t *guest_base)
{
	uint64_t hash = 1;
	const auto mix = [&](uint64_t value) {
		hash = (hash ^ value) * 0x9E3779B97F4A7C15ull;
		hash ^= hash >> 32;
	};
	mix((uint64_t)info.width << 32 | info.height);
	mix((uint64_t)info.pitch << 32 | info.format);
	mix((uint64_t)info.swizzle << 32 | info.tile_mode);
	const uint64_t *const words = (const uint64_t *)(guest_base + info.address);
	const uint32_t count = info.pitch * info.height / 2;
	// Four at a time, as each step waits for the one before.
	uint64_t lanes[4] = { 1, 2, 3, 4 };
	for (uint32_t i = 0; i + 4 <= count; i += 4) {
		if (!(i % (X360_CACHE_LINE / 8)))
			x360_prefetch(&words[i + X360_AHEAD_BYTES / 8]);
		for (uint32_t k = 0; k < 4; k++) {
			lanes[k] = (lanes[k] ^ words[i + k]) * 0x9E3779B97F4A7C15ull;
			lanes[k] ^= lanes[k] >> 32;
		}
	}
	for (const uint64_t lane : lanes)
		mix(lane);
	return hash;
}

// The kept one of these texels, or the place for them, with no rows.
Encoded &encoded_of(uint64_t contents)
{
	static uint64_t uses;
	Encoded *oldest = &g_encoded[0];
	for (Encoded &one : g_encoded) {
		if (one.contents == contents && !one.rows.empty()) {
			one.used = ++uses;
			return one;
		}
		if (one.used < oldest->used)
			oldest = &one;
	}
	*oldest = { contents, ++uses, {} };
	return *oldest;
}

// An array of one picture of texels, as DXT5: a few rows at a time, as all of its texels are 4 MB.
bool encode(const LatteTextureInfo &info, const uint8_t *guest_base, std::vector<uint8_t> &rows, Encoded &kept, XsdkTexture &texture)
{
	constexpr uint32_t ROWS_AT_ONCE = 32, BLOCK_SIDE = 4, BLOCK_BYTES = 16;
	if (kept.rows.empty()) {
		std::vector<uint8_t> blocks;
		blocks.reserve((size_t)info.width / BLOCK_SIDE * (info.height / BLOCK_SIDE) * BLOCK_BYTES);
		for (uint32_t row = 0; row < info.height; row += ROWS_AT_ONCE) {
			if (!latte_texture_decode(info, 0, 0, guest_base, rows, row, ROWS_AT_ONCE))
				return false;
			const std::vector<uint8_t> part = dxt5_encode(rows.data(), info.width, std::min(ROWS_AT_ONCE, info.height - row));
			blocks.insert(blocks.end(), part.begin(), part.end());
		}
		kept.rows = std::move(blocks);
	}
	xsdk_texture_upload_slice_rows(&texture, 0, 0, 0, info.height / BLOCK_SIDE, kept.rows.data(), info.width / BLOCK_SIDE * BLOCK_BYTES);
	return true;
}

}

void latte_texture_forget_encoded()
{
	for (Encoded &one : g_encoded)
		one = {};
}

NTSTATUS latte_texture_create(const LatteTextureInfo &info, const uint8_t *guest_base, XsdkTexture &texture, uint32_t first)
{
	LatteTextureFormat format;
	const bool cube = info.dimension == LATTE_DIMENSION_CUBE;
	const bool deep = info.dimension == LATTE_DIMENSION_3D || info.dimension == LATTE_DIMENSION_ARRAY;
	if ((info.dimension != LATTE_DIMENSION_2D && !cube && !deep) || !latte_texture_format(info.format, format))
		return STATUS_NOT_SUPPORTED;
	const uint32_t slices = cube ? (uint32_t)XSDK_CUBE_FACES : deep ? latte_kept_slices(info.dimension, info.width, info.height, info.slices) : 1;
	// Xenos gives a 3D texture room for 4 slices at least, so an array of one, as the fonts with pictures are, would take
	// 4 times its size: 8 MB each.
	constexpr uint32_t RGBA8 = 0x1A, DXT5 = 0x33, HARDWARE = 0x3F, SMALLEST = 256;
	const bool encoded = deep && slices == 1 && (info.format & HARDWARE) == RGBA8 && info.width >= SMALLEST &&
		info.height >= SMALLEST && !(info.width % 4) && !(info.height % 4);
	if (encoded && !latte_texture_format((info.format & ~HARDWARE) | DXT5, format))
		return STATUS_NOT_SUPPORTED;
	// Latte may name more levels than there are down to 1 by 1.
	const uint32_t most = std::bit_width(info.width > info.height ? info.width : info.height);
	const uint32_t levels = (!info.mip_address || deep ? 1 : info.levels < most ? info.levels : most) - first;
	const uint32_t base_width = info.width >> first, base_height = info.height >> first;
	NTSTATUS status;
	if (cube)
		status = xsdk_texture_init_cube(&texture, format.xsdk_format, info.width, levels);
	else if (deep)
		status = xsdk_texture_init_3d(&texture, format.xsdk_format, info.width, info.height, slices);
	else
		status = xsdk_texture_init(&texture, format.xsdk_format, base_width, base_height, levels, true);
	if (!NT_SUCCESS(status))
		return status;
	status = gpu_pool_attach(texture);
	if (!NT_SUCCESS(status))
		return status;
	// A row of the GPU's tiles, of blocks as of texels. Asked for anew by each texture, this was half a megabyte more just when
	// a scene makes all of its own, and a frame was lost where there was none.
	constexpr uint32_t ROWS_AT_ONCE = 32, KEPT_BYTES = 2048 * ROWS_AT_ONCE * 4;
	static std::vector<uint8_t> rows;
	rows.reserve(KEPT_BYTES);
	for (uint32_t level = 0; level < levels; level++) {
		uint32_t width = base_width >> level ? base_width >> level : 1;
		uint32_t height = base_height >> level ? base_height >> level : 1;
		if (format.blocks) {
			width = (width + 3) / 4;
			height = (height + 3) / 4;
		}
		if (encoded) {
			if (!encode(info, guest_base, rows, encoded_of(contents_of(info, guest_base)), texture)) {
				gpu_pool_free(texture);
				return STATUS_NOT_SUPPORTED;
			}
			continue;
		}
		for (uint32_t slice = 0; slice < slices; slice++)
			// A part at a time: a whole one is up to 4 MB more, and a new course asks for it when memory is shortest.
			for (uint32_t row = 0; row < height; row += ROWS_AT_ONCE) {
				if (!latte_texture_decode(info, first + level, slice, guest_base, rows, row, ROWS_AT_ONCE)) {
					gpu_pool_free(texture);
					return STATUS_NOT_SUPPORTED;
				}
				if (format.halved)
					halve(rows);
				xsdk_texture_upload_slice_rows(&texture, level, slice, row, std::min(ROWS_AT_ONCE, height - row), rows.data(),
					width * (format.halved ? format.block_bytes / 2 : format.block_bytes));
			}
	}
	if (rows.capacity() > KEPT_BYTES)
		std::vector<uint8_t>().swap(rows);
	set_channels(info, format, texture);
	xsdk_gpu_invalidate(texture.address, texture.size_bytes);
	return status;
}
