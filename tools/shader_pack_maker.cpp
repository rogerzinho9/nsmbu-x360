// Compiles the shaders of a list, optimised, for tools/make_shader_pack.py, which joins what several of these write.
//
// usage: shader_pack_maker LIST VARIANTS START STEP OUTPUT
// LIST is tools/list_shaders.py's. VARIANTS has a line for each way the game was seen to use a shader:
// "hash pixel alpha dimensions interpolators sizes fixed", as shader_cache.cpp logs it.
// OUTPUT: for each compiled shader, its SPIR-V's hash, 2 words, its record's number of words, and them; little-endian.
#include <cstdio>
#include <cstdlib>
#include <map>
#include <set>
#include <string>
#include <vector>

#include <sys/wait.h>
#include <unistd.h>

#include "shader_pack.h"

namespace {

struct Variant {
	int alpha;
	std::string dimensions, sizes, fixed;
	uint32_t interpolators;
};

// The number of bones that move a vertex, which is what the game's vertex shaders branch on.
constexpr uint32_t kBonesMost = 4;

std::vector<LatteFixedConstant> read_fixed(const char *text)
{
	std::vector<LatteFixedConstant> all;
	unsigned kind, bank, index, channel, bits;
	int used;
	while (sscanf(text, "%x:%x:%x:%x:%x%n", &kind, &bank, &index, &channel, &bits, &used) == 5) {
		all.push_back({ (uint8_t)kind, (uint8_t)bank, (uint16_t)index, (uint8_t)channel, bits });
		text += used;
		text += *text == ',';
	}
	return all;
}

// The microcode's hash as the 360 takes it, of big-endian words.
uint64_t code_hash(const std::vector<uint8_t> &code)
{
	std::vector<uint32_t> words((code.size() + 7) / 8 * 2);
	for (size_t i = 0; i < code.size(); i++)
		words[i / 4] |= (uint32_t)code[i] << (24 - i % 4 * 8);
	return shader_hash(words.data(), words.size());
}

// The optimiser's time grows much faster than the shader: past this one is left as the compiler makes it.
constexpr unsigned kSecondsMost = 20;

// The shader's record, optimised in a process of its own, so that it can be stopped; empty if it took too long.
std::vector<uint32_t> optimised(const LatteShaderKey &key, const uint32_t *registers, const std::vector<uint8_t> &code,
	const LatteShader &shader)
{
	int ends[2];
	if (pipe(ends))
		return {};
	const pid_t child = fork();
	if (child == 0) {
		alarm(kSecondsMost);
		char why[256];
		LatteShader copy = shader;
		const std::vector<uint32_t> record =
			shader_pack_write(shader_compile(key, registers, code.data(), (uint32_t)code.size(), copy, true, why, sizeof why));
		FILE *const to = fdopen(ends[1], "wb");
		fwrite(record.data(), 4, record.size(), to);
		fclose(to);
		_exit(0);
	}
	close(ends[1]);
	std::vector<uint32_t> record;
	uint32_t word;
	FILE *const from = fdopen(ends[0], "rb");
	while (fread(&word, 4, 1, from) == 1)
		record.push_back(word);
	fclose(from);
	int status = 1;
	waitpid(child, &status, 0);
	return status ? std::vector<uint32_t>() : record;
}

}

int main(int argc, char **argv)
{
	FILE *const list = argc == 6 ? fopen(argv[1], "rb") : nullptr, *const seen = list ? fopen(argv[2], "r") : nullptr;
	FILE *const output = seen ? fopen(argv[5], "wb") : nullptr;
	if (!output)
		return fprintf(stderr, "usage: shader_pack_maker LIST VARIANTS START STEP OUTPUT\n"), 2;
	std::multimap<uint64_t, Variant> variants;
	unsigned long long hash;
	int pixel, alpha;
	unsigned interpolators;
	char dimensions[64], sizes[256], fixed[256];
	while (fscanf(seen, "%llx %d %d %63s %x %255s %255s", &hash, &pixel, &alpha, dimensions, &interpolators, sizes, fixed) == 7)
		variants.insert({ hash, { alpha, dimensions, sizes, fixed, interpolators } });
	const int start = atoi(argv[3]), step = atoi(argv[4]);
	std::set<uint64_t> done;
	uint32_t head[3], failed = 0, slow = 0;
	for (int number = 0; fread(head, 4, 3, list) == 3; number++) {
		LatteShaderKey plain;
		plain.pixel = head[0];
		std::vector<uint32_t> registers(head[1]);
		std::vector<uint8_t> code(head[2]);
		if (fread(plain.dimensions, 1, LATTE_TEXTURE_UNITS, list) != LATTE_TEXTURE_UNITS ||
			fread(registers.data(), 4, head[1], list) != head[1] || fread(code.data(), 1, head[2], list) != head[2])
			return fprintf(stderr, "%s is cut short\n", argv[1]), 2;
		if (number % step != start)
			continue;
		registers.resize(registers.size() + 64);
		std::vector<LatteShaderKey> keys = { plain };
		LatteShader facts;
		if (!plain.pixel && latte_shader_translate(plain, registers.data(), code.data(), head[2], facts) &&
			facts.branch_constants.size() == 1)
			for (uint32_t bones = 0; bones <= kBonesMost; bones++) {
				LatteShaderKey key = plain;
				key.fixed = facts.branch_constants;
				key.fixed[0].bits = bones;
				keys.push_back(key);
			}
		const auto [first, last] = variants.equal_range(code_hash(code));
		for (auto it = first; it != last; ++it) {
			LatteShaderKey key = plain;
			key.alpha_function = (uint8_t)it->second.alpha;
			key.interpolators = it->second.interpolators;
			for (int unit = 0; unit < LATTE_TEXTURE_UNITS && unit < (int)it->second.dimensions.size(); unit++)
				key.dimensions[unit] = (uint8_t)(it->second.dimensions[unit] - '0');
			const char *at = it->second.sizes.c_str();
			for (uint16_t &size : key.block_sizes) {
				char *end;
				size = (uint16_t)strtoul(at, &end, 16);
				at = *end == ',' ? end + 1 : end;
			}
			key.fixed = read_fixed(it->second.fixed.c_str());
			keys.push_back(key);
		}
		for (const LatteShaderKey &key : keys) {
			LatteShader shader;
			if (!latte_shader_translate(key, registers.data(), code.data(), head[2], shader)) {
				failed++;
				continue;
			}
			const uint64_t spirv = shader_hash(shader.spirv.data(), shader.spirv.size());
			if (!done.insert(spirv).second)
				continue;
			char why[256] = "";
			std::vector<uint32_t> record = optimised(key, registers.data(), code, shader);
			if (record.empty()) {
				slow++;
				record = shader_pack_write(
					shader_compile(key, registers.data(), code.data(), head[2], shader, false, why, sizeof why));
			}
			CompiledShader compiled;
			// One made for each number of bones is done, if not with its branches.
			failed += (!shader_pack_read(record, compiled) || compiled.failed) && (key.pixel || keys.size() == 1 || !key.fixed.empty());
			const uint32_t place[3] = { (uint32_t)(spirv >> 32), (uint32_t)spirv, (uint32_t)record.size() };
			fwrite(place, 4, 3, output);
			fwrite(record.data(), 4, record.size(), output);
		}
	}
	fclose(output);
	printf("%zu %u %u\n", done.size(), failed, slow);
	return 0;
}
