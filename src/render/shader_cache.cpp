#include "shader_cache.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "core/runtime.h"
#include "debug_panel.h"
#include "gpu_upload.h"
#include "shader_pack.h"
#include "xsdk/xsc.h"

namespace {

enum : uint32_t {
	SQ_VTX_SEMANTIC_0 = 0xA0E0,
	SX_ALPHA_TEST_CONTROL = 0xA104,
	SPI_VS_OUT_ID_0 = 0xA185,
	SPI_PS_INPUT_CNTL_0 = 0xA191,
	SPI_PS_IN_CONTROL_0 = 0xA1B3,
	SQ_PGM_START_PS = 0xA210,
	SQ_PGM_RESOURCES_PS = 0xA214,
	SQ_PGM_START_VS = 0xA216,
	SQ_PGM_RESOURCES_VS = 0xA21A,
	TEXTURE_WORDS_PS = 0xE000,
	TEXTURE_WORDS_VS = 0xE460,
	UNIFORM_BLOCKS_PS = 0xE250,
	UNIFORM_BLOCKS_VS = 0xE7E0,
	WORDS_PER_RESOURCE = 7,
	VS_OUTPUTS = 10,
	SEMANTICS = 32,
	// Places in the structures GX2VertexShader and GX2PixelShader start with, which the translator takes.
	HEADER_WORDS = 52,
	VS_HEADER_OUTPUTS = 4,
	VS_HEADER_SEMANTIC_COUNT = 16,
	VS_HEADER_SEMANTICS = 17,
	PS_HEADER_IN_CONTROL = 2,
	PS_HEADER_INPUTS = 5,
	BLOCK_CONSTANTS_MOST = 256,
	SHADER_BYTES_MOST = 1 << 20,
	ALU_CONSTANTS_VS = 0xC400,
	// A number of bones, or a kind: past it a constant is taken for a quantity, and the shader keeps its branches.
	FIXED_VALUE_MOST = 8,
};

struct Entry {
	std::vector<uint32_t> header;
	uint64_t code;
	LatteShaderKey key;
	bool whole;
	std::unique_ptr<ShaderProgram> program;
};

std::unordered_multimap<uint64_t, Entry> g_programs;
// The microcode's hash by its address, as hashing it for every draw costs more than the draw.
struct Hashed {
	uint32_t bytes;
	uint64_t hash;
	// Of a few of its words, and when those and all of it were last compared, in frames.
	uint64_t sampled, looked, checked;
	uint32_t doubts;
};
std::unordered_map<uint32_t, Hashed> g_hashes;
// Goes up when the game says that any memory may have changed, which it does some six times a frame.
uint32_t g_doubts;
uint32_t g_made, g_failed, g_from_pack, g_compiled, g_known;
// In timebase ticks, since they were last logged.
uint64_t g_translating, g_finding, g_compiling, g_loading;
uint32_t g_made_logged;

// The shaders last drawn with, by the registers they came from: comparing those is far less work than putting together
// the header and the key they are looked up by.
struct Recent {
	ShaderProgram *program = nullptr;
	Hashed *code;
	uint32_t forgotten, start[2], resources, input_count;
	uint32_t inputs[VS_OUTPUTS + SEMANTICS], attributes[8], pixel_interpolators;
	// Of the key, what matters to the shader: a dimension if it has the texture, a size if it indexes the block.
	uint32_t textures, blocks;
	LatteShaderKey key;
};
// The same microcode comes in turns with one number of bones and another, so each place has room for some.
constexpr uint32_t RECENT_SETS = 128, RECENT_WAYS = 4;
struct RecentSet {
	Recent ways[RECENT_WAYS];
	uint32_t oldest;
};
RecentSet g_recent[RECENT_SETS];
// Goes up when microcode changes.
uint32_t g_forgotten;

uint8_t dimension(uint32_t word0)
{
	switch (word0 & 7) {
	case 2: return LATTE_TEXTURE_3D;
	case 3: return LATTE_TEXTURE_CUBE;
	case 4:
	case 5: return LATTE_TEXTURE_ARRAY;
	default: return LATTE_TEXTURE_2D;
	}
}

void read_result(ShaderProgram &program, CompiledShader &result)
{
	program.container = std::move(result.container);
	memset(program.slots, NO_SLOT, sizeof program.slots);
	memset(program.comparisons, NO_SLOT, sizeof program.comparisons);
	for (const CompiledShader::Resource &resource : result.resources) {
		if (resource.kind == XSDK_XSC_UNIFORM_BUFFER)
			program.constants = resource.reg;
		else if (resource.kind == XSDK_XSC_SAMPLER && resource.binding < LATTE_TEXTURE_UNITS)
			program.slots[resource.binding] = (uint8_t)resource.reg;
		else if (resource.kind == XSDK_XSC_COMPARISON && resource.binding < LATTE_TEXTURE_UNITS)
			program.comparisons[resource.binding] = (uint8_t)resource.reg;
	}
	program.constants_end = program.facts.constant_count ? program.constants + program.facts.constant_count : 0;
	for (const CompiledShader::Need &need : result.needs) {
		if (need.kind == XSDK_XSC_LITERAL) {
			program.literals.push_back({ need.reg, { need.value[0], need.value[1], need.value[2], need.value[3] } });
			program.constants_end = std::max(program.constants_end, need.reg + 1);
		} else if (need.kind == XSDK_XSC_FIXED_LOOP) {
			program.loops.push_back(need.reg);
		}
	}
	for (const uint8_t place : program.comparisons)
		if (place != NO_SLOT)
			program.constants_end = std::max<uint32_t>(program.constants_end, place + 1);
}

// For tools/make_shader_pack.py, which makes the shader this way the next time.
void log_variant(const LatteShaderKey &key, uint64_t code_hash)
{
	char dimensions[LATTE_TEXTURE_UNITS + 1] = {}, sizes[LATTE_UNIFORM_BLOCKS * 5 + 1] = {};
	for (uint32_t unit = 0; unit < LATTE_TEXTURE_UNITS; unit++)
		dimensions[unit] = (char)('0' + key.dimensions[unit]);
	int used = 0;
	for (const uint16_t size : key.block_sizes)
		used += snprintf(sizes + used, sizeof sizes - used, used ? ",%X" : "%X", size);
	char fixed[128] = "-";
	used = 0;
	for (const LatteFixedConstant &constant : key.fixed)
		if (used + 32 < (int)sizeof fixed)
			used += snprintf(fixed + used, sizeof fixed - used, "%s%X:%X:%X:%X:%X", used ? "," : "", constant.kind,
				constant.bank, constant.index, constant.channel, (unsigned)constant.bits);
	LOG("[x360] shader variant %016llX %d %d %s %X %s %s", (unsigned long long)code_hash, key.pixel, key.alpha_function,
		dimensions, (unsigned)key.interpolators, sizes, fixed);
}

// The microcode, once, and each header it is used with: the game's layouts have shaders that are in none of its files.
void log_code(const LatteShaderKey &key, const uint32_t *header, const uint8_t *code, uint32_t bytes, uint64_t code_hash)
{
	static std::unordered_set<uint64_t> logged, headers;
	const auto log = [&](const char *what, const uint32_t *words, uint32_t count) {
		constexpr uint32_t WORDS_PER_LINE = 24;
		for (uint32_t at = 0; at < count; at += WORDS_PER_LINE) {
			char line[WORDS_PER_LINE * 8 + 1];
			for (uint32_t i = 0; i < WORDS_PER_LINE && at + i < count; i++)
				snprintf(line + i * 8, 9, "%08X", (unsigned)words[at + i]);
			LOG("[x360] shader %s %016llX %d %X %s", what, (unsigned long long)code_hash, key.pixel, (unsigned)at, line);
		}
	};
	if (headers.insert(shader_hash(header, HEADER_WORDS, code_hash)).second)
		log("header", header, HEADER_WORDS);
	if (code && logged.insert(code_hash).second)
		log("code", (const uint32_t *)code, bytes / 4);
}

// A shader the pack has, but not what it was translated to: the header alone, as its microcode is known.
void log_known(const LatteShaderKey &key, const uint32_t *header, uint64_t code_hash)
{
	log_code(key, header, nullptr, 0, code_hash);
	log_variant(key, code_hash);
}

// words = {} would keep the memory: hundreds of shaders' SPIR-V took megabytes.
void release(std::vector<uint32_t> &words) { std::vector<uint32_t>().swap(words); }

// whole: with its branches, whatever decides them.
std::string make(ShaderProgram &program, LatteShaderKey key, bool whole, const uint32_t *header, const uint8_t *code,
	uint32_t bytes, uint64_t code_hash)
{
	CompiledShader compiled;
	KnownShader known;
	char why[XSDK_XSC_MESSAGE_BYTES] = "it couldn't be on the PC";
	bool found;
	{
		const DebugTimer timer(g_finding);
		found = shader_pack_known(shader_known_hash(key, header, code, bytes, code_hash), key, known);
	}
	program.facts = {};
	if (found) {
		g_known++;
		program.facts = std::move(known.facts);
	} else {
		const DebugTimer timer(g_translating);
		if (!latte_shader_translate(key, header, code, bytes, program.facts))
			return "translating: " + program.facts.error;
	}
	if (!key.pixel && !whole && key.fixed.empty() && !program.facts.branch_constants.empty()) {
		if (!found)
			log_known(key, header, code_hash);
		program.waits = program.usable = true;
		release(program.facts.spirv);
		return {};
	}
	const bool translated = !found;
	{
		const DebugTimer timer(g_finding);
		found = shader_pack_find(translated ? shader_hash(program.facts.spirv.data(), program.facts.spirv.size()) : known.spirv, compiled);
	}
	if (found) {
		g_from_pack++;
		if (translated)
			log_known(key, header, code_hash);
		if (translated && compiled.packed && !compiled.failed) {
			const DebugTimer timer(g_translating);
			key.pack = true;
			program.facts = {};
			latte_shader_translate(key, header, code, bytes, program.facts);
		}
	} else {
		const DebugTimer timer(g_compiling);
		if (!translated) {
			key.pack = false;
			latte_shader_translate(key, header, code, bytes, program.facts);
		}
		g_compiled++;
		log_code(key, header, code, bytes, code_hash);
		log_variant(key, code_hash);
		compiled = shader_compile(key, header, code, bytes, program.facts, false, why, sizeof why);
	}
	release(program.facts.spirv);
	if (compiled.failed)
		return std::string("compiling: ") + why;
	read_result(program, compiled);
	if (program.pixel) {
		const DebugTimer timer(g_loading);
		const NTSTATUS loaded =
			xsdk_shader_load(&program.shader, program.container.data(), (uint32_t)program.container.size() * 4);
		if (!NT_SUCCESS(loaded))
			return "loading";
	}
	program.usable = true;
	return {};
}

// Whether what the entry was made for holds for the key: a block's size only matters if the shader indexes it.
bool serves(
	const Entry &entry, const std::vector<uint32_t> &header, uint64_t code, const LatteShaderKey &key, bool whole)
{
	const LatteShaderKey &made = entry.key;
	if (entry.code != code || entry.header != header || made.pixel != key.pixel ||
		made.alpha_function != key.alpha_function || made.interpolators != key.interpolators ||
		made.fixed != key.fixed || entry.whole != whole)
		return false;
	for (uint32_t unit = 0; unit < LATTE_TEXTURE_UNITS; unit++)
		if ((entry.program->facts.textures >> unit & 1) && made.dimensions[unit] != key.dimensions[unit])
			return false;
	for (uint32_t bank = 0; bank < LATTE_UNIFORM_BLOCKS; bank++)
		if ((entry.program->facts.indexed_blocks >> bank & 1) && made.block_sizes[bank] != key.block_sizes[bank])
			return false;
	return true;
}

constexpr uint32_t FRAMES_PER_CHECK = 16;

// Spread, so they aren't all compared in one frame.
uint64_t checked_at(uint32_t address, uint64_t frame) { return frame - (address >> 8) % (FRAMES_PER_CHECK / 2); }

uint64_t sample_code(const uint32_t *code, uint32_t bytes)
{
	constexpr uint32_t PLACES = 4, WORDS = 4;
	const uint32_t words = bytes / 4;
	if (words <= PLACES * WORDS)
		return shader_hash(code, words);
	uint64_t hash = 0;
	for (uint32_t i = 0; i < PLACES; i++)
		hash = shader_hash(code + (words - WORDS) * i / (PLACES - 1), WORDS, hash);
	return hash;
}

Hashed hash_code(uint32_t address, uint32_t bytes)
{
	const uint32_t *const code = (const uint32_t *)mem::ptr(address);
	const uint64_t frame = gpu_upload_frame();
	return { bytes, shader_hash(code, bytes / 4), sample_code(code, bytes), frame, checked_at(address, frame), g_doubts };
}

// Whether the microcode is what it was. Reading all of it each time the game says that it may have changed took longer than
// the rest of finding the shaders; a change that the sample misses is seen some frames later.
bool same_code(uint32_t address, Hashed &hashed)
{
	const uint64_t frame = gpu_upload_frame();
	if (hashed.doubts == g_doubts || hashed.looked == frame)
		return true;
	const uint32_t *const code = (const uint32_t *)mem::ptr(address);
	const bool check = hashed.checked + FRAMES_PER_CHECK <= frame;
	if (sample_code(code, hashed.bytes) == hashed.sampled && (!check || shader_hash(code, hashed.bytes / 4) == hashed.hash)) {
		hashed.doubts = g_doubts;
		hashed.looked = frame;
		if (check)
			hashed.checked = checked_at(address, frame);
		return true;
	}
	hashed = hash_code(address, hashed.bytes);
	g_forgotten++;
	return false;
}

ShaderProgram *find_or_make(
	const std::vector<uint32_t> &header, const uint32_t *start, const LatteShaderKey &key, bool whole = false)
{
	const uint32_t address = start[0] << 8, bytes = start[1] << 3;
	if (!address || !bytes || bytes > SHADER_BYTES_MOST)
		return nullptr;
	const uint8_t *const code = (const uint8_t *)mem::ptr(address);
	Hashed &hashed = g_hashes[address];
	if (hashed.bytes != bytes) {
		// The recent ones found with the other code there look at this too.
		g_forgotten += hashed.bytes != 0;
		hashed = hash_code(address, bytes);
	} else
		same_code(address, hashed);
	const uint64_t code_hash = hashed.hash;
	const uint64_t hash = shader_hash(header.data(), header.size(), code_hash);
	const auto [first, last] = g_programs.equal_range(hash);
	for (auto it = first; it != last; ++it)
		if (serves(it->second, header, code_hash, key, whole))
			return it->second.program.get();

	const auto begin = std::chrono::steady_clock::now();
	Entry entry{ header, code_hash, key, whole, std::make_unique<ShaderProgram>() };
	entry.program->pixel = key.pixel;
	entry.program->code_hash = code_hash;
	const std::string error = make(*entry.program, key, whole, header.data(), code, bytes, code_hash);
	const auto taken = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - begin);
	g_made++;
	if (!error.empty()) {
		g_failed++;
		LOG("[x360] %s shader %08X can't be done: %s", key.pixel ? "pixel" : "vertex", address, error.c_str());
	}
	if (g_made <= 4 || g_made % 50 == 0)
		LOG("[x360] %u shaders, %u of them optimised, %u can't be done; the last took %u ms", g_made, g_from_pack, g_failed,
			(unsigned)taken.count());
	return g_programs.emplace(hash, std::move(entry))->second.program.get();
}

