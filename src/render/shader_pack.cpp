#include "shader_pack.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

#include "xsdk/xsc.h"

namespace {

enum : uint32_t { FLAG_PACKED = 1, FLAG_FAILED = 2, RECORD_HEADER_WORDS = 4, NEED_WORDS = 6, RESOURCE_WORDS = 3 };

FILE *g_file;
std::vector<ShaderPlace> g_places, g_known;
std::vector<ShaderChunk> g_chunks;
// All the chunks, as in the file, if there was memory for them.
uint8_t *g_packed;
struct Unpacked {
	uint32_t chunk = UINT32_MAX, used = 0;
	std::vector<uint32_t> words;
};
constexpr uint32_t UNPACKED = 4;
Unpacked g_unpacked[UNPACKED];
uint32_t g_uses;

bool unpack(uint32_t index, Unpacked &to)
{
	const ShaderChunk &chunk = g_chunks[index];
	to.chunk = UINT32_MAX;
	to.words.resize((chunk.bytes + 3) / 4);
	std::vector<uint8_t> read;
	const uint8_t *packed = g_packed + (chunk.offset - g_chunks[0].offset);
	if (!g_packed) {
		read.resize(chunk.packed);
		packed = read.data();
		if (fseek(g_file, (long)chunk.offset, SEEK_SET) || fread(read.data(), 1, chunk.packed, g_file) != chunk.packed)
			return false;
	}
	if (!lz4_unpack(packed, chunk.packed, (uint8_t *)to.words.data(), chunk.bytes))
		return false;
	to.chunk = index;
	return true;
}

// Good until the next call.
const uint32_t *record(const ShaderPlace &place)
{
	const auto after = std::upper_bound(g_chunks.begin(), g_chunks.end(), place.at,
		[](uint32_t at, const ShaderChunk &chunk) { return at < chunk.at; });
	const uint32_t index = (uint32_t)(after - g_chunks.begin()) - 1;
	if (after == g_chunks.begin() || place.at - g_chunks[index].at + place.bytes > g_chunks[index].bytes)
		return nullptr;
	Unpacked *best = g_unpacked;
	for (Unpacked &item : g_unpacked) {
		if (item.chunk == index) {
			best = &item;
			break;
		}
		if (item.used < best->used)
			best = &item;
	}
	best->used = ++g_uses;
	if (best->chunk != index && !unpack(index, *best))
		return nullptr;
	return best->words.data() + (place.at - g_chunks[index].at) / 4;
}

template <class Item> bool read_table(std::vector<Item> &items, uint32_t count)
{
	items.resize(count);
	return fread(items.data(), sizeof(Item), count, g_file) == count;
}

std::vector<ShaderPlace>::const_iterator first_of(const std::vector<ShaderPlace> &places, uint64_t hash)
{
	return std::lower_bound(places.begin(), places.end(), hash, [](const ShaderPlace &item, uint64_t key) { return item.hash < key; });
}

// The parameters a vertex shader exports, by its control flow, a bit each: only their semantics are read from the header.
uint32_t exported(const uint8_t *code, uint32_t bytes)
{
	enum : uint32_t { EXPORT = 0x27, EXPORT_DONE = 0x28, PARAMETER = 2 };
	const auto word = [&](uint32_t at) { return (uint32_t)code[at] | code[at + 1] << 8 | code[at + 2] << 16 | (uint32_t)code[at + 3] << 24; };
	uint32_t mask = 0;
	for (uint32_t at = 0; at + 8 <= bytes; at += 8) {
		const uint32_t low = word(at), high = word(at + 4), opcode = high >> 23 & 0x7F;
		// A clause of the ALU has two bits more, and no end.
		if (high >> 28 & 2)
			continue;
		if ((opcode == EXPORT || opcode == EXPORT_DONE) && (low >> 13 & 3) == PARAMETER)
			for (uint32_t i = 0; i <= (high >> 17 & 0xF); i++)
				if ((low & 0x1FFF) + i < 32)
					mask |= 1u << ((low & 0x1FFF) + i);
		if (high >> 21 & 1)
			break;
	}
	return mask;
}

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

bool shader_pack_read(const uint32_t *words, size_t count, CompiledShader &shader)
{
	if (count < RECORD_HEADER_WORDS)
		return false;
	const uint64_t needs = words[1], resources = words[2], container = words[3];
	if (count != RECORD_HEADER_WORDS + needs * NEED_WORDS + resources * RESOURCE_WORDS + container)
		return false;
	shader = {};
	shader.packed = words[0] & FLAG_PACKED;
	shader.failed = words[0] & FLAG_FAILED;
	const uint32_t *at = words + RECORD_HEADER_WORDS;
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

uint64_t shader_known_hash(const LatteShaderKey &key, const uint32_t *header, const uint8_t *code, uint32_t bytes, uint64_t code_hash)
{
	enum : uint32_t { VS_OUTPUTS = 4, VS_COUNT = 16, VS_INPUTS = 17, PS_CONTROL = 2, PS_INPUTS = 5 };
	uint32_t words[96], count = 0;
	words[count++] = key.pixel | key.alpha_function << 8;
	words[count++] = key.interpolators;
	const uint32_t inputs = std::min<uint32_t>(key.pixel ? header[PS_CONTROL] & 0x3F : header[VS_COUNT], 32);
	words[count++] = inputs;
	for (uint32_t i = 0; i < inputs; i++)
		words[count++] = header[(key.pixel ? PS_INPUTS : VS_INPUTS) + i] & 0xFF;
	if (!key.pixel)
		for (uint32_t left = exported(code, bytes); left; left &= left - 1) {
			const uint32_t i = (uint32_t)__builtin_ctz(left);
			words[count++] = i << 8 | (header[VS_OUTPUTS + i / 4] >> (i % 4 * 8) & 0xFF);
		}
	uint64_t hash = shader_hash(words, count, code_hash);
	for (const LatteFixedConstant &fixed : key.fixed) {
		const uint32_t constant[3] = { (uint32_t)fixed.kind << 8 | fixed.bank, (uint32_t)fixed.index << 8 | fixed.channel, fixed.bits };
		hash = shader_hash(constant, 3, hash);
	}
	return hash;
}

namespace {

// Each list is a count and its items' words. The same function reads and writes, so that the two can't differ.
struct Writer {
	std::vector<uint32_t> words;
	template <class T> void operator()(T &value) { words.push_back((uint32_t)value); }
	template <class T> void size(std::vector<T> &items) { words.push_back((uint32_t)items.size()); }
};
struct Reader {
	const uint32_t *at, *end;
	bool good = true;
	uint32_t next() { return at < end ? *at++ : (good = false, 0); }
	template <class T> void operator()(T &value) { value = (T)next(); }
	template <class T> void size(std::vector<T> &items)
	{
		const uint32_t count = next();
		if (count > (uint32_t)(end - at))
			good = false;
		else
			items.resize(count);
	}
};

template <class Walker> void walk(Walker &word, LatteShader &facts)
{
	word.size(facts.constants);
	for (LatteConstantRange &item : facts.constants)
		word(item.kind), word(item.bank), word(item.index), word(item.count), word(item.slot);
	word(facts.constant_count);
	word.size(facts.bit_fields);
	for (LatteBitField &item : facts.bit_fields)
		word(item.kind), word(item.bank), word(item.index), word(item.channel), word(item.low), word(item.width), word(item.up),
			word(item.is_signed);
	word(facts.integers);
	word.size(facts.inputs);
	for (uint8_t &item : facts.inputs)
		word(item);
	word(facts.interpolators), word(facts.textures), word(facts.shadow_textures), word(facts.gathered_textures), word(facts.indexed_blocks);
	word.size(facts.branch_constants);
	for (LatteFixedConstant &item : facts.branch_constants)
		word(item.kind), word(item.bank), word(item.index), word(item.channel), word(item.bits);
	word(facts.color_outputs), word(facts.kills), word(facts.writes_depth), word(facts.loops);
}

}

std::vector<uint32_t> shader_known_write(const LatteShaderKey &key, const KnownShader &known)
{
	Writer writer;
	writer.words = { (uint32_t)(known.spirv >> 32), (uint32_t)known.spirv, known.packed };
	LatteShader facts = known.facts;
	walk(writer, facts);
	for (uint32_t left = facts.textures; left; left &= left - 1)
		writer.words.push_back(key.dimensions[__builtin_ctz(left)]);
	for (uint32_t left = facts.indexed_blocks; left; left &= left - 1)
		writer.words.push_back(key.block_sizes[__builtin_ctz(left)]);
	return writer.words;
}

bool shader_known_read(const uint32_t *words, uint32_t count, const LatteShaderKey &key, KnownShader &known)
{
	Reader reader = { words, words + count };
	known = {};
	known.spirv = (uint64_t)reader.next() << 32;
	known.spirv |= reader.next();
	known.packed = reader.next();
	walk(reader, known.facts);
	for (uint32_t left = known.facts.textures & ((1u << LATTE_TEXTURE_UNITS) - 1); left; left &= left - 1)
		if (reader.next() != key.dimensions[__builtin_ctz(left)])
			return false;
	for (uint32_t left = known.facts.indexed_blocks & ((1u << LATTE_UNIFORM_BLOCKS) - 1); left; left &= left - 1)
		if (reader.next() != key.block_sizes[__builtin_ctz(left)])
			return false;
	return reader.good && reader.at == reader.end;
}

bool lz4_unpack(const uint8_t *in, uint32_t in_bytes, uint8_t *out, uint32_t out_bytes)
{
	enum : uint32_t { MATCH_LEAST = 4, LONG = 15 };
	const uint8_t *const in_end = in + in_bytes;
	uint8_t *const begin = out, *const out_end = out + out_bytes;
	const auto length = [&](uint32_t &count) {
		if (count != LONG)
			return true;
		uint8_t more;
		do {
			if (in == in_end)
				return false;
			count += more = *in++;
		} while (more == 255);
		return true;
	};
	while (in < in_end) {
		const uint8_t token = *in++;
		uint32_t literals = token >> 4, match = token & 15;
		if (!length(literals) || literals > (size_t)(in_end - in) || literals > (size_t)(out_end - out))
			return false;
		memcpy(out, in, literals);
		out += literals;
		in += literals;
		if (in == in_end)
			break;
		if (in_end - in < 2)
			return false;
		const uint32_t distance = in[0] | (uint32_t)in[1] << 8;
		in += 2;
		if (!length(match))
			return false;
		match += MATCH_LEAST;
		if (!distance || distance > (size_t)(out - begin) || match > (size_t)(out_end - out))
			return false;
		const uint8_t *from = out - distance;
		if (distance >= 4)
			for (; match >= 4; match -= 4, from += 4, out += 4)
				memcpy(out, from, 4);
		while (match--)
			*out++ = *from++;
	}
	return out == out_end;
}

bool shader_pack_open(const char *path, void *(*memory)(uint32_t bytes))
{
	g_file = fopen(path, "rb");
	uint32_t header[SHADER_PACK_HEADER_WORDS];
	if (!g_file)
		return false;
	// newlib's buffer would be filled 1 KB at a time.
	setvbuf(g_file, nullptr, _IONBF, 0);
	if (fread(header, sizeof header, 1, g_file) == 1 && header[0] == SHADER_PACK_MAGIC && header[1] == SHADER_PACK_VERSION && header[4] &&
		read_table(g_places, header[2]) && read_table(g_known, header[3]) && read_table(g_chunks, header[4])) {
		const uint32_t bytes = g_chunks.back().offset + g_chunks.back().packed - g_chunks[0].offset;
		g_packed = (uint8_t *)memory(bytes);
		if (g_packed && fread(g_packed, 1, bytes, g_file) != bytes)
			g_packed = nullptr;
		return true;
	}
	g_places.clear();
	g_known.clear();
	fclose(g_file);
	g_file = nullptr;
	return false;
}

bool shader_pack_known(uint64_t hash, const LatteShaderKey &key, KnownShader &known)
{
	for (auto place = first_of(g_known, hash); place != g_known.end() && place->hash == hash; ++place) {
		const uint32_t *const words = record(*place);
		if (words && shader_known_read(words, place->bytes / 4, key, known))
			return true;
	}
	return false;
}

bool shader_pack_find(uint64_t spirv_hash, CompiledShader &shader)
{
	const auto place = first_of(g_places, spirv_hash);
	if (place == g_places.end() || place->hash != spirv_hash)
		return false;
	const uint32_t *const words = record(*place);
	return words && shader_pack_read(words, place->bytes / 4, shader);
}
