#include "latte_draw.h"
#include "debug_panel.h"

#include <altivec.h>
// Its macros, which are C++'s and this file's names.
#undef vector
#undef pixel
#undef bool

#include <algorithm>
#include <bit>
#include <cstring>
#include <unordered_map>
#include <vector>

#include "core/runtime.h"
#include "x360_prefetch.h"
#include "gpu_upload.h"
#include "guest_memory.h"
#include "latte_state.h"
#include "latte_texture.h"
#include "render_targets.h"
#include "streamed_data.h"
#include "shader_cache.h"
#include "texture_cache.h"
#include "vertex_stream.h"

namespace {

enum : uint32_t {
	PA_SC_GENERIC_SCISSOR_TL = 0xA090,
	PA_SC_GENERIC_SCISSOR_BR = 0xA091,
	CB_TARGET_MASK = 0xA08E,
	CB_BLEND_RED = 0xA105,
	SX_ALPHA_REF = 0xA10E,
	SX_ALPHA_TEST_CONTROL = 0xA104,
	ALPHA_TEST_ON = 1 << 3,
	DB_DEPTH_CONTROL = 0xA200,
	PA_CL_CLIP_CNTL = 0xA204,
	SQ_PGM_START_PS = 0xA210,
	SQ_PGM_START_VS = 0xA216,
	CB_BLEND0_CONTROL = 0xA1E0,
	CB_COLOR_CONTROL = 0xA202,
	VGT_MULTI_PRIM_IB_RESET_INDX = 0xA103,
	VGT_MULTI_PRIM_IB_RESET_EN = 0xA2A5,
	ALU_CONSTANTS_PS = 0xC000,
	ALU_CONSTANTS_VS = 0xC400,
	TEXTURE_WORDS_PS = 0xE000,
	TEXTURE_WORDS_VS = 0xE460,
	UNIFORM_BLOCKS_PS = 0xE250,
	UNIFORM_BLOCKS_VS = 0xE7E0,
	SAMPLERS = 0xF000,
	VERTEX_SAMPLER = 18,
	WORDS_PER_RESOURCE = 7,
	WORDS_PER_SAMPLER = 3,
	RASTER_OFF = 1 << 22,
	CLIP_Z_FROM_0 = 1 << 19,
	SCISSOR_MASK = 0x7FFF,
	// The most indices a draw packet takes, less what doesn't make whole lines, triangles or quads.
	INDICES_MOST = 65532,
	FETCH_LOOPS_VERTEX = 0,
	STAGE_LOOPS = 16,
	CONSTANTS = 256,
	VERTICES_MOST = 1 << 20,
	// Where the CPU sees physical memory.
	PHYSICAL_VIEW = 0xA0000000,
};

enum : uint32_t {
	GX2_POINTS = 1,
	GX2_LINES = 2,
	GX2_LINE_STRIP = 3,
	GX2_TRIANGLES = 4,
	GX2_TRIANGLE_FAN = 5,
	GX2_TRIANGLE_STRIP = 6,
	GX2_LINE_LOOP = 0x12,
	GX2_QUADS = 0x13,
	GX2_QUAD_STRIP = 0x14,
	INDEX_U16_LE = 0,
	INDEX_U32_LE = 1,
	INDEX_U16 = 4,
	INDEX_U32 = 9,
};

DrawTotals g_totals;
bool g_trace;

struct Indices {
	// Empty for a draw of the vertices as they come.
	std::vector<uint32_t> values;
	uint32_t xenos_primitive;
	// The vertices drawn, before the base vertex is added.
	uint32_t first, count;
	// How many there are, and where the GPU has them if they are kept there.
	uint32_t total, address;
};

uint32_t read_index(uint32_t address, uint32_t type, uint32_t i)
{
	if (!address)
		return i;
	switch (type) {
	case INDEX_U16_LE: return __builtin_bswap16(ld16(address + i * 2));
	case INDEX_U32_LE: return __builtin_bswap32(ld32(address + i * 4));
	case INDEX_U16: return ld16(address + i * 2);
	default: return ld32(address + i * 4);
	}
}

// Lists and unbroken strips stay as they are; Xenos draws the rest here as lists of lines or triangles.
bool make_indices(const uint32_t *registers, uint32_t primitive, uint32_t count, uint32_t type, uint32_t address,
	Indices &indices)
{
	std::vector<uint32_t> &out = indices.values;
	out.clear();
	const auto at = [&](uint32_t i) { return read_index(address, type, i); };
	const bool strip = primitive == GX2_LINE_STRIP || primitive == GX2_TRIANGLE_STRIP;
	const bool restarts = address && strip && (registers[VGT_MULTI_PRIM_IB_RESET_EN] & 1);
	const uint32_t restart = registers[VGT_MULTI_PRIM_IB_RESET_INDX];
	const bool as_lists = strip && (restarts || count > INDICES_MOST);
	indices.xenos_primitive = XSDK_PRIMITIVE_TRIANGLE_LIST;
	switch (primitive) {
	case GX2_POINTS:
	case GX2_LINES:
	case GX2_TRIANGLES:
	case GX2_LINE_STRIP:
	case GX2_TRIANGLE_STRIP:
		if (!as_lists) {
			indices.xenos_primitive = primitive == GX2_POINTS ? XSDK_PRIMITIVE_POINT_LIST
				: primitive == GX2_LINES                      ? XSDK_PRIMITIVE_LINE_LIST
				: primitive == GX2_LINE_STRIP                 ? XSDK_PRIMITIVE_LINE_STRIP
				: primitive == GX2_TRIANGLE_STRIP             ? XSDK_PRIMITIVE_TRIANGLE_STRIP
															  : XSDK_PRIMITIVE_TRIANGLE_LIST;
			if (address || count > INDICES_MOST)
				for (uint32_t i = 0; i < count; i++)
					out.push_back(at(i));
			break;
		}
		for (uint32_t start = 0; start < count;) {
			uint32_t end = start;
			while (end < count && !(restarts && at(end) == restart))
				end++;
			if (primitive == GX2_LINE_STRIP) {
				indices.xenos_primitive = XSDK_PRIMITIVE_LINE_LIST;
				for (uint32_t i = start; i + 1 < end; i++)
					out.insert(out.end(), { at(i), at(i + 1) });
			} else {
				for (uint32_t i = start; i + 2 < end; i++) {
					const uint32_t odd = (i - start) & 1;
					out.insert(out.end(), { at(i + odd), at(i + 1 - odd), at(i + 2) });
				}
			}
			start = end + 1;
		}
		break;
	case GX2_TRIANGLE_FAN:
		for (uint32_t i = 1; i + 1 < count; i++)
			out.insert(out.end(), { at(0), at(i), at(i + 1) });
		break;
	case GX2_QUADS:
		for (uint32_t i = 0; i + 3 < count; i += 4)
			out.insert(out.end(), { at(i), at(i + 1), at(i + 2), at(i), at(i + 2), at(i + 3) });
		break;
	case GX2_QUAD_STRIP:
		for (uint32_t i = 0; i + 3 < count; i += 2)
			out.insert(out.end(), { at(i), at(i + 1), at(i + 2), at(i + 1), at(i + 3), at(i + 2) });
		break;
	case GX2_LINE_LOOP:
		indices.xenos_primitive = XSDK_PRIMITIVE_LINE_LIST;
		for (uint32_t i = 0; i < count; i++)
			out.insert(out.end(), { at(i), at((i + 1) % count) });
		break;
	default:
		return false;
	}
	indices.first = 0;
	indices.count = count;
	if (!out.empty()) {
		const auto [low, high] = std::minmax_element(out.begin(), out.end());
		indices.first = *low;
		indices.count = *high - *low + 1;
	} else if (primitive != GX2_POINTS && primitive != GX2_LINES && primitive != GX2_TRIANGLES &&
		(as_lists || !strip)) {
		indices.count = 0;
	}
	return true;
}

// Indices the GPU has already, of draws that repeat.
struct KeptIndices {
	Indices indices;
	KeptPlace place;
	uint64_t contents, sampled, checked, used;
	// There was no room for indices from the file: till when they aren't read again.
	uint64_t retry;
	uint32_t same;
	bool made;
};

enum : uint32_t {
	SAME_TIMES = 2,
	FRAMES_PER_CHECK = 16,
	KEPT_INDICES_MOST = 4096,
};

uint32_t write_indices(const Indices &indices, bool wide, const GpuUpload &memory);

// make_indices, through what was made before.
bool find_indices(const uint32_t *registers, uint32_t primitive, uint32_t count, uint32_t type, uint32_t address,
	Indices &indices)
{
	static std::unordered_map<uint64_t, KeptIndices> table;
	indices.address = 0;
	if (!address) {
		const bool made = make_indices(registers, primitive, count, type, address, indices);
		indices.total = (uint32_t)indices.values.size();
		return made;
	}
	if (table.size() > KEPT_INDICES_MOST)
		table.clear();
	const uint32_t bytes = count * (type == INDEX_U32 || type == INDEX_U32_LE ? 4 : 2);
	uint64_t key = (uint64_t)address << 32 | count;
	key = key * 0x9E3779B97F4A7C15ull ^ (uint64_t)registers[VGT_MULTI_PRIM_IB_RESET_INDX] << 16 ^ primitive << 8 ^ type << 4 ^
		(registers[VGT_MULTI_PRIM_IB_RESET_EN] & 1);
	KeptIndices &kept = table[key];
	const uint64_t frame = gpu_upload_frame();
	const bool fixed = streamed(address);
	const auto take_kept = [&] {
		indices.values.clear();
		indices.xenos_primitive = kept.indices.xenos_primitive;
		indices.first = kept.indices.first;
		indices.count = kept.indices.count;
		indices.total = kept.indices.total;
		indices.address = kept.indices.address;
		return true;
	};
	if (kept.made) {
		const bool check = kept.checked + FRAMES_PER_CHECK <= frame;
		if (kept_there(kept.place) &&
			(fixed ||
				(kept_hash(address, bytes, false) == kept.sampled &&
					(!check || kept_hash(address, bytes, true) == kept.contents)))) {
			if (check)
				kept.checked = frame;
			return take_kept();
		}
		// Its part was given up, or it changed, which the comparison of all of it below tells.
		kept.made = fixed && kept_still(kept.place);
	}
	const bool waits = fixed && kept.retry > frame;
	// Till the disk has them, those that were given up do.
	if ((waits && !streamed_quick()) || (fixed && streamed_later(address, bytes)))
		return kept.made && take_kept();
	kept.made = false;
	const uint32_t from = fixed ? streamed_read(STREAMED_INDICES, address, bytes) : address;
	const bool read = from && make_indices(registers, primitive, count, type, from, indices);
	streamed_done();
	if (!read)
		return false;
	indices.total = (uint32_t)indices.values.size();
	const uint64_t contents = fixed ? 0 : kept_hash(address, bytes, true);
	kept.same = kept.contents == contents ? kept.same + (kept.used != frame) : 0;
	kept.used = frame;
	kept.contents = contents;
	if ((!fixed && kept.same < SAME_TIMES) || !indices.total || waits)
		return true;
	const bool wide = indices.count > 65536;
	const GpuUpload memory = kept_take(indices.total * (wide ? 4 : 2) + 2, kept.place);
	if (!memory.words) {
		kept.retry = frame + FRAMES_PER_CHECK;
		return true;
	}
	indices.address = write_indices(indices, wide, memory);
	if (fixed)
		kept_watch(kept.place, indices.address, indices.total * (wide ? 4 : 2));
	kept.indices.xenos_primitive = indices.xenos_primitive;
	kept.indices.first = indices.first;
	kept.indices.count = indices.count;
	kept.indices.total = indices.total;
	kept.indices.address = indices.address;
	kept.sampled = fixed ? 0 : kept_hash(address, bytes, false);
	// Spread, so they aren't all compared in one frame.
	kept.checked = frame - key % FRAMES_PER_CHECK;
	kept.made = true;
	return true;
}

using Word [[gnu::may_alias]] = uint32_t;

// As the shader takes a constant: an integer it works on is held as the float of its value.
float constant_value(uint32_t bits, bool integers)
{
	const uint32_t exponent = bits >> 23 & 0xFF;
	if (integers && (bits & 0x7FFFFF) && (exponent == 0 || exponent == 0xFF))
		return (float)(int32_t)bits;
	float value;
	memcpy(&value, &bits, 4);
	return value;
}

// Asks for the blocks a draw's constants are in, which are read once the rest of it is ready.
void prefetch_constants(const uint32_t *registers, const ShaderProgram &program)
{
	constexpr uint32_t LINES_MOST = 16;
	const uint32_t blocks = program.pixel ? UNIFORM_BLOCKS_PS : UNIFORM_BLOCKS_VS;
	for (const LatteConstantRange &range : program.facts.constants) {
		if (range.kind != LATTE_CONSTANT_BLOCK)
			continue;
		const uint32_t *const words = &registers[blocks + range.bank * WORDS_PER_RESOURCE];
		const uint32_t vectors = words[0] ? (words[1] + 1) / 16 : 0;
		if (range.index < vectors)
			x360_prefetch_range(mem::ptr(words[0] + range.index * 16), std::min<uint32_t>(range.count, vectors - range.index) * 16, LINES_MOST);
	}
}

// Copied from the game, at most with the bytes turned round and integers made floats.
bool is_copied(const LatteConstantRange &range)
{
	return range.count && (range.kind == LATTE_CONSTANT_BLOCK || range.kind == LATTE_CONSTANT_REGISTER);
}

// copied: also what set_constants copies by itself.
void read_constants(const uint32_t *registers, const ShaderProgram &program, float (*values)[4], bool copied = true)
{
	if (copied)
		memset(values, 0, program.constants_end * sizeof values[0]);
	const bool pixel = program.pixel;
	const uint32_t blocks = pixel ? UNIFORM_BLOCKS_PS : UNIFORM_BLOCKS_VS;
	const uint32_t textures = pixel ? TEXTURE_WORDS_PS : TEXTURE_WORDS_VS;
	const bool integers = program.facts.integers;
	for (const LatteConstantRange &range : program.facts.constants) {
		if (!copied && is_copied(range))
			continue;
		float(*const output)[4] = &values[program.constants + range.slot];
		switch (range.kind) {
		case LATTE_CONSTANT_BLOCK: {
			const uint32_t *const words = &registers[blocks + range.bank * WORDS_PER_RESOURCE];
			const uint32_t vectors = words[0] ? (words[1] + 1) / 16 : 0;
			if (!integers && range.index < vectors) {
				// Moved as whole numbers: a value that changes registers through memory stalls the console's CPU.
				const uint32_t count = std::min<uint32_t>(range.count, vectors - range.index) * 4;
				const uint32_t *const from = (const uint32_t *)mem::ptr(words[0] + range.index * 16);
				Word *const to = (Word *)output;
				for (uint32_t i = 0; i < count; i++)
					to[i] = __builtin_bswap32(from[i]);
				break;
			}
			for (uint32_t i = 0; i < range.count && range.index + i < vectors; i++)
				for (uint32_t k = 0; k < 4; k++)
					// Uniform blocks are little-endian: the game swaps them for the Wii U's GPU.
					output[i][k] =
						constant_value(__builtin_bswap32(ld32(words[0] + (range.index + i) * 16 + k * 4)), integers);
			break;
		}
		case LATTE_CONSTANT_REGISTER: {
			const uint32_t *const words = &registers[(pixel ? ALU_CONSTANTS_PS : ALU_CONSTANTS_VS) + range.index * 4];
			if (!integers) {
				memcpy(output, words, range.count * 16u);
				break;
			}
			for (uint32_t i = 0; i < range.count * 4u; i++)
				output[i / 4][i % 4] = constant_value(words[i], integers);
			break;
		}
		case LATTE_CONSTANT_TEXTURE_SIZE:
		case LATTE_CONSTANT_TEXTURE_SLICES: {
			const uint32_t *const words = &registers[textures + range.bank * WORDS_PER_RESOURCE];
			const float width = (float)(((words[0] >> 19 & 0x1FFF) + 1)), height = (float)((words[1] & 0x1FFF) + 1);
			const float levels = (float)((words[5] & 0xF) + 1);
			const float slices = (float)latte_kept_slices(words[0] & 7, (uint32_t)width, (uint32_t)height, (words[1] >> 13 & 0x1FFF) + 1);
			const float size[4] = { width, height, 1 / width, 1 / height }, depth[4] = { 1 / slices, levels, slices, 0 };
			memcpy(output[0], range.kind == LATTE_CONSTANT_TEXTURE_SIZE ? size : depth, sizeof size);
			break;
		}
		case LATTE_CONSTANT_BIT_FIELDS:
			for (uint32_t i = 0; i < range.count * 4u && range.index * 4u + i < program.facts.bit_fields.size(); i++) {
				const LatteBitField &field = program.facts.bit_fields[range.index * 4u + i];
				uint32_t bits = 0;
				if (field.kind == LATTE_CONSTANT_REGISTER) {
					bits = registers[(pixel ? ALU_CONSTANTS_PS : ALU_CONSTANTS_VS) + field.index * 4 + field.channel];
				} else {
					const uint32_t *const words = &registers[blocks + field.bank * WORDS_PER_RESOURCE];
					if (words[0] && field.index < (words[1] + 1) / 16)
						bits = __builtin_bswap32(ld32(words[0] + field.index * 16 + field.channel * 4));
				}
				output[i / 4][i % 4] = field.value(bits);
			}
			break;
		case LATTE_CONSTANT_ALPHA_REFERENCE:
			memcpy(&output[0][0], &registers[SX_ALPHA_REF], 4);
			break;
		case LATTE_CONSTANT_DEPTH_RANGE:
			output[0][0] = registers[PA_CL_CLIP_CNTL] & CLIP_Z_FROM_0 ? 1.0f : 0.5f;
			output[0][1] = 1.0f - output[0][0];
			break;
		}
	}
	for (const ShaderProgram::Literal &literal : program.literals)
		memcpy(values[literal.place], literal.value, sizeof literal.value);
	for (uint32_t unit = 0; unit < LATTE_TEXTURE_UNITS; unit++)
		if (program.comparisons[unit] != NO_SLOT) {
			// The weights of the reference being below, equal to and above the depth.
			const uint32_t compare = registers[SAMPLERS + (unit + (pixel ? 0 : VERTEX_SAMPLER)) * WORDS_PER_SAMPLER] >> 26 & 7;
			for (uint32_t i = 0; i < 3; i++)
				values[program.comparisons[unit]][i] = (float)(compare >> i & 1);
		}
}

using Quad = __vector unsigned char;

// In the shader's order, without a gap. What two ranges give, or one past the end, is left to read_constants.
void make_constant_steps(ShaderProgram &program)
{
	using Step = ShaderProgram::ConstantStep;
	std::vector<Step> copied;
	const std::vector<LatteConstantRange> &ranges = program.facts.constants;
	for (uint32_t i = 0; i < ranges.size(); i++)
		if (is_copied(ranges[i]))
			copied.push_back({ (uint16_t)(program.constants + ranges[i].slot), ranges[i].count, (uint16_t)i });
	std::sort(copied.begin(), copied.end(), [](const Step &a, const Step &b) { return a.first < b.first; });
	// What is worked out must not fall into them.
	const auto apart = [&](const Step &step) {
		const auto in = [&](uint32_t place, uint32_t count) { return place < step.first + step.count && place + count > step.first; };
		for (const LatteConstantRange &range : ranges)
			if (!is_copied(range) && in(program.constants + range.slot, range.count))
				return false;
		for (const ShaderProgram::Literal &literal : program.literals)
			if (in(literal.place, 1))
				return false;
		for (const uint8_t place : program.comparisons)
			if (place != NO_SLOT && in(place, 1))
				return false;
		return true;
	};
	std::vector<Step> steps;
	uint32_t at = 0;
	for (const Step &step : copied) {
		if (step.first < at || step.first + step.count > program.constants_end || !apart(step)) {
			steps.clear();
			at = 0;
			break;
		}
		if (step.first > at)
			steps.push_back({ (uint16_t)at, (uint16_t)(step.first - at), ShaderProgram::NO_RANGE });
		steps.push_back(step);
		at = step.first + step.count;
	}
	if (at < program.constants_end)
		steps.push_back({ (uint16_t)at, (uint16_t)(program.constants_end - at), ShaderProgram::NO_RANGE });
	program.constant_steps = std::move(steps);
}

// constant_value of 4 at a time, with integers: one by one, each value went through memory from register to register, which
// stops the console's CPU, and most of the map's constants are of shaders that work on integers.
Quad constant_values(Quad bits)
{
	using Words = __vector unsigned int;
	const Words exponent = { 0x7F800000, 0x7F800000, 0x7F800000, 0x7F800000 };
	const Words words = (Words)bits, zero = vec_splat_u32(0);
	const Words high = vec_and(words, exponent);
	const Words extreme = vec_or((Words)vec_cmpeq(high, zero), (Words)vec_cmpeq(high, exponent));
	const Words whole = (Words)vec_cmpeq(vec_andc(vec_andc(words, exponent), vec_sl(vec_splat_u32(-1), vec_splat_u32(-1))), zero);
	return (Quad)vec_sel(words, (Words)vec_ctf((__vector signed int)words, 0), vec_andc(extreme, whole));
}

// From memory 4-byte aligned: a constant from the two quadwords it spans. swapped: each word's bytes turned round.
Quad *copy_quads(Quad *to, const void *from, uint32_t count, bool swapped, bool integers = false)
{
	const uint8_t *const bytes = (const uint8_t *)from;
	Quad order = vec_lvsl(0, bytes);
	if (swapped)
		order = vec_xor(order, vec_splat_u8(3));
	if (integers) {
		for (uint32_t i = 0; i < count; i++)
			*to++ = constant_values(vec_perm(vec_ld(i * 16, bytes), vec_ld(i * 16 + 15, bytes), order));
		return to;
	}
	for (uint32_t i = 0; i < count; i++)
		*to++ = vec_perm(vec_ld(i * 16, bytes), vec_ld(i * 16 + 15, bytes), order);
	return to;
}

enum : uint32_t {
	// The GPU takes constants in groups of 4.
	GROUP = 4,
	GROUPS = CONSTANTS / GROUP,
};
static_assert(GROUPS <= 64);

// Where in the game's memory each group that the GPU has was copied from, by stage; 0 for from elsewhere. Draws one after
// another mostly share the camera's, the lights' and the model's blocks, and the game can't change a block that the GPU may
// still read without saying so.
struct Held {
	uint32_t from[GROUPS];
};
Held g_held[2];
uint64_t g_held_frame;

const uint32_t *block_words(const uint32_t *registers, const ShaderProgram &program, const LatteConstantRange &range)
{
	return &registers[(program.pixel ? UNIFORM_BLOCKS_PS : UNIFORM_BLOCKS_VS) + range.bank * WORDS_PER_RESOURCE];
}

// The constants first to last - 1, of the steps from `step` on.
Quad *copy_constants(Quad *to, const uint32_t *registers, const ShaderProgram &program, const float (*worked_out)[4],
	const ShaderProgram::ConstantStep *step, uint32_t first, uint32_t last)
{
	const Quad zero = vec_splat_u8(0);
	const ShaderProgram::ConstantStep *const end = program.constant_steps.data() + program.constant_steps.size();
	for (; first < last && step != end; step++) {
		const uint32_t skipped = first - step->first;
		if (first >= (uint32_t)step->first + step->count)
			continue;
		const uint32_t count = std::min<uint32_t>(step->count - skipped, last - first);
		first += count;
		if (step->range == ShaderProgram::NO_RANGE) {
			to = copy_quads(to, worked_out[step->first + skipped], count, false);
			continue;
		}
		const LatteConstantRange &range = program.facts.constants[step->range];
		const uint32_t index = range.index + skipped;
		if (range.kind == LATTE_CONSTANT_REGISTER) {
			to = copy_quads(to, &registers[(program.pixel ? ALU_CONSTANTS_PS : ALU_CONSTANTS_VS) + index * 4], count, false,
				program.facts.integers);
			continue;
		}
		const uint32_t *const words = block_words(registers, program, range);
		const uint32_t vectors = words[0] ? (words[1] + 1) / 16 : 0;
		const uint32_t there = index < vectors ? std::min<uint32_t>(count, vectors - index) : 0;
		// Uniform blocks are little-endian: the game swaps them for the Wii U's GPU.
		if (there)
			to = copy_quads(to, mem::ptr(words[0] + index * 16), there, true, program.facts.integers);
		for (uint32_t i = there; i < count; i++)
			*to++ = zero;
	}
	for (; first < last; first++)
		*to++ = zero;
	return to;
}

// Which groups the GPU doesn't have yet, a bit for each, taking them as given.
uint64_t groups_wanted(const uint32_t *registers, const ShaderProgram &program)
{
	uint32_t *const held = g_held[program.pixel].from;
	const uint32_t groups = (program.constants_end + GROUP - 1) / GROUP;
	uint64_t wanted = 0;
	uint32_t group = 0;
	for (const ShaderProgram::ConstantStep &step : program.constant_steps) {
		const uint32_t end = step.first + step.count;
		uint32_t from = 0, there = 0;
		if (step.range != ShaderProgram::NO_RANGE) {
			const LatteConstantRange &range = program.facts.constants[step.range];
			if (range.kind == LATTE_CONSTANT_BLOCK) {
				const uint32_t *const words = block_words(registers, program, range);
				const uint32_t vectors = words[0] ? (words[1] + 1) / 16 : 0;
				there = range.index < vectors ? std::min<uint32_t>(step.count, vectors - range.index) : 0;
				// The same block is other values to a shader that works on integers.
				from = (words[0] + range.index * 16) | program.facts.integers;
			}
		}
		// Those that are whole in the block; one of two steps comes from elsewhere.
		for (; group * GROUP < end; group++) {
			const uint32_t first = group * GROUP;
			const bool whole = first >= step.first && first + GROUP <= step.first + there;
			const uint32_t source = whole ? from + (first - step.first) * 16 : 0;
			wanted |= (uint64_t)(!source || held[group] != source) << group;
			held[group] = source;
		}
	}
	for (; group < groups; group++) {
		wanted |= 1ull << group;
		held[group] = 0;
	}
	return wanted;
}

// Into the GPU's commands in one go: through an array of our own and xsdk's, each constant was written and read back
// twice, and what is read back soon after it's written stops the console's CPU.
void put_constants(const uint32_t *registers, const ShaderProgram &program, const float (*worked_out)[4])
{
	enum : uint32_t { FIRST_VERTEX = 0x4000, FIRST_PIXEL = 0x4400, NOTHING = 0x80000000 };
	for (uint64_t wanted = groups_wanted(registers, program); wanted;) {
		const uint32_t group = (uint32_t)std::countr_zero(wanted), groups = (uint32_t)std::countr_one(wanted >> group);
		wanted = group + groups < 64 ? wanted & ~0ull << (group + groups) : 0;
		const uint32_t first = group * GROUP, count = groups * GROUP;
		volatile uint32_t *packet = xsdk_gpu_reserve(count * 4 + 4);
		// The header goes just before a multiple of 16 bytes, what is left over after the constants.
		const uint32_t before = (3 - ((uint32_t)(uintptr_t)packet >> 2)) & 3;
		for (uint32_t i = 0; i < before; i++)
			*packet++ = NOTHING;
		*packet++ = (count * 4 - 1) << 16 | ((program.pixel ? FIRST_PIXEL : FIRST_VERTEX) + first * 4);
		packet = (volatile uint32_t *)copy_constants((Quad *)packet, registers, program, worked_out, program.constant_steps.data(),
			first, first + count);
		for (uint32_t i = before; i < 3; i++)
			*packet++ = NOTHING;
		g_debug_counts.constants += count;
	}
}

void set_constants(const uint32_t *registers, ShaderProgram &program)
{
	static float values[CONSTANTS][4] __attribute__((aligned(16)));
	if (!program.constants_end)
		return;
	const bool pixel = program.pixel;
	if (program.constant_steps.empty())
		make_constant_steps(program);
	if (g_held_frame != gpu_upload_frame()) {
		g_held_frame = gpu_upload_frame();
		latte_constants_lost();
	}
	if (!g_trace) {
		for (const ShaderProgram::ConstantStep &step : program.constant_steps)
			if (step.range == ShaderProgram::NO_RANGE)
				memset(values[step.first], 0, step.count * sizeof values[0]);
		read_constants(registers, program, values, program.constant_steps.size() == 1 && program.constant_steps[0].range == ShaderProgram::NO_RANGE);
		put_constants(registers, program, values);
	} else {
		read_constants(registers, program, values);
		latte_constants_lost();
	}
	if (g_trace)
		for (uint32_t i = 0; i < program.constants_end; i++)
			if (values[i][0] || values[i][1] || values[i][2] || values[i][3])
				LOG("[trace]   %cc%u %g %g %g %g", pixel ? 'p' : 'v', (unsigned)i, values[i][0], values[i][1], values[i][2],
					values[i][3]);
	if (g_trace)
		(pixel ? xsdk_gpu_set_pixel_constants : xsdk_gpu_set_vertex_constants)(0, values[0], program.constants_end);
	for (const uint32_t loop : program.loops) {
		const uint32_t value = xsdk_gpu_loop_constant(255, 0, 1);
		xsdk_gpu_set_loop_constants((pixel ? STAGE_LOOPS : 0) + loop % STAGE_LOOPS, &value, 1);
	}
}

struct BoundTexture {
	uint32_t slot;
	XsdkTexture texture;
	XsdkSamplerState sampler;
};

XsdkSamplerState make_sampler_state(const uint32_t *words, bool points)
{
	const auto field = [&](uint32_t word, uint32_t first, uint32_t bits) { return words[word] >> first & ((1u << bits) - 1); };
	const auto linear = [&](uint32_t filter) { return !points && (filter & 1) ? XSDK_FILTER_LINEAR : XSDK_FILTER_POINT; };
	XsdkSampler sampler = {};
	sampler.address_u = field(0, 0, 3);
	sampler.address_v = field(0, 3, 3);
	sampler.address_w = field(0, 6, 3);
	sampler.mag_filter = linear(field(0, 9, 3));
	sampler.min_filter = linear(field(0, 12, 3));
	const uint32_t mips = field(0, 17, 2);
	sampler.mip_filter = mips == 2 ? XSDK_FILTER_LINEAR : XSDK_FILTER_POINT;
	sampler.max_anisotropy = !points && field(0, 12, 3) >= 4 ? 1u << std::min<uint32_t>(field(0, 19, 3), 4) : 0;
	sampler.border = field(0, 22, 2) == 2 ? XSDK_BORDER_WHITE : XSDK_BORDER_BLACK;
	// Levels in 64ths; the bias signed.
	sampler.min_level = std::min<uint32_t>(field(1, 0, 10) / 64, 15);
	const uint32_t last = (field(1, 10, 10) + 63) / 64;
	sampler.level_count = mips == 0 ? sampler.min_level + 1 : std::min<uint32_t>(last + 1, 16);
	sampler.lod_bias = std::clamp((float)((int32_t)words[1] >> 20) / 64.0f, -16.0f, 15.9f);
	XsdkSamplerState state;
	xsdk_texture_sampler_state(&state, &sampler);
	return state;
}

const XsdkSamplerState &sampler_state(const uint32_t *words, bool points)
{
	struct Known {
		uint32_t words[2], points;
		XsdkSamplerState state;
	};
	static Known all[64];
	static bool used[64];
	const uint32_t place = ((words[0] ^ words[1] * 31 ^ points) * 2654435761u) >> 26;
	Known &known = all[place];
	if (!used[place] || known.words[0] != words[0] || known.words[1] != words[1] || known.points != points) {
		known = { { words[0], words[1] }, points, make_sampler_state(words, points) };
		used[place] = true;
	}
	return known.state;
}

// Pixel shaders of passes over the whole screen, by their code.
enum : uint64_t {
	// Copies the picture so far, for what is drawn next to look through.
	SCREEN_COPY = 0xC24D1A87E5ACCD7B,
	// The far background's blur: the picture made smaller, and drawn back by depth.
	BLUR_SHRINK = 0x0E81FA5CFC07C210,
	BLUR_DRAW = 0x603DA3DB80F72561,
	// Smoothed edges: the picture's brightness, and the picture made with it.
	EDGES_LUMA = 0x5630594AA5C427CF,
	EDGES_DRAW = 0x276838AC9B5D11BC,
	// Empties places in the shadows' buffer. It has a texture no one sets: whatever the last draw had, the scene's depth
	// as a rule, which would leave eDRAM for it.
	SHADOW_EMPTY = 0x83FD7BB24D0EBF7D,
};

void find_textures(const uint32_t *registers, const ShaderProgram &program, std::vector<BoundTexture> &bound)
{
	const uint32_t textures = program.pixel ? TEXTURE_WORDS_PS : TEXTURE_WORDS_VS;
	if (program.code_hash == SHADOW_EMPTY)
		return;
	for (uint32_t unit = 0; unit < LATTE_TEXTURE_UNITS; unit++) {
		if (program.slots[unit] == NO_SLOT)
			continue;
		const uint32_t *const words = &registers[textures + unit * WORDS_PER_RESOURCE];
		static const uint8_t dimensions[8] = { LATTE_TEXTURE_2D, LATTE_TEXTURE_2D, LATTE_TEXTURE_3D, LATTE_TEXTURE_CUBE,
			LATTE_TEXTURE_ARRAY, LATTE_TEXTURE_ARRAY, LATTE_TEXTURE_2D, LATTE_TEXTURE_2D };
		const bool points = (program.facts.gathered_textures | program.facts.shadow_textures) >> unit & 1;
		const uint32_t sampler = unit + (program.pixel ? 0 : VERTEX_SAMPLER);
		bound.push_back({ program.slots[unit] + (program.pixel ? 0u : (uint32_t)VERTEX_TEXTURE_SLOT),
			texture_cache_get(words, dimensions[words[0] & 7]),
			sampler_state(&registers[SAMPLERS + sampler * WORDS_PER_SAMPLER], points) });
	}
}

enum : uint32_t {
	// Pictures of up to this many pixels a side are kept while what they are made from is the same.
	KEPT_SIDE = 64,
	LIGHT_FRAMES = 4,
	LIGHT_DRAWS_MOST = 32,
	// CB_COLOR_CONTROL's blend enables.
	BLENDS = 0xFF00,
	GAMEPAD_WIDTH = 854,
	GAMEPAD_HEIGHT = 480,
	CB_COLOR0_BASE = 0xA010,
	CB_COLOR0_TILE = 0xA030,
	CB_COLOR0_FRAG = 0xA038,
};

uint64_t mix(uint64_t hash, uint64_t value)
{
	hash = (hash ^ value) * 0x9E3779B97F4A7C15ull;
	return hash ^ hash >> 32;
}

// The game draws some 40 light maps of 48x48 every frame, each with one triangle over all of it: all that such a
// picture is made from, or 0 for a draw that isn't one or that reads another picture. kind: that without the constants.
uint64_t recipe_kind(const uint32_t *registers, const ShaderProgram &pixel, const ShaderProgram &vertex,
	const std::vector<BoundTexture> &textures, uint32_t vertices)
{
	const uint32_t width = registers[CB_COLOR0_TILE] & 0xFFFF, height = registers[CB_COLOR0_FRAG];
	if (vertices != 3 || !width || width > KEPT_SIDE || height > KEPT_SIDE || !(pixel.facts.color_outputs & 1) ||
		registers[CB_TARGET_MASK] != 0xF || (registers[DB_DEPTH_CONTROL] & 3) || (registers[CB_COLOR_CONTROL] & BLENDS))
		return 0;
	uint64_t hash = mix(pixel.code_hash, vertex.code_hash);
	for (const BoundTexture &bound : textures)
		hash = mix(hash, (uint64_t)bound.texture.address << 32 | bound.slot);
	return hash | 1;
}

// The same from the registers alone, before the textures are looked up. Also 0 if one of them is a picture that was drawn,
// as looking it up is what says it was read.
uint64_t recipe_quick(const uint32_t *registers, const ShaderProgram &pixel, const ShaderProgram &vertex, uint32_t vertices)
{
	const uint32_t width = registers[CB_COLOR0_TILE] & 0xFFFF, height = registers[CB_COLOR0_FRAG];
	if (vertices != 3 || !width || width > KEPT_SIDE || height > KEPT_SIDE)
		return 0;
	uint64_t hash = mix(mix(pixel.code_hash, vertex.code_hash), (uint64_t)registers[CB_TARGET_MASK] << 32 | registers[CB_COLOR_CONTROL]);
	hash = mix(hash, registers[DB_DEPTH_CONTROL]);
	for (const ShaderProgram *program : { &pixel, &vertex })
		for (uint32_t unit = 0; unit < LATTE_TEXTURE_UNITS; unit++) {
			if (program->slots[unit] == NO_SLOT)
				continue;
			const uint32_t *const words = &registers[(program->pixel ? TEXTURE_WORDS_PS : TEXTURE_WORDS_VS) + unit * WORDS_PER_RESOURCE];
			if (targets_find(words[2] << 8))
				return 0;
			for (uint32_t i = 0; i < WORDS_PER_RESOURCE; i++)
				hash = mix(hash, words[i]);
		}
	return hash | 1;
}

// The whole of it: the kind, and the constants' values.
uint64_t recipe(const uint32_t *registers, const ShaderProgram &pixel, const ShaderProgram &vertex, uint64_t kind)
{
	uint64_t hash = kind;
	static float values[CONSTANTS][4];
	for (const ShaderProgram *program : { &pixel, &vertex }) {
		read_constants(registers, *program, values);
		for (uint32_t i = 0; i < program->constants_end; i++) {
			uint64_t halves[2];
			memcpy(halves, values[i], sizeof halves);
			hash = mix(mix(hash, halves[0]), halves[1]);
		}
	}
	return hash | 1;
}

// They are over the view's directions, so a turning camera changes all of them in every frame, a pass each. The world map
// makes each twice, for the television's view and the GamePad's, which isn't drawn here: one that nothing read in the last
// frame isn't made. The light on a model may be a few frames late, so each is made again in one frame of LIGHT_FRAMES, a
// part of them in each, unless both of a frame's are read.
bool light_can_wait(RenderSurface &light, uint64_t kind)
{
	const uint64_t frame = gpu_upload_frame();
	if (light.recipe_frame == frame) {
		light.recipe_draw = std::min<uint32_t>(light.recipe_draw + 1, LIGHT_DRAWS_MOST - 1);
	} else {
		light.recipe_read_before = light.recipe_frame + 1 == frame ? light.recipe_reads : ~0u;
		light.recipe_reads = light.recipe_draw = 0;
		light.recipe_frame = frame;
	}
	if (!light.recipe || light.recipe_kind != kind)
		return false;
	const uint32_t read = light.recipe_read_before;
	const bool one = !(read & (read - 1));
	return !(read >> light.recipe_draw & 1) || (one && (frame + (mix(light.address, 1) >> 32)) % LIGHT_FRAMES);
}

// Where this frame's blurred background was to be, and the frame.
uint32_t g_blur;
uint64_t g_blur_frame;

// Passes the console does without, each of which took the picture out of eDRAM and back. True for a draw that is done.
bool screen_pass(const uint32_t *registers, uint64_t shader)
{
	switch (shader) {
	case BLUR_SHRINK:
		// Made in steps, each half of the one before: the first is what the others and the drawing start from.
		if (g_blur_frame != gpu_upload_frame()) {
			g_blur_frame = gpu_upload_frame();
			g_blur = registers[CB_COLOR0_BASE];
			// With lava, the relief that lights shine on is kept there later in the frame. What the frame before left of
			// it was taken for the blur, and the sky came out in one colour.
			if (RenderSurface *const old = targets_find(g_blur))
				targets_forget(old);
		}
		return true;
	case BLUR_DRAW:
	case EDGES_LUMA:
		return true;
	case SCREEN_COPY:
	case EDGES_DRAW:
		break;
	default:
		return false;
	}
	RenderSurface *const from = targets_find(registers[TEXTURE_WORDS_PS + 2] << 8);
	RenderSurface *const to = targets_color(registers, 0);
	if (!from || !to || from == to || from->width != to->width || from->height != to->height || from->depth)
		return false;
	if (!(shader == EDGES_DRAW ? targets_rename(from, to) : targets_hand_over(from, to)))
		targets_copy(from, to);
	return true;
}

// The desert draws its blurred background with the air's shimmer, by a shader of its own, and others may: over the whole
// screen, from the blurred picture, which isn't there: it would come out black. Without it the background stays sharp.
bool draws_blur(const uint32_t *registers, const ShaderProgram &pixel, uint32_t vertices)
{
	if (vertices != 3 || !g_blur || g_blur_frame != gpu_upload_frame())
		return false;
	for (uint32_t unit = 0; unit < LATTE_TEXTURE_UNITS; unit++) {
		if (pixel.slots[unit] == NO_SLOT || registers[TEXTURE_WORDS_PS + unit * WORDS_PER_RESOURCE + 2] << 8 != g_blur)
			continue;
		// The same memory is another buffer later in the frame.
		const RenderSurface *const surface = targets_find(g_blur);
		return !surface || !(surface->stored || surface->dirty || surface->cleared);
	}
	return false;
}

// One triangle over the whole of the colour buffers, which keeps nothing of what was there.
bool covers(const uint32_t *registers, uint32_t count, const RenderSurface &surface)
{
	if (count != 3 || (registers[DB_DEPTH_CONTROL] & 3) || (registers[CB_COLOR_CONTROL] & BLENDS) ||
		(registers[SX_ALPHA_TEST_CONTROL] & ALPHA_TEST_ON))
		return false;
	LatteViewport view;
	latte_viewport(registers, &view);
	const uint32_t top_left = registers[PA_SC_GENERIC_SCISSOR_TL], bottom_right = registers[PA_SC_GENERIC_SCISSOR_BR];
	return view.x <= 0 && view.y <= 0 && view.x + view.width >= (float)surface.width &&
		view.y + view.height >= (float)surface.height && !(top_left & SCISSOR_MASK) && !(top_left >> 16 & SCISSOR_MASK) &&
		(bottom_right & SCISSOR_MASK) >= surface.width && (bottom_right >> 16 & SCISSOR_MASK) >= surface.height;
}

bool begin_targets(const uint32_t *registers, const ShaderProgram &pixel, uint32_t count, uint32_t &mask)
{
	RenderSurface *colors[XSDK_COLOR_TARGETS] = {};
	mask = 0;
	for (uint32_t i = 0; i < XSDK_COLOR_TARGETS; i++)
		if ((registers[CB_TARGET_MASK] >> i * 4 & 0xF) && (pixel.facts.color_outputs >> i & 1)) {
			colors[i] = targets_color(registers, i);
			if (colors[i])
				mask |= (registers[CB_TARGET_MASK] >> i * 4 & 0xF) << i * 4;
		}
	const uint32_t control = registers[DB_DEPTH_CONTROL];
	// Stencil test or depth test.
	const bool uses_depth = control & 3;
	RenderSurface *depth = targets_depth(registers);
	const RenderSurface *first = nullptr;
	for (RenderSurface *color : colors)
		first = first ? first : color;
	// One that isn't tested stays with its colour, so the draws after that test it don't set the targets again.
	if (depth && !uses_depth && (!first || first->width != depth->width || first->height != depth->height))
		depth = nullptr;
	// Channels left as they are, but for an alpha the format has no use for, need the old picture.
	const uint32_t written = registers[CB_TARGET_MASK] & 0xF;
	const bool whole = colors[0] && first == colors[0] && !colors[1] && written == 0xF && covers(registers, count, *colors[0]);
	if (!targets_begin(colors, depth, whole))
		return false;
	if (uses_depth)
		targets_use_depth();
	if (depth && targets_slot(depth) >= 0 && ((control & 6) == 6 || (control & 1)))
		depth->dirty = true;
	return true;
}

// Raw registers where they say more than what is made of them.
void trace_draw(const uint32_t *registers, uint32_t primitive, uint32_t count, uint32_t mask,
	const LatteViewport &viewport, uint32_t left, uint32_t top, uint32_t right, uint32_t bottom)
{
	const RenderSurface *const color = targets_color(registers, 0), *const depth = targets_depth(registers);
	LOG("[trace] draw %u x%u to %08X depth %08X mask %X, view %.0f,%.0f %.0fx%.0f z %.2f..%.2f, scissor %u,%u-%u,%u", primitive,
		count, color ? color->address : 0, depth ? depth->address : 0, mask, viewport.x, viewport.y, viewport.width,
		viewport.height, viewport.min_depth, viewport.max_depth, left, top, right, bottom);
	LOG("[trace]   mode %08X, offset %08X %08X", registers[0xA205], registers[0xA380], registers[0xA381]);
	LOG("[trace]   ps %08X vs %08X, depth %08X blend %08X color %08X, textures %08X %08X %08X", registers[SQ_PGM_START_PS] << 8,
		registers[SQ_PGM_START_VS] << 8, registers[DB_DEPTH_CONTROL], registers[CB_BLEND0_CONTROL], registers[CB_COLOR_CONTROL],
		registers[TEXTURE_WORDS_PS + 2] << 8, registers[TEXTURE_WORDS_PS + 2 + WORDS_PER_RESOURCE] << 8,
		registers[TEXTURE_WORDS_PS + 2 + 2 * WORDS_PER_RESOURCE] << 8);
}

// The draw's states, which most often are the last one's. passes: its depth test lets all through and writes nothing.
void set_states(D3D9Device *device, const uint32_t *registers, uint32_t mask, bool passes)
{
	static uint32_t last[LATTE_STATE_KEY_WORDS + 1], given;
	uint32_t key[LATTE_STATE_KEY_WORDS + 1];
	latte_state_key(registers, key);
	key[LATTE_STATE_KEY_WORDS] = mask | (uint32_t)targets_have_depth() << 30 | (uint32_t)passes << 31;
	uint32_t differs = given != device->states_given;
	for (uint32_t i = 0; i < LATTE_STATE_KEY_WORDS + 1; i++) {
		differs |= key[i] ^ last[i];
		last[i] = key[i];
	}
	if (!differs)
		return;
	D3D9RenderStates states;
	latte_to_d3d9_states(registers, &states);
	for (uint32_t i = 0; i < XSDK_COLOR_TARGETS; i++)
		states.values[d3d9_color_write_state(i)] = mask >> i * 4 & 0xF;
	if (!targets_have_depth())
		states.values[D3D9_RS_ZENABLE] = states.values[D3D9_RS_ZWRITEENABLE] = states.values[D3D9_RS_STENCILENABLE] = 0;
	if (passes) {
		states.values[D3D9_RS_ZENABLE] = 1;
		states.values[D3D9_RS_ZWRITEENABLE] = 0;
		states.values[D3D9_RS_ZFUNC] = D3D9_CMP_LESSEQUAL;
	}
	d3d9_set_render_states(device, &states);
	given = device->states_given;
}

// 16 or 32-bit indices from the first vertex copied; returns their address.
uint32_t write_indices(const Indices &indices, bool wide, const GpuUpload &memory)
{
	const uint32_t count = (uint32_t)indices.values.size(), bytes = count * (wide ? 4 : 2);
	const uint32_t *const values = indices.values.data();
	if (wide) {
		for (uint32_t i = 0; i < count; i++)
			memory.words[i] = values[i] - indices.first;
	} else {
		for (uint32_t i = 0; i < count; i += 2)
			memory.words[i / 2] = (values[i] - indices.first) << 16 | (i + 1 < count ? values[i + 1] - indices.first : 0);
	}
	xsdk_gpu_invalidate(memory.address, bytes + 2);
	return memory.address;
}

}