uint32_t fixed_bits(const uint32_t *registers, const LatteFixedConstant &constant)
{
	if (constant.kind != LATTE_CONSTANT_BLOCK)
		return registers[ALU_CONSTANTS_VS + constant.index * 4 + constant.channel];
	const uint32_t *const words = &registers[UNIFORM_BLOCKS_VS + constant.bank * WORDS_PER_RESOURCE];
	const uint32_t place = constant.index * 16 + constant.channel * 4;
	return words[0] && place < words[1] ? __builtin_bswap32(ld32(words[0] + place)) : 0;
}

// The draw's values of the constants that decide a vertex shader's branches; false if one isn't a small whole number.
bool fix_constants(const uint32_t *registers, const std::vector<LatteFixedConstant> &constants, LatteShaderKey &key)
{
	for (LatteFixedConstant constant : constants) {
		constant.bits = fixed_bits(registers, constant);
		float value;
		memcpy(&value, &constant.bits, 4);
		if (constant.bits > FIXED_VALUE_MOST && !(value >= 0 && value <= FIXED_VALUE_MOST && value == (float)(int)value)) {
			key.fixed.clear();
			return false;
		}
		key.fixed.push_back(constant);
	}
	return true;
}

uint32_t block_size(const uint32_t *registers, bool pixel, uint32_t bank)
{
	const uint32_t *const words = &registers[(pixel ? UNIFORM_BLOCKS_PS : UNIFORM_BLOCKS_VS) + bank * WORDS_PER_RESOURCE];
	return words[0] ? std::min<uint32_t>((words[1] + 1) / 16, BLOCK_CONSTANTS_MOST) : 0;
}

