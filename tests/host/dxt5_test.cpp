// Checks src/render/dxt5.cpp on the PC with a picture of raw RGBA texels: how far what it makes is from the original.
// usage: c++ -std=c++20 -Isrc/render tests/host/dxt5_test.cpp src/render/dxt5.cpp -o T && T [FILE WIDTH HEIGHT]
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>

#include "dxt5.h"

int main(int count, char **arguments)
{
	std::vector<uint8_t> picture;
	uint32_t width = 256, height = 256;
	if (count == 4) {
		std::ifstream in(arguments[1], std::ios::binary);
		picture.assign(std::istreambuf_iterator<char>(in), {});
		width = (uint32_t)atoi(arguments[2]);
		height = (uint32_t)atoi(arguments[3]);
	} else {
		for (uint32_t i = 0; i < width * height; i++)
			for (const uint32_t value : { i % 256, i / 256, 128u, (i % 256 + i / 256) / 2 })
				picture.push_back((uint8_t)value);
	}
	if (picture.size() < (size_t)width * height * 4)
		return 2;
	const std::vector<uint8_t> made = dxt5_encode(picture.data(), width, height);
	double color = 0, alpha = 0, weight = 0;
	for (uint32_t y = 0; y < height; y++)
		for (uint32_t x = 0; x < width; x++) {
			const uint8_t *const block = &made[((size_t)(y / 4) * (width / 4) + x / 4) * 16];
			const auto unit = [&](uint32_t i) { return (uint32_t)block[i * 2] << 8 | block[i * 2 + 1]; };
			const uint32_t texel = y % 4 * 4 + x % 4;
			const int high = unit(0) & 255, low = unit(0) >> 8;
			const uint64_t alphas = unit(1) | (uint64_t)unit(2) << 16 | (uint64_t)unit(3) << 32;
			const int code = alphas >> (3 * texel) & 7;
			const int a = code == 0 ? high : code == 1 ? low : high > low ? ((8 - code) * high + (code - 1) * low) / 7
				: code == 6 ? 0 : code == 7 ? 255 : ((6 - code) * high + (code - 1) * low) / 5;
			const uint8_t *const from = &picture[((size_t)y * width + x) * 4];
			alpha += (a - from[3]) * (a - from[3]);
			const uint32_t choice = (unit(6) | unit(7) << 16) >> (2 * texel) & 3;
			const auto channel = [&](uint32_t i, uint32_t shift, uint32_t bits) {
				const uint32_t value = unit(i) >> shift & ((1u << bits) - 1);
				return (int)(value << (8 - bits) | value >> (2 * bits - 8));
			};
			const uint32_t shifts[3] = { 11, 5, 0 }, bits[3] = { 5, 6, 5 };
			for (uint32_t i = 0; i < 3; i++) {
				const int c0 = channel(4, shifts[i], bits[i]), c1 = channel(5, shifts[i], bits[i]);
				const int c = choice == 0 ? c0 : choice == 1 ? c1 : choice == 2 ? (2 * c0 + c1) / 3 : (c0 + 2 * c1) / 3;
				color += (double)from[3] / 255 * (c - from[i]) * (c - from[i]);
			}
			weight += (double)from[3] / 255 * 3;
		}
	const double color_error = std::sqrt(color / weight), alpha_error = std::sqrt(alpha / (width * height));
	const bool good = made.size() == (size_t)width * height && color_error < 12 && alpha_error < 6;
	printf("%s: off by %.2f of 255 in colour and %.2f in alpha\n", good ? "PASS" : "FAIL", color_error, alpha_error);
	return !good;
}
