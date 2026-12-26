#ifndef X360_DXT5_H
#define X360_DXT5_H

#include <cstdint>
#include <vector>

// Makes DXT5 of rows of RGBA texels, a byte a channel: a quarter of the size. Its 16-bit units are big-endian, as
// latte_texture_decode's. width and height are multiples of 4.
std::vector<uint8_t> dxt5_encode(const uint8_t *rgba, uint32_t width, uint32_t height);

#endif
