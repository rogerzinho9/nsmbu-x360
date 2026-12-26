// Prints a hash of the SPIR-V of each shader of a list, for shader_order_test.py.
#include <cstdint>
#include <cstdio>
#include <vector>

#include "shader_pack.h"

int main(int argc, char **argv)
{
	FILE *const list = argc == 2 ? fopen(argv[1], "rb") : nullptr;
	if (!list)
		return 2;
	uint32_t head[3];
	while (fread(head, 4, 3, list) == 3) {
		LatteShaderKey key;
		key.pixel = head[0];
		std::vector<uint32_t> registers(head[1]);
		std::vector<uint8_t> code(head[2]);
		if (fread(key.dimensions, 1, LATTE_TEXTURE_UNITS, list) != LATTE_TEXTURE_UNITS ||
			fread(registers.data(), 4, head[1], list) != head[1] || fread(code.data(), 1, head[2], list) != head[2])
			return 2;
		registers.resize(registers.size() + 64);
		LatteShader shader;
		latte_shader_translate(key, registers.data(), code.data(), head[2], shader);
		printf("%016llx\n", (unsigned long long)shader_hash(shader.spirv.data(), shader.spirv.size()));
	}
}