void fill_key(const uint32_t *registers, LatteShaderKey &key)
{
	const uint32_t textures = key.pixel ? TEXTURE_WORDS_PS : TEXTURE_WORDS_VS;
	for (uint32_t unit = 0; unit < LATTE_TEXTURE_UNITS; unit++)
		key.dimensions[unit] = dimension(registers[textures + unit * WORDS_PER_RESOURCE]);
	for (uint32_t bank = 0; bank < LATTE_UNIFORM_BLOCKS; bank++)
		key.block_sizes[bank] = (uint16_t)block_size(registers, key.pixel, bank);
}

RecentSet &recent_for(const uint32_t *start, uint32_t salt)
{
	return g_recent[((start[0] ^ salt) * 2654435761u) >> 25];
}
static_assert(RECENT_SETS == 1u << 7);

Recent &oldest(RecentSet &set)
{
	return set.ways[set.oldest++ % RECENT_WAYS];
}

// Whether what the recent one was found with is still there, the inputs and the alpha test aside.
bool still(const Recent &recent, const uint32_t *registers, const uint32_t *start, uint32_t resources)
{
	const LatteShaderKey &key = recent.key;
	if (!recent.program || recent.forgotten != g_forgotten || recent.start[0] != start[0] || recent.start[1] != start[1] ||
		recent.resources != resources)
		return false;
	const uint32_t textures = key.pixel ? TEXTURE_WORDS_PS : TEXTURE_WORDS_VS;
	for (uint32_t left = recent.textures; left; left &= left - 1) {
		const uint32_t unit = (uint32_t)__builtin_ctz(left);
		if (key.dimensions[unit] != dimension(registers[textures + unit * WORDS_PER_RESOURCE]))
			return false;
	}
	for (uint32_t left = recent.blocks; left; left &= left - 1) {
		const uint32_t bank = (uint32_t)__builtin_ctz(left);
		if (key.block_sizes[bank] != block_size(registers, key.pixel, bank))
			return false;
	}
	for (const LatteFixedConstant &constant : key.fixed)
		if (constant.bits != fixed_bits(registers, constant))
			return false;
	return same_code(start[0] << 8, *recent.code);
}

