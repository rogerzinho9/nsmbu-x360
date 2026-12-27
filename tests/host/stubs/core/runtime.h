// What src/render/vertex_stream.cpp takes of the runtime, for tests/host/vertex_stream_test.cpp.
#pragma once
#include <cstdint>
#define LOG(...) printf(__VA_ARGS__)
inline uint32_t ld32(uint32_t address) { return __builtin_bswap32(*(const uint32_t *)(uintptr_t)address); }
namespace mem {
inline uint8_t *ptr(uint32_t address) { return (uint8_t *)(uintptr_t)address; }
}