void latte_constants_lost()
{
	memset(g_held, 0, sizeof g_held);
}

void latte_constants_changed(uint32_t address, uint32_t bytes)
{
	for (Held &held : g_held)
		for (uint32_t &from : held.from)
			if (from < (uint64_t)address + bytes && address < from + GROUP * 16)
				from = 0;
}

void latte_draw(D3D9Device *device, const uint32_t *registers, uint32_t primitive, uint32_t count, uint32_t index_type,
	uint32_t index_address, uint32_t base_vertex, uint32_t instances)
{
	if (!count || !instances || (registers[PA_CL_CLIP_CNTL] & RASTER_OFF))
		return;
	// Only the television's picture is shown.
	if ((registers[CB_COLOR0_TILE] & 0xFFFF) == GAMEPAD_WIDTH && registers[CB_COLOR0_FRAG] == GAMEPAD_HEIGHT)
		return;
	debug_stage(STAGE_COMMANDS);
	struct Rest {
		~Rest() { debug_stage(STAGE_DRAW); }
	} rest;
	if (latte_culls_all(registers))
		return;

	static std::vector<VertexAttribute> attributes;
	if (!vertex_attributes(registers, attributes)) {
		g_totals.no_shader++;
		return;
	}
	debug_stage(STAGE_ATTRIBUTES);
	uint32_t semantics[8] = {};
	for (const VertexAttribute &attribute : attributes)
		semantics[attribute.semantic / 32] |= 1u << attribute.semantic % 32;
	ShaderProgram *const pixel = shader_cache_pixel(registers);
	ShaderProgram *const vertex =
		pixel && pixel->usable ? shader_cache_vertex(registers, semantics, pixel->facts.interpolators) : nullptr;
	if (!vertex || !vertex->usable) {
		g_totals.no_shader++;
		return;
	}

	debug_stage(STAGE_SHADERS);
	if (screen_pass(registers, pixel->code_hash))
		return;

	if (draws_blur(registers, *pixel, count))
		return;
	const uint64_t quick = recipe_quick(registers, *pixel, *vertex, count);
	RenderSurface *const light = quick ? targets_color(registers, 0) : nullptr;
	const bool known_light = light && light->recipe && light->recipe_quick == quick;
	const bool light_waits = known_light && light_can_wait(*light, light->recipe_kind);
	if (light_waits && (light->stored || light->dirty) && targets_slot(light) < 0) {
		light->cleared = false;
		g_debug_counts.kept++;
		return;
	}
	prefetch_constants(registers, *vertex);
	prefetch_constants(registers, *pixel);

	debug_stage(STAGE_LIGHTS);
	static Indices indices;
	if (!find_indices(registers, primitive, count, index_type, index_address, indices)) {
		g_totals.odd_primitive += !streamed_took_later();
		return;
	}
	if (!indices.count)
		return;
	if (indices.count > VERTICES_MOST) {
		g_totals.no_room++;
		return;
	}

	debug_stage(STAGE_INDICES);
	static std::vector<BoundTexture> textures;
	textures.clear();
	// These may leave eDRAM, so the targets come after.
	find_textures(registers, *pixel, textures);
	find_textures(registers, *vertex, textures);
	// What isn't here yet isn't drawn, rather than drawn wrong or the picture stopped for it.
	if (texture_cache_took_later()) {
		streamed_took_later();
		return;
	}
	debug_stage(STAGE_TEXTURES);
	const uint64_t kind = recipe_kind(registers, *pixel, *vertex, textures, count);
	RenderSurface *const kept = kind ? targets_color(registers, 0) : nullptr;
	// Asked once a draw, as it counts them.
	const bool waits = kept && (known_light && light == kept ? light_waits && kept->recipe_kind == kind : light_can_wait(*kept, kind));
	const bool there = kept && (kept->stored || kept->dirty) && targets_slot(kept) < 0;
	const uint64_t made_from = kept && !(waits && there) ? recipe(registers, *pixel, *vertex, kind) : 0;
	if (there && (waits || kept->recipe == made_from)) {
		kept->cleared = false;
		g_debug_counts.kept++;
		return;
	}
	uint32_t mask;
	if (!begin_targets(registers, *pixel, count, mask)) {
		g_totals.no_target++;
		return;
	}

	debug_stage(STAGE_TARGETS);
	LatteViewport viewport;
	latte_viewport(registers, &viewport);
	// X360 Mobile goes on to another pass where depth starts or stops being tested, and that one may take the picture before
	// the last draws are in it: buttons and texts went missing for a frame. So what isn't tested gets a test that it passes.
	const bool passes = !guest_memory_is_on_demand() && targets_have_depth() && !(registers[DB_DEPTH_CONTROL] & 3);
	if (passes)
		viewport.min_depth = viewport.max_depth = 0;
	set_states(device, registers, mask, passes);
	const uint32_t wide_as = targets_width(), high_as = targets_height();
	const uint32_t drawn_width = targets_drawn_width(), drawn_height = targets_drawn_height();
	const float across = (float)drawn_width / (float)wide_as, down = (float)drawn_height / (float)high_as;
	d3d9_set_viewport(device, viewport.x * across, viewport.y * down, viewport.width * across, viewport.height * down,
		viewport.min_depth, viewport.max_depth);
	const uint32_t top_left = registers[PA_SC_GENERIC_SCISSOR_TL], bottom_right = registers[PA_SC_GENERIC_SCISSOR_BR];
	const uint32_t left = (top_left & SCISSOR_MASK) * drawn_width / wide_as;
	const uint32_t top = (top_left >> 16 & SCISSOR_MASK) * drawn_height / high_as;
	const uint32_t right = (std::min(bottom_right & SCISSOR_MASK, wide_as) * drawn_width + wide_as - 1) / wide_as;
	const uint32_t bottom = (std::min(bottom_right >> 16 & SCISSOR_MASK, high_as) * drawn_height + high_as - 1) / high_as;
	if (left >= right || top >= bottom)
		return;
	xsdk_gpu_set_scissor(left, top, right - left, bottom - top);
	float blend[4];
	memcpy(blend, &registers[CB_BLEND_RED], sizeof blend);
	xsdk_gpu_set_blend_constants(blend);

	if (g_trace)
	{
		trace_draw(registers, primitive, count, mask, viewport, left, top, right, bottom);
		LOG("[trace]   ps %016llX interpolators %X outputs %X, vs %016llX interpolators %X", (unsigned long long)pixel->code_hash,
			(unsigned)pixel->facts.interpolators, (unsigned)pixel->facts.color_outputs, (unsigned long long)vertex->code_hash,
			(unsigned)vertex->facts.interpolators);
		for (const BoundTexture &bound : textures)
			LOG("[trace]   texture slot %u: %ux%u, format %X at %08X", (unsigned)bound.slot, (unsigned)bound.texture.width,
				(unsigned)bound.texture.height, (unsigned)bound.texture.format, (unsigned)bound.texture.address);
	}
	const bool wide = indices.count > 65536;
	uint32_t index_buffer = indices.address;
	if (indices.total && !index_buffer) {
		const GpuUpload memory = gpu_upload_take(indices.total * (wide ? 4 : 2) + 2);
		if (!memory.words) {
			g_totals.no_room++;
			return;
		}
		index_buffer = write_indices(indices, wide, memory);
	}
	bool varies = false;
	for (const VertexAttribute &attribute : attributes)
		varies |= attribute.per_instance;
	const uint32_t drawn = varies ? instances : 1;
	const VertexStreams *made = nullptr;
	if (!vertex_streams_make(registers, attributes, vertex->facts.inputs, { indices.first + base_vertex, indices.count }, drawn,
			made)) {
		g_totals.no_room += !streamed_took_later();
		return;
	}
	const VertexStreams &streams = *made;
	debug_stage(STAGE_VERTICES);
	if (g_trace) {
		LOG("[trace]   %u instances", (unsigned)drawn);
		for (const VertexAttribute &attribute : attributes)
			LOG("[trace]   attribute %u: buffer %u, format %X, offset %u, endian %u", attribute.semantic, attribute.buffer,
				(unsigned)attribute.format, (unsigned)attribute.offset, attribute.endian);
		for (uint32_t stream = 0; stream < streams.count; stream++) {
			const uint32_t *const words = (const uint32_t *)(PHYSICAL_VIEW + streams.streams[stream].address);
			LOG("[trace]   stream %u, %u bytes: %08X %08X %08X %08X %08X %08X %08X %08X", (unsigned)stream,
				(unsigned)streams.streams[stream].bytes, words[0], words[1], words[2], words[3], words[4], words[5], words[6],
				words[7]);
		}
	}
	const XsdkShader *const laid = shader_cache_laid_out(*vertex, streams.layout);
	if (!laid) {
		g_totals.no_shader++;
		return;
	}
	d3d9_set_shaders(device, laid, &pixel->shader, nullptr);
	d3d9_apply(device);
	debug_stage(STAGE_STATES);
	set_constants(registers, *vertex);
	set_constants(registers, *pixel);
	debug_stage(STAGE_CONSTANTS);
	g_debug_counts.instances += drawn;
	for (const BoundTexture &bound : textures)
		xsdk_gpu_set_texture(bound.slot, &bound.texture, &bound.sampler);
	for (uint32_t stream = 0; stream < streams.count; stream++)
		if (stream != streams.per_instance)
			xsdk_gpu_set_vertices(stream, streams.streams[stream].address, streams.streams[stream].bytes);
	for (uint32_t instance = 0; instance < drawn; instance++) {
		if (streams.per_instance != NO_STREAM)
			xsdk_gpu_set_vertices(streams.per_instance, streams.streams[streams.per_instance].address + instance * streams.step,
				streams.step);
		if (!index_buffer) {
			xsdk_gpu_draw(indices.xenos_primitive, count);
		} else {
			const uint32_t total = indices.total;
			for (uint32_t start = 0; start < total; start += INDICES_MOST)
				xsdk_gpu_draw_indexed(indices.xenos_primitive, index_buffer + start * (wide ? 4 : 2),
					std::min<uint32_t>(total - start, INDICES_MOST), wide);
		}
	}
	if (kept) {
		kept->recipe = made_from;
		kept->recipe_kind = kind;
		kept->recipe_quick = quick;
	}
	g_totals.drawn++;
	g_debug_counts.draws++;
	g_debug_counts.vertices += indices.count * drawn;
}

void latte_draw_trace(bool on)
{
	g_trace = on;
}

DrawTotals latte_draw_totals()
{
	const DrawTotals totals = g_totals;
	g_totals = {};
	return totals;
}