void remember(Recent &recent, ShaderProgram *program, const LatteShaderKey &key, const uint32_t *start, uint32_t resources)
{
	recent.program = program;
	recent.code = &g_hashes[start[0] << 8];
	recent.forgotten = g_forgotten;
	recent.start[0] = start[0];
	recent.start[1] = start[1];
	recent.resources = resources;
	recent.textures = program->facts.textures;
	recent.blocks = program->facts.indexed_blocks;
	recent.key = key;
}

}

ShaderProgram *shader_cache_pixel(const uint32_t *registers)
{
	const uint32_t *const start = &registers[SQ_PGM_START_PS];
	const uint32_t inputs = std::min<uint32_t>(registers[SPI_PS_IN_CONTROL_0] & 0x3F, 32);
	const uint32_t alpha = registers[SX_ALPHA_TEST_CONTROL];
	const uint8_t alpha_function = (alpha >> 3 & 1) && !(alpha >> 8 & 1) ? alpha & 7 : (uint8_t)LATTE_ALPHA_ALWAYS;
	RecentSet &set = recent_for(start, alpha_function);
	const auto same = [&](const Recent &recent) {
		return still(recent, registers, start, registers[SQ_PGM_RESOURCES_PS]) && recent.key.pixel &&
			recent.key.alpha_function == alpha_function && recent.input_count == registers[SPI_PS_IN_CONTROL_0] &&
			!memcmp(recent.inputs, &registers[SPI_PS_INPUT_CNTL_0], inputs * 4);
	};
	// Half of the world map's draws are flowers and letters one after another, of one shader each.
	static const Recent *last;
	if (last && same(*last))
		return last->program;
	for (const Recent &recent : set.ways)
		if (same(recent)) {
			last = &recent;
			return recent.program;
		}
	static std::vector<uint32_t> header(HEADER_WORDS);
	std::fill(header.begin(), header.end(), 0);
	header[0] = registers[SQ_PGM_RESOURCES_PS];
	header[PS_HEADER_IN_CONTROL] = registers[SPI_PS_IN_CONTROL_0];
	memcpy(&header[PS_HEADER_INPUTS], &registers[SPI_PS_INPUT_CNTL_0], inputs * 4);
	LatteShaderKey key;
	key.pixel = true;
	key.alpha_function = alpha_function;
	fill_key(registers, key);
	ShaderProgram *const program = find_or_make(header, start, key);
	if (program && program->usable) {
		Recent &recent = oldest(set);
		remember(recent, program, key, start, registers[SQ_PGM_RESOURCES_PS]);
		recent.input_count = registers[SPI_PS_IN_CONTROL_0];
		memcpy(recent.inputs, &registers[SPI_PS_INPUT_CNTL_0], inputs * 4);
	}
	return program;
}

