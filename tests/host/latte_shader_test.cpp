// Translates a file of the game's shaders and compiles each with xsdk's compiler; tests/host/latte_shader_test.py
// makes the file and runs this.
//
// usage: latte_shader_test FILE [START STEP [SPIRV_FOLDER]]
// FILE, little-endian: for each shader, its kind (0 vertex, 1 pixel), its number of register words and of microcode
// bytes, LATTE_TEXTURE_UNITS dimensions, the words, the bytes.
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "latte_shader.h"
#include "xsdk/xsc.h"

enum { BONES = 5 };

int main(int argc, char **argv)
{
	FILE *const file = argc > 1 ? fopen(argv[1], "rb") : nullptr;
	if (!file)
		return fprintf(stderr, "usage: latte_shader_test FILE [START STEP [SPIRV_FOLDER]]\n"), 2;
	const int start = argc > 3 ? atoi(argv[2]) : 0, step = argc > 3 ? atoi(argv[3]) : 1;
	setvbuf(stdout, nullptr, _IOLBF, 0);
	uint32_t head[3], translated = 0, compiled = 0, total = 0, packed = 0, specialised = 0, most_constants = 0;
	uint64_t container_bytes = 0;
	for (int number = 0; fread(head, 4, 3, file) == 3; number++) {
		LatteShaderKey key;
		key.pixel = head[0];
		if (key.pixel && getenv("ALPHA"))
			key.alpha_function = atoi(getenv("ALPHA"));
		std::vector<uint32_t> registers(head[1]);
		std::vector<uint8_t> code(head[2]);
		if (fread(key.dimensions, 1, LATTE_TEXTURE_UNITS, file) != LATTE_TEXTURE_UNITS ||
			fread(registers.data(), 4, head[1], file) != head[1] || fread(code.data(), 1, head[2], file) != head[2])
			return fprintf(stderr, "the file is cut short\n"), 2;
		if (number % step != start)
			continue;
		total++;
		for (uint16_t &size : key.block_sizes)
			size = 64;
		LatteShader shader;
		if (!latte_shader_translate(key, registers.data(), code.data(), head[2], shader)) {
			printf("%d %s translate: %s\n", number, head[0] ? "pixel" : "vertex", shader.error.c_str());
			continue;
		}
		translated++;
		// Made for one number of bones, as the title has it, where that decides the shader's branches.
		if (!key.pixel && shader.branch_constants.size() == 1) {
			key.fixed = shader.branch_constants;
			key.fixed[0].bits = (uint32_t)number / step % BONES;
			specialised++;
			latte_shader_translate(key, registers.data(), code.data(), head[2], shader);
		}
		most_constants = shader.constant_count > most_constants ? shader.constant_count : most_constants;
		if (argc > 4) {
			char path[512];
			snprintf(path, sizeof path, "%s/%d.%s.spv", argv[4], number, head[0] ? "frag" : "vert");
			FILE *const output = fopen(path, "wb");
			fwrite(shader.spirv.data(), 4, shader.spirv.size(), output);
			fclose(output);
		}
		XsdkXscOptions options;
		xsdk_xsc_default_options(&options);
		options.optimize = getenv("OPTIMIZE") != nullptr;
		const auto begin = std::chrono::steady_clock::now();
		XsdkXscShader result = {};
		XsdkXscStatus status = xsdk_xsc_compile(shader.spirv.data(), shader.spirv.size(), &options, &result);
		if (status == XSDK_XSC_REGISTERS) {
			key.pack = true;
			packed++;
			latte_shader_translate(key, registers.data(), code.data(), head[2], shader);
			status = xsdk_xsc_compile(shader.spirv.data(), shader.spirv.size(), &options, &result);
		}
		if (getenv("TIMES"))
			printf("%d %s time %.1f ms, %u bytes of microcode, %u of container\n", number, head[0] ? "pixel" : "vertex",
				std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - begin).count(), head[2],
				(unsigned)result.container_bytes);
		if (status != XSDK_XSC_OK) {
			printf("%d %s compile %d: %s\n", number, head[0] ? "pixel" : "vertex", status, result.message);
			continue;
		}
		compiled++;
		container_bytes += result.container_bytes;
		if (argc > 4) {
			// The container, and what latte_shader_test.py sets before it runs it.
			char path[512];
			snprintf(path, sizeof path, "%s/%d.bin", argv[4], number);
			FILE *output = fopen(path, "wb");
			fwrite(result.container, 1, result.container_bytes, output);
			fclose(output);
			snprintf(path, sizeof path, "%s/%d.txt", argv[4], number);
			output = fopen(path, "w");
			fprintf(output, "integers %d\n", shader.integers);
			for (const LatteFixedConstant &fixed : key.fixed)
				fprintf(output, "fixed %d %d %d %d %u\n", fixed.kind, fixed.bank, fixed.index, fixed.channel, (unsigned)fixed.bits);
			for (size_t index = 0; index < result.need_count; index++) {
				const XsdkXscNeed &need = result.needs[index];
				fprintf(output, "need %d %u %u %.17g %.17g %.17g %.17g\n", need.kind, need.reg, need.regs, need.value[0],
					need.value[1], need.value[2], need.value[3]);
			}
			for (size_t index = 0; index < result.resource_count; index++) {
				const XsdkXscResource &resource = result.resources[index];
				fprintf(output, "resource %d %u %u %u\n", resource.kind, resource.binding, resource.reg, resource.regs);
			}
			for (const LatteConstantRange &range : shader.constants)
				fprintf(output, "constant %d %d %d %d %d\n", range.kind, range.bank, range.index, range.count, range.slot);
			for (const LatteBitField &field : shader.bit_fields)
				fprintf(output, "field %d %d %d %d %d %d %d %d\n", field.kind, field.bank, field.index, field.channel, field.low,
					field.width, field.up, field.is_signed);
			for (const uint8_t semantic : shader.inputs)
				fprintf(output, "input %d\n", semantic);
			fclose(output);
		}
		xsdk_xsc_free(&result);
	}
	fclose(file);
	printf("RESULT %u %u %u packed %u specialised %u constants %u container bytes %llu\n", total, translated, compiled, packed, specialised, most_constants,
		(unsigned long long)container_bytes);
	return compiled == total ? 0 : 1;
}
