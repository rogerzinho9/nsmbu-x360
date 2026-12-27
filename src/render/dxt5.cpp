#include "dxt5.h"

#include <algorithm>
#include <cstring>

namespace {

constexpr uint32_t TEXELS = 16, BLOCK_BYTES = 16;

struct Block {
	uint8_t texels[TEXELS][4];
};

uint32_t pack565(const int color[3])
{
	return (uint32_t)((color[0] * 31 + 127) / 255) << 11 | (uint32_t)((color[1] * 63 + 127) / 255) << 5 |
		(uint32_t)((color[2] * 31 + 127) / 255);
}

void unpack565(uint32_t packed, int color[3])
{
	const int red = packed >> 11, green = packed >> 5 & 63, blue = packed & 31;
	color[0] = red << 3 | red >> 2;
	color[1] = green << 2 | green >> 4;
	color[2] = blue << 3 | blue >> 2;
}

uint64_t alpha_bits(const Block &block, int &first, int &second)
{
	int low = 255, high = 0;
	for (const auto &texel : block.texels) {
		low = std::min<int>(low, texel[3]);
		high = std::max<int>(high, texel[3]);
	}
	first = high;
	second = low;
	uint64_t bits = 0;
	if (high == low)
		return 0;
	for (uint32_t i = 0; i < TEXELS; i++) {
		// From the first, 0, to the second, 7, in even steps; the format numbers them 0, 2 to 7, 1.
		const uint32_t step = (uint32_t)(((high - block.texels[i][3]) * 14 + (high - low)) / (2 * (high - low)));
		bits |= (uint64_t)(step == 0 ? 0 : step == 7 ? 1 : step + 1) << (3 * i);
	}
	return bits;
}

uint32_t color_bits(const Block &block, uint32_t &first, uint32_t &second)
{
	// Two texels about as far apart as any: the furthest from the first, and the furthest from that. What is transparent has
	// no say.
	int from = -1, to = -1;
	const auto furthest = [&](int other) {
		int found = other, most = -1;
		for (uint32_t i = 0; i < TEXELS; i++) {
			if (!block.texels[i][3])
				continue;
			int distance = 0;
			for (uint32_t axis = 0; axis < 3; axis++) {
				const int apart = block.texels[i][axis] - block.texels[other][axis];
				distance += apart * apart;
			}
			if (distance > most) {
				most = distance;
				found = (int)i;
			}
		}
		return found;
	};
	for (uint32_t i = 0; i < TEXELS && from < 0; i++)
		if (block.texels[i][3]) {
			from = furthest((int)i);
			to = furthest(from);
		}
	first = second = 0;
	if (from < 0)
		return 0;
	int ends[2][3];
	for (uint32_t axis = 0; axis < 3; axis++) {
		ends[0][axis] = block.texels[from][axis];
		ends[1][axis] = block.texels[to][axis];
	}
	first = pack565(ends[0]);
	second = pack565(ends[1]);
	if (first < second)
		std::swap(first, second);
	if (first == second)
		return 0;
	int colors[4][3];
	unpack565(first, colors[0]);
	unpack565(second, colors[1]);
	for (uint32_t axis = 0; axis < 3; axis++) {
		colors[2][axis] = (2 * colors[0][axis] + colors[1][axis]) / 3;
		colors[3][axis] = (colors[0][axis] + 2 * colors[1][axis]) / 3;
	}
	uint32_t bits = 0;
	for (uint32_t i = 0; i < TEXELS; i++) {
		int best = INT32_MAX;
		uint32_t chosen = 0;
		for (uint32_t j = 0; j < 4; j++) {
			int distance = 0;
			for (uint32_t axis = 0; axis < 3; axis++) {
				const int apart = block.texels[i][axis] - colors[j][axis];
				distance += apart * apart;
			}
			if (distance < best) {
				best = distance;
				chosen = j;
			}
		}
		bits |= chosen << (2 * i);
	}
	return bits;
}

}

std::vector<uint8_t> dxt5_encode(const uint8_t *rgba, uint32_t width, uint32_t height)
{
	std::vector<uint8_t> output((size_t)(width / 4) * (height / 4) * BLOCK_BYTES);
	uint8_t *to = output.data();
	for (uint32_t y = 0; y + 4 <= height; y += 4)
		for (uint32_t x = 0; x + 4 <= width; x += 4) {
			Block block;
			for (uint32_t row = 0; row < 4; row++)
				memcpy(block.texels[row * 4], rgba + ((size_t)(y + row) * width + x) * 4, 16);
			// Most of a font's picture is empty.
			uint32_t alpha = 0;
			for (const auto &texel : block.texels)
				alpha |= texel[3];
			if (!alpha) {
				to += BLOCK_BYTES;
				continue;
			}
			int high, low;
			uint32_t first, second;
			const uint64_t alphas = alpha_bits(block, high, low);
			const uint32_t colors = color_bits(block, first, second);
			const uint16_t units[BLOCK_BYTES / 2] = { (uint16_t)(high | low << 8), (uint16_t)alphas, (uint16_t)(alphas >> 16),
				(uint16_t)(alphas >> 32), (uint16_t)first, (uint16_t)second, (uint16_t)colors, (uint16_t)(colors >> 16) };
			for (const uint16_t unit : units) {
				*to++ = (uint8_t)(unit >> 8);
				*to++ = (uint8_t)unit;
			}
		}
	return output;
}