ShaderProgram *shader_cache_vertex(const uint32_t *registers, const uint32_t attributes[8], uint32_t pixel_interpolators)
{
	const uint32_t *const start = &registers[SQ_PGM_START_VS];
	RecentSet &set = recent_for(start, pixel_interpolators * 31);
	const auto same = [&](const Recent &recent) {
		return still(recent, registers, start, registers[SQ_PGM_RESOURCES_VS]) && !recent.key.pixel &&
			recent.pixel_interpolators == pixel_interpolators && !memcmp(recent.attributes, attributes, sizeof recent.attributes) &&
			!memcmp(recent.inputs, &registers[SPI_VS_OUT_ID_0], VS_OUTPUTS * 4) &&
			!memcmp(recent.inputs + VS_OUTPUTS, &registers[SQ_VTX_SEMANTIC_0], recent.input_count * 4);
	};
	static const Recent *last;
	if (last && same(*last))
		return last->program;
	for (const Recent &recent : set.ways)
		if (same(recent)) {
			last = &recent;
			return recent.program;
		}
	static std::vector<uint32_t> header(HEADER_WORDS);
	std::fill(header.begin(), header.end(), 0);
	header[0] = registers[SQ_PGM_RESOURCES_VS];
	memcpy(&header[VS_HEADER_OUTPUTS], &registers[SPI_VS_OUT_ID_0], VS_OUTPUTS * 4);
	// The registers don't say how many inputs the shader has, and hold an earlier shader's after its own: the ones past
	// the last the fetch shader gives aren't its, nor are repeats at the end: registers never written read 0.
	uint32_t count = 0;
	uint32_t seen[8] = {};
	uint32_t looked_at = 0;
	for (uint32_t i = 0; i < SEMANTICS && (registers[SQ_VTX_SEMANTIC_0 + i] & 0xFF) != 0xFF; i++) {
		const uint32_t semantic = registers[SQ_VTX_SEMANTIC_0 + i] & 0xFF;
		if (attributes[semantic / 32] & ~seen[semantic / 32] & 1u << semantic % 32)
			count = i + 1;
		seen[semantic / 32] |= 1u << semantic % 32;
		looked_at = i + 1;
	}
	// The one that ended the list too.
	looked_at = std::min<uint32_t>(looked_at + 1, SEMANTICS);
	header[VS_HEADER_SEMANTIC_COUNT] = std::min<uint32_t>(count, 16);
	memcpy(&header[VS_HEADER_SEMANTICS], &registers[SQ_VTX_SEMANTIC_0], header[VS_HEADER_SEMANTIC_COUNT] * 4);
	LatteShaderKey key;
	fill_key(registers, key);
	ShaderProgram *program = find_or_make(header, start, key);
	if (!program || !program->usable)
		return program;
	key.interpolators = pixel_interpolators & ~program->facts.interpolators;
	const bool whole = program->waits && !fix_constants(registers, program->facts.branch_constants, key);
	const uint32_t textures = program->facts.textures, blocks = program->facts.indexed_blocks;
	if (key.interpolators || program->waits)
		program = find_or_make(header, start, key, whole);
	// A whole one's constants weren't small numbers; whether they are now is looked at each time.
	if (program && program->usable && !whole) {
		Recent &recent = oldest(set);
		remember(recent, program, key, start, registers[SQ_PGM_RESOURCES_VS]);
		recent.textures |= textures;
		recent.blocks |= blocks;
		recent.pixel_interpolators = pixel_interpolators;
		recent.input_count = looked_at;
		memcpy(recent.attributes, attributes, sizeof recent.attributes);
		memcpy(recent.inputs, &registers[SPI_VS_OUT_ID_0], VS_OUTPUTS * 4);
		memcpy(recent.inputs + VS_OUTPUTS, &registers[SQ_VTX_SEMANTIC_0], looked_at * 4);
	}
	return program;
}

