// The game's shaders compiled and optimised ahead on a PC by tools/make_shader_pack.py, as xsdk's optimiser takes too
// long to run while the game plays. They are found by the SPIR-V they were made from, so a shader the PC didn't make,
// or made otherwise, is only slower and not wrong.
#ifndef X360_SHADER_PACK_H
#define X360_SHADER_PACK_H

#include <cstdint>
#include <vector>

#include "latte_shader.h"

enum : uint32_t {
	SHADER_PACK_MAGIC = 0x4E535031,
	// Raised when latte_shader.cpp or the file changes in a way the hashes don't show.
	SHADER_PACK_VERSION = 2,
};

struct CompiledShader {
	// Made with LatteShaderKey::pack.
	bool packed = false;
	// It can't be compiled either way.
	bool failed = false;
	std::vector<uint32_t> container;
	// xsdk's XsdkXscNeed and XsdkXscResource, what is used of them.
	struct Need {
		uint32_t kind, reg;
		float value[4];
	};
	struct Resource {
		uint32_t kind, binding, reg;
	};
	std::vector<Need> needs;
	std::vector<Resource> resources;
};

inline uint64_t shader_hash(const uint32_t *words, size_t count, uint64_t hash = 0xCBF29CE484222325ull)
{
	for (size_t i = 0; i < count; i++) {
		hash = (hash ^ words[i]) * 0x100000001B3ull;
		hash ^= hash >> 29;
	}
	return hash;
}

// Compiles in both ways, unpacked first.
CompiledShader shader_compile(LatteShaderKey key, const uint32_t *registers, const uint8_t *microcode, uint32_t bytes,
	LatteShader &shader, bool optimize, char *why, uint32_t why_bytes);
// A pack's record: big-endian words.
std::vector<uint32_t> shader_pack_write(const CompiledShader &shader);
bool shader_pack_read(const std::vector<uint32_t> &words, CompiledShader &shader);

// The title's: opens the file, and finds a shader in it. False if it isn't there.
bool shader_pack_open(const char *path);
bool shader_pack_find(uint64_t spirv_hash, CompiledShader &shader);

#endif
