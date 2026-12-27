// The game's shaders compiled and optimised ahead on a PC by tools/make_shader_pack.py, as xsdk's optimiser takes too
// long to run while the game plays. They are found by the SPIR-V they were made from, so a shader the PC didn't make,
// or made otherwise, is only slower and not wrong. What they were translated to is there too, by what the translator was
// given, so most aren't translated again either. The file is compressed and stays in memory: the disk is slow, and shaders
// are first drawn while the game reads from it.
#ifndef X360_SHADER_PACK_H
#define X360_SHADER_PACK_H

#include <cstdint>
#include <vector>

#include "latte_shader.h"

enum : uint32_t {
	SHADER_PACK_MAGIC = 0x4E535031,
	// Raised when latte_shader.cpp or the file changes in a way the hashes don't show.
	SHADER_PACK_VERSION = 3,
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
bool shader_pack_read(const uint32_t *words, size_t count, CompiledShader &shader);

// What a translation gave, all but its SPIR-V, whose hash finds the shader. If packed, of the second one, with
// LatteShaderKey::pack.
struct KnownShader {
	LatteShader facts;
	uint64_t spirv = 0;
	bool packed = false;
};
// What it is found by: what the translator reads of the header, and the key without what only matters to some shaders. Those,
// the textures' dimensions and the blocks' sizes, are looked at next. code_hash is of the microcode's big-endian words.
uint64_t shader_known_hash(const LatteShaderKey &key, const uint32_t *header, const uint8_t *code, uint32_t bytes, uint64_t code_hash);
std::vector<uint32_t> shader_known_write(const LatteShaderKey &key, const KnownShader &known);
bool shader_known_read(const uint32_t *words, uint32_t count, const LatteShaderKey &key, KnownShader &known);

// The file: SHADER_PACK_HEADER_WORDS, ShaderPlace by hash of the shaders, then of the known ones, ShaderChunk, and the
// chunks, LZ4 blocks. A record is whole in one.
enum : uint32_t { SHADER_PACK_HEADER_WORDS = 8, SHADER_CHUNK_BYTES = 64 << 10 };
struct ShaderPlace {
	uint64_t hash;
	// In all chunks, unpacked.
	uint32_t at, bytes;
};
struct ShaderChunk {
	uint32_t at, bytes, offset, packed;
};
// False if the input isn't what gives exactly that many bytes.
bool lz4_unpack(const uint8_t *in, uint32_t in_bytes, uint8_t *out, uint32_t out_bytes);

// The title's: opens the file, and finds a shader in it. False if it isn't there. memory gives what the file stays in;
// without any it is read as it is needed.
bool shader_pack_open(const char *path, void *(*memory)(uint32_t bytes));
bool shader_pack_known(uint64_t hash, const LatteShaderKey &key, KnownShader &known);
bool shader_pack_find(uint64_t spirv_hash, CompiledShader &shader);

#endif