void shader_cache_log_use()
{
	constexpr uint64_t TICKS_PER_MS = 50000;
	const auto ms = [](uint64_t &ticks) { return (unsigned)(std::exchange(ticks, 0) / TICKS_PER_MS); };
	const uint32_t made = g_made - std::exchange(g_made_logged, g_made);
	if (made)
		LOG("[x360] shaders: %u made, %u of them known; translating %u ms, from the pack %u ms, compiling %u ms, loading %u ms", made, std::exchange(g_known, 0),
			ms(g_translating), ms(g_finding), ms(g_compiling), ms(g_loading));
}

ShaderCounts shader_cache_counts() { return { g_made, g_compiled, g_failed }; }

void shader_cache_invalidate(uint32_t address, uint32_t bytes)
{
	const uint64_t end = (uint64_t)address + bytes;
	if (!address && bytes == ~0u) {
		g_doubts++;
		return;
	}
	if (std::erase_if(g_hashes,
			[&](const auto &item) { return item.first < end && (uint64_t)item.first + item.second.bytes > address; }))
		g_forgotten++;
}

const XsdkShader *shader_cache_laid_out(ShaderProgram &vertex, const VertexLayout &layout)
{
	const auto same = [&](const std::unique_ptr<ShaderProgram::Laid> &laid) {
		const VertexLayout &other = laid->layout;
		return other.elements.size() == layout.elements.size() &&
			!memcmp(other.strides, layout.strides, sizeof layout.strides) &&
			!memcmp(other.elements.data(), layout.elements.data(), layout.elements.size() * sizeof(XsdkVertexElement));
	};
	const auto found = std::find_if(vertex.laid.begin(), vertex.laid.end(), same);
	if (found != vertex.laid.end())
		return (*found)->shader.microcode ? &(*found)->shader : nullptr;
	auto laid = std::make_unique<ShaderProgram::Laid>();
	laid->layout = layout;
	XsdkShader &shader = laid->shader;
	shader = {};
	NTSTATUS status = xsdk_shader_load(&shader, vertex.container.data(), (uint32_t)vertex.container.size() * 4);
	if (NT_SUCCESS(status))
		status = xsdk_shader_set_vertex_layout(
			&shader, layout.elements.data(), (uint32_t)layout.elements.size(), layout.strides);
	if (NT_SUCCESS(status) && vertex.facts.textures)
		status = xsdk_shader_move_textures(&shader, VERTEX_TEXTURE_SLOT);
	if (!NT_SUCCESS(status)) {
		LOG("[x360] a vertex shader can't be given its layout: 0x%08X", (unsigned)status);
		shader.microcode = nullptr;
	}
	vertex.laid.push_back(std::move(laid));
	return NT_SUCCESS(status) ? &vertex.laid.back()->shader : nullptr;
}
