#include "shader_pack.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

#include "xsdk/xsc.h"

namespace {

enum : uint32_t { FLAG_PACKED = 1, FLAG_FAILED = 2, HEADER_WORDS = 4, NEED_WORDS = 6, RESOURCE_WORDS = 3 };

// As in the file, which is in the 360's byte order.
struct PlaceInFile {
	uint64_t hash;
	uint32_t offset, bytes;
};

FILE *g_file;
std::vector<PlaceInFile> g_places;

}

CompiledShader shader_compile(LatteShaderKey key, const uint32_t *registers, const uint8_t *microcode, uint32_t bytes,
	LatteShader &shader, bool optimize, char *why, uint32_t why_bytes)
{
	XsdkXscOptions options;
	xsdk_xsc_default_options(&options);
	options.optimize = optimize;
	CompiledShader compiled;
	XsdkXscShader result = {};
	XsdkXscStatus status = xsdk_xsc_compile(shader.spirv.data(), shader.spirv.size(), &options, &result);
	if (status == XSDK_XSC_REGISTERS) {
		key.pack = compiled.packed = true;
		shader = {};
		if (!latte_shader_translate(key, registers, microcode, bytes, shader)) {
			snprintf(why, why_bytes, "%s", shader.error.c_str());
			compiled.failed = true;
			return compiled;
		}
		status = xsdk_xsc_compile(shader.spirv.data(), shader.spirv.size(), &options, &result);
	}
	if (status != XSDK_XSC_OK) {
		snprintf(why, why_bytes, "%s", result.message);
		compiled.failed = true;
		return compiled;
	}
	compiled.container.resize(result.container_bytes / 4);
	// The container is big-endian; its words are held as numbers, which on the 360 is the same bytes.
	for (size_t i = 0; i < compiled.container.size(); i++) {
		const uint8_t *const b = result.container + i * 4;
		compiled.container[i] = (uint32_t)b[0] << 24 | b[1] << 16 | b[2] << 8 | b[3];
	}
	for (size_t i = 0; i < result.need_count; i++) {
		const XsdkXscNeed &need = result.needs[i];
		compiled.needs.push_back({ (uint32_t)need.kind, need.reg,
			{ (float)need.value[0], (float)need.value[1], (float)need.value[2], (float)need.value[3] } });
	}
	for (size_t i = 0; i < result.resource_count; i++)
		compiled.resources.push_back(
			{ (uint32_t)result.resources[i].kind, result.resources[i].binding, result.resources[i].reg });
	xsdk_xsc_free(&result);
	return compiled;
}

std::vector<uint32_t> shader_pack_write(const CompiledShader &shader)
{
	std::vector<uint32_t> words = { (shader.packed ? FLAG_PACKED : 0u) | (shader.failed ? FLAG_FAILED : 0u),
		(uint32_t)shader.needs.size(), (uint32_t)shader.resources.size(), (uint32_t)shader.container.size() };
	for (const CompiledShader::Need &need : shader.needs) {
		words.insert(words.end(), { need.kind, need.reg });
		for (const float value : need.value) {
			uint32_t bits;
			memcpy(&bits, &value, 4);
			words.push_back(bits);
		}
	}
	for (const CompiledShader::Resource &resource : shader.resources)
		words.insert(words.end(), { resource.kind, resource.binding, resource.reg });
	words.insert(words.end(), shader.container.begin(), shader.container.end());
	return words;
}

bool shader_pack_read(const std::vector<uint32_t> &words, CompiledShader &shader)
{
	if (words.size() < HEADER_WORDS)
		return false;
	const uint64_t needs = words[1], resources = words[2], container = words[3];
	if (words.size() != HEADER_WORDS + needs * NEED_WORDS + resources * RESOURCE_WORDS + container)
		return false;
	shader = {};
	shader.packed = words[0] & FLAG_PACKED;
	shader.failed = words[0] & FLAG_FAILED;
	const uint32_t *at = words.data() + HEADER_WORDS;
	for (uint32_t i = 0; i < needs; i++, at += NEED_WORDS) {
		CompiledShader::Need need = { at[0], at[1], {} };
		memcpy(need.value, at + 2, sizeof need.value);
		shader.needs.push_back(need);
	}
	for (uint32_t i = 0; i < resources; i++, at += RESOURCE_WORDS)
		shader.resources.push_back({ at[0], at[1], at[2] });
	shader.container.assign(at, at + container);
	return true;
}

bool shader_pack_open(const char *path)
{
	g_file = fopen(path, "rb");
	uint32_t header[HEADER_WORDS];
	if (!g_file)
		return false;
	if (fread(header, sizeof header, 1, g_file) == 1 && header[0] == SHADER_PACK_MAGIC && header[1] == SHADER_PACK_VERSION) {
		g_places.resize(header[2]);
		if (fread(g_places.data(), sizeof(PlaceInFile), g_places.size(), g_file) == g_places.size())
			return true;
	}
	g_places.clear();
	fclose(g_file);
	g_file = nullptr;
	return false;
}

bool shader_pack_find(uint64_t spirv_hash, CompiledShader &shader)
{
	const auto place = std::lower_bound(g_places.begin(), g_places.end(), spirv_hash,
		[](const PlaceInFile &item, uint64_t hash) { return item.hash < hash; });
	if (place == g_places.end() || place->hash != spirv_hash)
		return false;
	std::vector<uint32_t> words(place->bytes / 4);
	return !fseek(g_file, (long)place->offset, SEEK_SET) && fread(words.data(), 4, words.size(), g_file) == words.size() &&
		shader_pack_read(words, shader);
}
