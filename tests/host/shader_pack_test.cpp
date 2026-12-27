// Whether the pack gives for each shader what translating it gives, asked with the header as the draws put it together and
// not as the game's files have it. usage: c++ -std=c++20 -O2 -IXSDK/include -Isrc/render tests/host/shader_pack_test.cpp
// src/render/shader_pack.cpp src/render/latte_shader.cpp XSDK/build/host/libxsc.so -lm -Wl,-rpath,XSDK/build/host -o T
// && T SHADERS.list SHADERS.bin.check        (made by tools/make_shader_pack.py with SHADER_PACK_CHECK=1)
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "shader_pack.h"

static bool same(const LatteShader &a, const LatteShader &b)
{
	const auto ranges = [](const LatteShader &shader) {
		std::vector<uint32_t> all;
		for (const LatteConstantRange &r : shader.constants)
			all.insert(all.end(), { r.kind, r.bank, r.index, r.count, r.slot });
		return all;
	};
	return ranges(a) == ranges(b) && a.constant_count == b.constant_count && a.bit_fields == b.bit_fields && a.integers == b.integers &&
		a.inputs == b.inputs && a.interpolators == b.interpolators && a.textures == b.textures && a.shadow_textures == b.shadow_textures &&
		a.gathered_textures == b.gathered_textures && a.indexed_blocks == b.indexed_blocks && a.branch_constants == b.branch_constants &&
		a.color_outputs == b.color_outputs && a.kills == b.kills && a.writes_depth == b.writes_depth && a.loops == b.loops;
}

int main(int count, char **arguments)
{
	FILE *const list = count > 2 ? fopen(arguments[1], "rb") : nullptr;
	if (!list || !shader_pack_open(arguments[2], [](uint32_t bytes) { return getenv("NO_MEMORY") ? nullptr : malloc(bytes); }))
		return 2;
	uint32_t head[3], asked = 0, missing = 0, wrong = 0, strangers = 0;
	while (fread(head, 4, 3, list) == 3) {
		LatteShaderKey key;
		key.pixel = head[0];
		std::vector<uint32_t> file(head[1]), drawn(116);
		std::vector<uint8_t> code(head[2]);
		if (fread(key.dimensions, 1, LATTE_TEXTURE_UNITS, list) != LATTE_TEXTURE_UNITS || fread(file.data(), 4, head[1], list) != head[1] ||
			fread(code.data(), 1, head[2], list) != head[2])
			return 2;
		code.resize((code.size() + 7) / 8 * 8);
		file.resize(116);
		std::vector<uint32_t> words(code.size() / 4);
		for (size_t i = 0; i < code.size(); i++)
			words[i / 4] |= (uint32_t)code[i] << (24 - i % 4 * 8);
		const uint64_t code_hash = shader_hash(words.data(), words.size());
		// What the registers hold besides is an earlier shader's.
		drawn[0] = rand();
		if (key.pixel) {
			drawn[2] = file[2];
			for (uint32_t i = 0; i < (file[2] & 0x3F) && i < 32; i++)
				drawn[5 + i] = (file[5 + i] & 0xFF) | (uint32_t)rand() << 8;
		} else {
			for (uint32_t i = 4; i < 14; i++)
				drawn[i] = file[i];
			drawn[16] = file[16];
			for (uint32_t i = 0; i < file[16] && i < 32; i++)
				drawn[17 + i] = file[17 + i];
		}
		LatteShader fresh;
		if (!latte_shader_translate(key, drawn.data(), code.data(), (uint32_t)code.size(), fresh))
			continue;
		// A unit the shader doesn't have.
		for (uint32_t unit = 0; unit < LATTE_TEXTURE_UNITS; unit++)
			if (!(fresh.textures >> unit & 1))
				key.dimensions[unit] = (uint8_t)(rand() & 3);
		for (uint32_t block = 0; block < LATTE_UNIFORM_BLOCKS; block++)
			if (!(fresh.indexed_blocks >> block & 1))
				key.block_sizes[block] = (uint16_t)rand();
		asked++;
		KnownShader known;
		CompiledShader compiled;
		const uint64_t hash = shader_known_hash(key, drawn.data(), code.data(), (uint32_t)code.size(), code_hash);
		if (!shader_pack_known(hash, key, known) || !shader_pack_find(known.spirv, compiled)) {
			missing++;
			continue;
		}
		wrong += known.spirv != shader_hash(fresh.spirv.data(), fresh.spirv.size());
		if (known.packed && !compiled.failed) {
			const std::vector<LatteFixedConstant> branches = fresh.branch_constants;
			key.pack = true;
			latte_shader_translate(key, drawn.data(), code.data(), (uint32_t)code.size(), fresh);
			fresh.branch_constants = branches;
			key.pack = false;
		}
		wrong += !same(known.facts, fresh);
		if (fresh.textures) {
			key.dimensions[__builtin_ctz(fresh.textures)] ^= 3;
			KnownShader other;
			strangers += shader_pack_known(hash, key, other) && other.spirv == known.spirv;
		}
	}
	const bool good = asked && !wrong && !strangers && missing * 50 < asked;
	printf("%s: %u shaders asked for, %u not there, %u wrong, %u for another texture\n", good ? "PASS" : "FAIL", asked, missing, wrong, strangers);
	return !good;
}
