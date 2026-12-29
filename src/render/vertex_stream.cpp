#include "vertex_stream.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <unordered_map>

#include "core/runtime.h"
#include "x360_prefetch.h"
#include "gpu_upload.h"
#include "guest_memory.h"
#include "streamed_data.h"
#include "xsdk/gpu.h"

namespace {

enum : uint32_t {
	SQ_PGM_START_FS = 0xA225,
	ATTRIBUTE_BUFFERS = 0xE8C0,
	WORDS_PER_RESOURCE = 7,
	// What the runtime's GX2InitFetchShaderEx starts a fetch shader with, then its count and 16 bytes an attribute.
	FETCH_MAGIC = 0x57574653,
	FETCH_HEADER_BYTES = 16,
	FETCH_ATTRIBUTE_BYTES = 16,
	ATTRIBUTES_MOST = 64,
	GUEST_BUFFERS = 16,
	ATTRIB_INTEGER = 0x100,
	ATTRIB_SIGNED = 0x200,
	ATTRIB_SCALED = 0x800,
	VGT_INSTANCE_STEP_RATE_0 = 0xA2A8,
	// The GPU's own fetch shaders, which the game's models come with: control instructions of 8 bytes, each naming a run
	// of fetches of 16, all little-endian.
	CONTROL_BYTES = 8,
	FETCH_BYTES = 16,
	CONTROL_FETCHES = 3,
	CONTROL_RETURN = 20,
	CONTROL_MOST = 8,
	FETCH_SEMANTIC = 1,
	FETCH_FIRST_BUFFER = 0xA0,
	ENDIAN_DEFAULT = 3,
	ENDIAN_NONE = 0,
	FLOAT4_BYTES = 16,
	SHORT4_BYTES = 8,
	STRIDE_MOST = 255 * 4,
};

// GX2's attribute formats, by number: the bits of each component from the first, whether they are floats, and the
// xsdk formats that fetch them, for floats or for unsigned and signed, normalised and whole numbers.
struct Format {
	uint8_t bits[4];
	bool floats;
	int8_t direct;
};

// Xenos counts a word's components from its low bits; the first of two is in the high ones.
constexpr uint8_t SHORTS_ORDER[4] = { XSDK_COMPONENT_Y, XSDK_COMPONENT_X, XSDK_COMPONENT_W, XSDK_COMPONENT_Z };

constexpr int8_t NONE = -1, BYTES = -2, SHORT2 = -3, SHORT4 = -4;
constexpr Format FORMATS[20] = {
	{ { 8 }, false, NONE },
	{ { 4, 4 }, false, NONE },
	{ { 16 }, false, NONE },
	{ { 16 }, true, NONE },
	{ { 8, 8 }, false, NONE },
	{ { 32 }, false, NONE },
	{ { 32 }, true, XSDK_VERTEX_FLOAT1 },
	{ { 16, 16 }, false, SHORT2 },
	{ { 16, 16 }, true, XSDK_VERTEX_HALF2 },
	{ { 10, 11, 11 }, true, NONE },
	{ { 8, 8, 8, 8 }, false, BYTES },
	{ { 10, 10, 10, 2 }, false, NONE },
	{ { 32, 32 }, false, NONE },
	{ { 32, 32 }, true, XSDK_VERTEX_FLOAT2 },
	{ { 16, 16, 16, 16 }, false, SHORT4 },
	{ { 16, 16, 16, 16 }, true, XSDK_VERTEX_HALF4 },
	{ { 32, 32, 32 }, false, NONE },
	{ { 32, 32, 32 }, true, XSDK_VERTEX_FLOAT3 },
	{ { 32, 32, 32, 32 }, false, NONE },
	{ { 32, 32, 32, 32 }, true, XSDK_VERTEX_FLOAT4 },
};

// GX2's number for a GPU format, or -1.
int attribute_format(uint32_t hardware)
{
	static const uint8_t numbers[20] = { 0x01, 0x02, 0x05, 0x06, 0x07, 0x0D, 0x0E, 0x0F, 0x10, 0x16, 0x1A, 0x19, 0x1D, 0x1E,
		0x1F, 0x20, 0x2F, 0x30, 0x22, 0x23 };
	const auto found = std::find(std::begin(numbers), std::end(numbers), hardware);
	return found == std::end(numbers) ? -1 : (int)(found - std::begin(numbers));
}

// The attributes of a fetch shader in the GPU's own code; false if it isn't one.
bool parse_microcode(
	const uint32_t *registers, uint32_t address, uint32_t bytes, std::vector<VertexAttribute> &attributes)
{
	const auto word = [&](uint32_t at) { return __builtin_bswap32(ld32(address + at)); };
	for (uint32_t control = 0; control < CONTROL_MOST && (control + 1) * CONTROL_BYTES <= bytes; control++) {
		const uint32_t start = word(control * CONTROL_BYTES) * 8, what = word(control * CONTROL_BYTES + 4);
		const uint32_t instruction = what >> 23 & 0x7F;
		if (instruction == CONTROL_RETURN)
			return true;
		if (instruction != CONTROL_FETCHES)
			return false;
		const uint32_t count = ((what >> 10 & 7) | (what >> 16 & 8)) + 1;
		if (start + count * FETCH_BYTES > bytes)
			return false;
		for (uint32_t i = 0; i < count; i++) {
			const uint32_t at = start + i * FETCH_BYTES;
			const uint32_t source = word(at), result = word(at + 4), place = word(at + 8);
			const int format = attribute_format(result >> 22 & 0x3F);
			const uint32_t buffer = (source >> 8 & 0xFF) - FETCH_FIRST_BUFFER;
			if ((source & 0x1F) != FETCH_SEMANTIC || format < 0)
				return false;
			VertexAttribute attribute = {};
			attribute.semantic = result & 0xFF;
			attribute.buffer = (uint8_t)buffer;
			attribute.per_instance = (source >> 5 & 3) == 1;
			attribute.endian = place >> 16 & 3;
			const uint32_t numbers = result >> 28 & 3;
			attribute.format = (uint32_t)format | (numbers == 1 ? ATTRIB_INTEGER : numbers == 2 ? ATTRIB_SCALED : 0) |
				(result >> 30 & 1 ? ATTRIB_SIGNED : 0);
			// Whose element the fetch takes: the vertex's, one of two rates', or each instance's.
			const uint32_t rate = source >> 24 & 3;
			attribute.divisor =
				rate == 1 || rate == 2 ? std::max<uint32_t>(registers[VGT_INSTANCE_STEP_RATE_0 + rate - 1], 1) : 1;
			attribute.offset = place & 0xFFFF;
			for (uint32_t k = 0; k < 4; k++)
				attribute.selects[k] = result >> (9 + 3 * k) & 7;
			if (buffer < GUEST_BUFFERS)
				attributes.push_back(attribute);
		}
	}
	return false;
}

float small_float(uint32_t bits, uint32_t mantissa_bits)
{
	const uint32_t exponent = bits >> mantissa_bits & 31, mantissa = bits & ((1u << mantissa_bits) - 1);
	const float fraction = (float)mantissa / (float)(1u << mantissa_bits);
	if (exponent == 0)
		return std::ldexp(fraction, -14);
	return exponent == 31 ? 65504.0f : std::ldexp(1 + fraction, (int)exponent - 15);
}

float component(uint32_t bits, uint32_t size, bool floats, uint32_t format)
{
	if (floats) {
		if (size == 32) {
			float value;
			memcpy(&value, &bits, 4);
			return value;
		}
		return size == 16 ? (bits >> 15 ? -1.0f : 1.0f) * small_float(bits & 0x7FFF, 10) : small_float(bits, size - 5);
	}
	const bool whole = format & (ATTRIB_INTEGER | ATTRIB_SCALED);
	if (format & ATTRIB_SIGNED) {
		const int32_t value = (int32_t)(bits << (32 - size)) >> (32 - size);
		return whole ? (float)value : std::max(-1.0f, (float)value / (float)((1u << (size - 1)) - 1));
	}
	return whole ? (float)bits : (float)((double)bits / (double)((1ull << size) - 1));
}

void read_floats(const uint8_t *data, const VertexAttribute &attribute, float output[4])
{
	const Format &format = FORMATS[std::min<uint32_t>(attribute.format & 0x3F, 19)];
	float values[6] = { 0, 0, 0, 1, 0, 1 };
	uint32_t total = 0;
	for (const uint8_t bits : format.bits)
		total += bits;
	if (format.bits[0] == 10 || format.bits[0] == 4) {
		// Packed in one word, the first component lowest.
		uint32_t word = 0;
		for (uint32_t i = 0; i < total / 8; i++)
			word = word << 8 | data[i];
		uint32_t at = 0;
		for (uint32_t i = 0; i < 4 && format.bits[i]; at += format.bits[i++])
			values[i] = component(word >> at & ((1u << format.bits[i]) - 1), format.bits[i], format.floats, attribute.format);
	} else {
		for (uint32_t i = 0; i < 4 && format.bits[i]; i++) {
			const uint32_t bytes = format.bits[i] / 8;
			uint32_t word = 0;
			for (uint32_t k = 0; k < bytes; k++)
				word |= (uint32_t)data[i * bytes + (attribute.endian == ENDIAN_NONE ? k : bytes - 1 - k)] << 8 * k;
			values[i] = component(word, format.bits[i], format.floats, attribute.format);
		}
	}
	for (uint32_t i = 0; i < 4; i++)
		output[i] = values[attribute.selects[i] < 6 ? attribute.selects[i] : 4];
}

// The element Xenos fetches the attribute with from the guest's own bytes, if it can.
bool direct_element(const VertexAttribute &attribute, uint32_t stride, XsdkVertexElement &element)
{
	const Format &format = FORMATS[std::min<uint32_t>(attribute.format & 0x3F, 19)];
	const bool bytes = format.direct == BYTES;
	if (format.direct == NONE || attribute.per_instance || stride == 0 || stride % 4 || stride > STRIDE_MOST ||
		attribute.offset % 4 || (attribute.endian == ENDIAN_NONE) != bytes)
		return false;
	uint32_t components = 0;
	while (components < 4 && format.bits[components])
		components++;
	for (uint32_t i = 0; i < 4; i++)
		if (attribute.selects[i] != (i < components ? i : i == 3 ? 5 : 4))
			return false;
	const uint32_t whole = attribute.format & (ATTRIB_INTEGER | ATTRIB_SCALED) ? 2 : 0;
	const uint32_t kind = whole + (attribute.format & ATTRIB_SIGNED ? 1 : 0);
	// Xenos counts a word's components from its low bits; the guest's first is in the high ones.
	static const uint8_t bytes_order[4] = { XSDK_COMPONENT_W, XSDK_COMPONENT_Z, XSDK_COMPONENT_Y, XSDK_COMPONENT_X };
	if (bytes) {
		element.format = XSDK_VERTEX_UBYTE4N + kind;
		memcpy(element.components, bytes_order, 4);
	} else if (format.direct == SHORT2 || format.direct == XSDK_VERTEX_HALF2) {
		element.format = format.direct == SHORT2 ? XSDK_VERTEX_USHORT2N + kind : (uint32_t)XSDK_VERTEX_HALF2;
		memcpy(element.components, SHORTS_ORDER, 2);
	} else if (format.direct == SHORT4 || format.direct == XSDK_VERTEX_HALF4) {
		element.format = format.direct == SHORT4 ? XSDK_VERTEX_USHORT4N + kind : (uint32_t)XSDK_VERTEX_HALF4;
		memcpy(element.components, SHORTS_ORDER, 4);
	} else {
		element.format = (uint32_t)format.direct;
	}
	element.offset_bytes = attribute.offset;
	return true;
}

void set_usage(uint32_t location, XsdkVertexElement &element)
{
	// The usages xsdk's compiler gives a GLSL shader's locations.
	element.usage = location == 0 ? XSDK_USAGE_POSITION : location == 1 ? XSDK_USAGE_COLOR : XSDK_USAGE_TEXCOORD;
	element.usage_index = location < 2 ? 0 : location - 2;
}

struct Converted {
	const VertexAttribute *attribute;
	size_t element;
};

// Where each of the guest's vertex buffers is read from, if it isn't at its own address.
uint32_t g_read_from[GUEST_BUFFERS];

// Where a draw's vertices are copied to: the frame's block, or memory of their own.
GpuUpload (*g_take)(uint32_t bytes) = gpu_upload_take;

// Numbers of up to 10 bits, normalised, fit 16-bit ones.
bool fits_shorts(const VertexAttribute *attribute)
{
	return attribute && !(attribute->format & (ATTRIB_INTEGER | ATTRIB_SCALED)) &&
		!FORMATS[std::min<uint32_t>(attribute->format & 0x3F, 19)].floats &&
		FORMATS[std::min<uint32_t>(attribute->format & 0x3F, 19)].bits[0] <= 10;
}

uint32_t number_word(float value, bool shorts, float steps)
{
	if (shorts)
		return (uint32_t)(int32_t)(value * steps + (value < 0 ? -0.5f : 0.5f)) & 0xFFFF;
	uint32_t word;
	memcpy(&word, &value, sizeof word);
	return word;
}

// What every number of this many bits comes to: working each out as it comes took a microsecond a vertex, and models' normals
// are such numbers.
const uint32_t *numbers(uint32_t bits, uint32_t format, bool shorts, float steps)
{
	constexpr uint32_t BITS_MOST = 10;
	struct Table {
		uint32_t key;
		std::vector<uint32_t> words;
	};
	static std::vector<Table> tables;
	const uint32_t flags = format & (ATTRIB_INTEGER | ATTRIB_SIGNED | ATTRIB_SCALED), key = flags | bits << 1 | shorts;
	for (const Table &table : tables)
		if (table.key == key)
			return table.words.data();
	Table made = { key, std::vector<uint32_t>(1u << BITS_MOST) };
	for (uint32_t number = 0; number < 1u << bits; number++)
		made.words[number] = number_word(component(number, bits, false, format), shorts, steps);
	tables.push_back(std::move(made));
	return tables.back().words.data();
}

// How an attribute's numbers are taken where it needs no more than a table or a copy of each.
struct QuickAttribute {
	enum { NOTHING, WORDS, BYTES_EACH, PACKED } kind;
	uint32_t count;
	// The last for what a component that isn't there gives: 0 and 1.
	const uint32_t *tables[2];
	uint32_t selects[4], ones[2];

	void read(const uint8_t *data, uint32_t output[4]) const
	{
		if (!data || kind == NOTHING) {
			output[0] = output[1] = output[2] = ones[0];
			output[3] = ones[1];
			return;
		}
		uint32_t values[6] = { ones[0], ones[0], ones[0], ones[1], ones[0], ones[1] };
		if (kind == WORDS) {
			for (uint32_t i = 0; i < count; i++)
				values[i] = big_endian(data + i * 4);
		} else if (kind == BYTES_EACH) {
			for (uint32_t i = 0; i < count; i++)
				values[i] = tables[0][data[i]];
		} else {
			const uint32_t word = big_endian(data);
			values[0] = tables[0][word & 0x3FF];
			values[1] = tables[0][word >> 10 & 0x3FF];
			values[2] = tables[0][word >> 20 & 0x3FF];
			values[3] = tables[1][word >> 30];
		}
		for (uint32_t i = 0; i < 4; i++)
			output[i] = values[selects[i]];
	}

	static uint32_t big_endian(const uint8_t *data)
	{
		uint32_t word;
		memcpy(&word, data, sizeof word);
		return std::endian::native == std::endian::big ? word : __builtin_bswap32(word);
	}
};

bool quick_attribute(const VertexAttribute *attribute, bool shorts, QuickAttribute &quick)
{
	const float steps = shorts && (attribute->format & ATTRIB_SIGNED) ? 32767.0f : 65535.0f;
	quick.ones[0] = 0;
	quick.ones[1] = number_word(1, shorts, steps);
	quick.kind = QuickAttribute::NOTHING;
	if (!attribute)
		return true;
	const Format &format = FORMATS[std::min<uint32_t>(attribute->format & 0x3F, 19)];
	quick.count = 0;
	bool alike = true;
	for (; quick.count < 4 && format.bits[quick.count]; quick.count++)
		alike &= format.bits[quick.count] == format.bits[0];
	for (uint32_t i = 0; i < 4; i++)
		quick.selects[i] = attribute->selects[i] < 6 ? attribute->selects[i] : 4;
	if (format.floats && format.bits[0] == 32 && alike && attribute->endian != ENDIAN_NONE) {
		quick.kind = QuickAttribute::WORDS;
	} else if (!format.floats && format.bits[0] == 8) {
		quick.kind = QuickAttribute::BYTES_EACH;
		quick.tables[0] = numbers(8, attribute->format, shorts, steps);
	} else if (!format.floats && format.bits[0] == 10 && format.bits[1] == 10) {
		quick.kind = QuickAttribute::PACKED;
		quick.tables[0] = numbers(10, attribute->format, shorts, steps);
		quick.tables[1] = numbers(2, attribute->format, shorts, steps);
	} else {
		return false;
	}
	return true;
}

// Vectors of floats or 16-bit numbers for these attributes, count of each: the vertices from first on, or each instance's.
bool convert(const uint32_t *registers, const std::vector<Converted> &items, uint32_t first, uint32_t count,
	bool every_vertex, VertexStreams &streams, uint32_t stream)
{
	uint32_t size = 0;
	for (const Converted &item : items)
		size += fits_shorts(item.attribute) ? SHORT4_BYTES : FLOAT4_BYTES;
	const GpuUpload memory = g_take(size * count);
	if (!memory.words)
		return false;
	uint32_t place = 0;
	for (const Converted &item : items) {
		const VertexAttribute *const attribute = item.attribute;
		const uint32_t *const buffer =
			attribute ? &registers[ATTRIBUTE_BUFFERS + attribute->buffer * WORDS_PER_RESOURCE] : nullptr;
		const uint32_t stride = buffer ? buffer[2] >> 11 & 0xFFFF : 0, bytes = buffer ? buffer[1] + 1 : 0;
		const bool shorts = fits_shorts(attribute), signs = shorts && (attribute->format & ATTRIB_SIGNED);
		const float steps = signs ? 32767.0f : 65535.0f;
		QuickAttribute quick;
		const bool quickly = quick_attribute(attribute, shorts, quick);
		for (uint32_t vertex = 0; vertex < count; vertex++) {
			if (quickly) {
				const uint32_t element = every_vertex || !attribute ? first + vertex : attribute->divisor == 1 ? vertex : vertex / attribute->divisor;
				const uint64_t at = attribute ? (uint64_t)element * stride + attribute->offset : 0;
				const bool there = buffer && buffer[0] && at + 1 <= bytes;
				uint32_t words[4];
				quick.read(there ? (const uint8_t *)mem::ptr(g_read_from[attribute->buffer] + (uint32_t)at) : nullptr, words);
				volatile uint32_t *const output = memory.words + (vertex * size + place) / 4;
				if (shorts) {
					output[0] = words[0] << 16 | words[1];
					output[1] = words[2] << 16 | words[3];
				} else {
					for (uint32_t k = 0; k < 4; k++)
						output[k] = words[k];
				}
				continue;
			}
			float value[4] = { 0, 0, 0, 1 };
			const uint32_t element = every_vertex || !attribute ? first + vertex : vertex / attribute->divisor;
			const uint64_t at = attribute ? (uint64_t)element * stride + attribute->offset : 0;
			if (buffer && buffer[0] && at + 1 <= bytes)
				read_floats((const uint8_t *)mem::ptr(g_read_from[attribute->buffer] + (uint32_t)at), *attribute, value);
			volatile uint32_t *const output = memory.words + (vertex * size + place) / 4;
			if (shorts) {
				uint32_t whole[4];
				for (uint32_t k = 0; k < 4; k++)
					whole[k] = (uint32_t)(int32_t)(value[k] * steps + (value[k] < 0 ? -0.5f : 0.5f)) & 0xFFFF;
				output[0] = whole[0] << 16 | whole[1];
				output[1] = whole[2] << 16 | whole[3];
			} else {
				uint32_t words[4];
				memcpy(words, value, sizeof words);
				for (uint32_t k = 0; k < 4; k++)
					output[k] = words[k];
			}
		}
		XsdkVertexElement &element = streams.layout.elements[item.element];
		element.format = !shorts ? XSDK_VERTEX_FLOAT4 : signs ? XSDK_VERTEX_SHORT4N : XSDK_VERTEX_USHORT4N;
		if (shorts)
			memcpy(element.components, SHORTS_ORDER, sizeof SHORTS_ORDER);
		element.stream = stream;
		element.offset_bytes = place;
		place += shorts ? SHORT4_BYTES : FLOAT4_BYTES;
	}
	streams.layout.strides[stream] = every_vertex ? size : 0;
	xsdk_gpu_invalidate(memory.address, size * count);
	streams.streams[stream] = { memory.address, size * count };
	return true;
}

}

bool vertex_attributes(const uint32_t *registers, std::vector<VertexAttribute> &attributes)
{
	attributes.clear();
	const uint32_t address = registers[SQ_PGM_START_FS] << 8;
	if (!address)
		return false;
	if (ld32(address) != FETCH_MAGIC)
		return parse_microcode(registers, address, registers[SQ_PGM_START_FS + 1] << 3, attributes);
	if (ld32(address + 4) > ATTRIBUTES_MOST)
		return false;
	const uint32_t count = ld32(address + 4);
	for (uint32_t i = 0; i < count; i++) {
		const uint32_t at = address + FETCH_HEADER_BYTES + i * FETCH_ATTRIBUTE_BYTES;
		const uint32_t place = ld32(at), format = ld32(at + 8), selects = ld32(at + 12);
		VertexAttribute attribute = {};
		attribute.semantic = place & 0xFF;
		attribute.buffer = place >> 8 & 0xFF;
		attribute.per_instance = (place >> 16 & 0xFF) != 0;
		attribute.endian = (uint8_t)(place >> 24);
		attribute.format = format & 0xFFFF;
		attribute.divisor = std::max<uint32_t>(format >> 16, 1);
		attribute.offset = ld32(at + 4);
		for (uint32_t k = 0; k < 4; k++)
			attribute.selects[k] = selects >> (24 - 8 * k) & 7;
		if (attribute.endian == ENDIAN_DEFAULT) {
			const uint8_t bits = FORMATS[std::min<uint32_t>(format & 0x3F, 19)].bits[0];
			attribute.endian = bits == 8 || bits == 4 ? 0 : bits == 16 ? 1 : 2;
		}
		if (attribute.buffer < GUEST_BUFFERS)
			attributes.push_back(attribute);
	}
	return true;
}

namespace {

bool copy_streams(const uint32_t *registers, const std::vector<VertexAttribute> &attributes,
	const std::vector<uint8_t> &inputs, VertexRange range, uint32_t instances, VertexStreams &streams)
{
	memset(streams.layout.strides, 0, sizeof streams.layout.strides);
	streams.count = 0;
	streams.per_instance = NO_STREAM;
	streams.step = 0;
	streams.layout.elements.resize(inputs.size());
	// Compared as bytes, padding too.
	memset(streams.layout.elements.data(), 0, inputs.size() * sizeof(XsdkVertexElement));
	int stream_of[GUEST_BUFFERS];
	std::fill(std::begin(stream_of), std::end(stream_of), -1);
	static std::vector<Converted> per_vertex, constant;
	per_vertex.clear();
	constant.clear();
	for (size_t location = 0; location < inputs.size(); location++) {
		XsdkVertexElement &element = streams.layout.elements[location];
		set_usage((uint32_t)location, element);
		const auto found = std::find_if(attributes.begin(), attributes.end(),
			[&](const VertexAttribute &attribute) { return attribute.semantic == inputs[location]; });
		if (found == attributes.end()) {
			constant.push_back({ nullptr, location });
			continue;
		}
		const uint32_t *const buffer = &registers[ATTRIBUTE_BUFFERS + found->buffer * WORDS_PER_RESOURCE];
		const uint32_t stride = buffer[2] >> 11 & 0xFFFF;
		if (found->per_instance || !buffer[0] || !stride) {
			constant.push_back({ &*found, location });
		} else if (direct_element(*found, stride, element)) {
			int &stream = stream_of[found->buffer];
			if (stream < 0) {
				stream = (int)streams.count++;
				streams.layout.strides[stream] = stride;
				const uint64_t begin = (uint64_t)range.first * stride, whole = buffer[1] + 1ull;
				const uint32_t wanted = range.count * stride;
				const uint32_t given = begin >= whole ? 0 : (uint32_t)std::min<uint64_t>(whole - begin, wanted) & ~3u;
				const GpuUpload memory = g_take(wanted);
				if (!memory.words)
					return false;
				const volatile uint32_t *const from = (const volatile uint32_t *)mem::ptr(g_read_from[found->buffer] + (uint32_t)begin);
				uint32_t i = 0;
				// The compiler does nothing for volatile words, and a large background has a million.
				if (!((uintptr_t)from % 8 | (uintptr_t)memory.words % 8)) {
					using Pair [[gnu::may_alias]] = uint64_t;
					const volatile Pair *const pairs = (const volatile Pair *)from;
					volatile Pair *const to = (volatile Pair *)memory.words;
					for (; i + 8 <= given / 4; i += 8) {
						if (!(i % (X360_CACHE_LINE / 4)))
							x360_prefetch(from + i + X360_AHEAD_BYTES / 4);
						const uint64_t a = pairs[i / 2], b = pairs[i / 2 + 1], c = pairs[i / 2 + 2], d = pairs[i / 2 + 3];
						to[i / 2] = a;
						to[i / 2 + 1] = b;
						to[i / 2 + 2] = c;
						to[i / 2 + 3] = d;
					}
				}
				for (; i < given / 4; i++)
					memory.words[i] = from[i];
				for (uint32_t i = given / 4; i < wanted / 4; i++)
					memory.words[i] = 0;
				xsdk_gpu_invalidate(memory.address, wanted);
				streams.streams[stream] = { memory.address, wanted };
			}
			element.stream = (uint32_t)stream;
		} else {
			per_vertex.push_back({ &*found, location });
		}
		if (streams.count > VERTEX_LAYOUT_STREAMS - 2)
			return false;
	}
	if (!per_vertex.empty()) {
		const uint32_t stream = streams.count++;
		if (!convert(registers, per_vertex, range.first, range.count, true, streams, stream))
			return false;
	}
	if (!constant.empty()) {
		// One element every vertex of an instance reads: a stride of 0.
		const uint32_t stream = streams.count++;
		if (!convert(registers, constant, 0, instances, false, streams, stream))
			return false;
		streams.per_instance = stream;
		streams.step = streams.streams[stream].bytes / instances;
	}
	return true;
}

// Vertices of draws that repeat, copied once into memory of their own. It is made of parts, filled one after the other;
// once they take all they may, one no draw has read for a while is emptied for more.
enum : uint32_t {
	KEPT_PARTS = 48,
	KEPT_PART_BYTES = 1 << 20,
	KEPT_MOST_BYTES = 24 << 20,
	// More than that, a world map's while Mario walks over it, only while this much is free.
	KEPT_SPARE_MB = 28,
	KEPT_LARGEST_BYTES = 6 << 20,
	IDLE_FRAMES = 30,
	// What draws read of each part is counted over this many frames. Once the parts take this much, those little is read
	// of are given up, and that little is copied again next to other vertices: a few that stay would hold on to all of a
	// part, and a world map's second visit had 30 MB of such parts and no room for the 8 MB it draws.
	// Counted over fewer frames, what a step of the map's view still needed was given up and copied again: 5 to 8 ms a frame.
	READ_FRAMES = 30,
	SPARSE_FROM_BYTES = 14 << 20,
	MOVED_MOST_BYTES = 256 << 10,
	// Only the GPU still reads a part that was given up.
	GIVEN_UP_FRAMES = GPU_UPLOAD_FRAMES + 1,
	// Not drawn for this long, a part's memory goes back; and how long none is asked for after there was none.
	UNUSED_FRAMES = 300,
	NO_MEMORY_FRAMES = 60,
	// The file's blocks are in memory: trying again costs little.
	QUICK_RETRY_FRAMES = 8,
	// The same when memory is short, as when a course loads after the map: only what the GPU may still read stays.
	UNUSED_FRAMES_SHORT = 8,
	KEPT_ALIGNMENT = 32,
	// A draw whose vertices are the same for this many frames after the first is taken to stay so. Each time they change
	// after all, it takes twice as many: a copy that is kept is of no use then, and its room comes back only with the part's.
	SAME_TIMES = 2,
	// One this large is kept the first time, as each copy of a course's new background takes 100 ms: up to so much in so
	// many frames, for those that turn out to be others in every frame.
	LARGE_BYTES = 64 << 10,
	LARGE_FRAMES = 120,
	LARGE_MOST_BYTES = 6 << 20,
	SAME_DOUBLES = 6,
	// How often all of a kept draw's vertices are compared, and the words compared at every other draw.
	FRAMES_PER_CHECK = 16,
	SAMPLED = 8,
	// In 8-byte words: what a layout's few quads take is always compared whole.
	SMALL = 64,
	EMULATOR_PAGE = 65536,
	ENTRIES_MOST = 4096,
};

struct Source {
	uint32_t address, bytes;
};

struct Kept {
	VertexStreams streams;
	std::vector<Source> sources;
	uint64_t contents, sampled, checked, used;
	// There was no room for vertices from the file: till when they aren't read again, as that takes longer than a frame.
	uint64_t retry;
	uint32_t same, changed;
	// What its streams take while they are kept.
	uint32_t bytes;
	// The last count it is in.
	uint32_t counted;
	// The parts its streams are in, a bit each; 0 while it isn't kept.
	uint64_t parts;
	// Those of its last copy, which were given up and are still as they were: good till the file's vertices are here again.
	uint64_t leaving;
	// Its streams are in the frame's own memory, good for what is drawn again from the same while this is
	// gpu_upload_round(). 0 for none.
	uint64_t round;
};

std::unordered_map<uint64_t, Kept> g_kept;
struct Part {
	volatile uint32_t *words;
	uint32_t bytes;
	// Times it was emptied, and the last frame it was read.
	uint32_t generation;
	uint64_t frame;
	// What was read of it since the count began, each draw's once.
	uint32_t read;
	// given_up: nothing is put there any more. whole: and what is there is good.
	bool given_up, whole;
};
Part g_parts[KEPT_PARTS];
uint32_t g_part_count, g_part, g_part_used, g_kept_kicks;
// The parts taken from since it was last cleared.
uint64_t g_parts_taken;
// The count of what is read that is going on: 0 is none.
uint32_t g_read_count = 1;
uint64_t g_no_memory_till;
VertexTotals g_vertex_totals;

// Draws whose vertices come from a file and are kept: nothing about them can change while the registers and the fetch
// shader that name them are the same.
struct KnownDraw {
	const std::vector<uint8_t> *inputs;
	VertexRange range;
	uint32_t instances, erased, buffer_count;
	uint32_t buffers[GUEST_BUFFERS][4];
	std::vector<VertexAttribute> attributes;
	Kept *kept;
};
constexpr uint32_t KNOWN_BITS = 9;
KnownDraw g_known[1 << KNOWN_BITS];
// Times entries were taken out of g_kept.
uint32_t g_erased;

uint64_t mix(uint64_t hash, uint64_t value)
{
	hash = (hash ^ value) * 0x9E3779B97F4A7C15ull;
	return hash ^ hash >> 32;
}

// Whether a draw's vertices are kept the first time it is seen.
bool large_first(const std::vector<Source> &sources, const Kept &kept)
{
	static uint64_t since;
	static uint32_t taken;
	uint32_t bytes = 0;
	for (const Source &source : sources)
		bytes += source.bytes;
	if (bytes < LARGE_BYTES || kept.changed)
		return false;
	if (since + LARGE_FRAMES <= gpu_upload_frame()) {
		since = gpu_upload_frame();
		taken = 0;
	}
	if (taken + bytes > LARGE_MOST_BYTES)
		return false;
	taken += bytes;
	return true;
}

uint64_t hash_sources(const std::vector<Source> &sources, bool all)
{
	uint64_t hash = 1;
	for (const Source &source : sources) {
		const uint64_t *const words = (const uint64_t *)mem::ptr(source.address & ~7u);
		const uint32_t count = ((source.address & 7) + source.bytes + 7) / 8;
		const uint32_t step = all || count <= SMALL ? 1 : count / SAMPLED;
		// The few that are compared are in a line each.
		if (step > 1)
			for (uint32_t i = 0; i < count; i += step)
				x360_prefetch(&words[i]);
		else
			x360_prefetch_range(words, count * 8, X360_AHEAD_BYTES / X360_CACHE_LINE);
		for (uint32_t i = 0; i < count; i += step) {
			if (step == 1 && !(i % (X360_CACHE_LINE / 8)))
				x360_prefetch(&words[i + X360_AHEAD_BYTES / 8]);
			hash = mix(hash, words[i]);
		}
	}
	return hash;
}

// Takes what is in a part out of the table.
// `moves` for what draws still read: it is known to stay the same, so the next draw of it keeps it in another part.
void empty_part(uint32_t index, bool moves = false)
{
	if (moves) {
		for (auto &[key, kept] : g_kept)
			if (kept.parts >> index & 1) {
				kept.leaving = kept.parts;
				kept.parts = 0;
			}
	} else {
		std::erase_if(g_kept, [&](const auto &item) { return item.second.parts >> index & 1; });
	}
	// For good.
	if (!moves)
		for (auto &[key, kept] : g_kept)
			if (kept.leaving >> index & 1)
				kept.leaving = 0;
	g_erased++;
	g_parts[index].generation++;
	g_parts[index].read = 0;
	g_parts[index].given_up = g_parts[index].whole = false;
}

void free_part(uint32_t index)
{
	Part &part = g_parts[index];
	empty_part(index);
	xsdk_gpu_free(part.words);
	g_vertex_totals.bytes -= part.bytes;
	part.words = nullptr;
	// So that nothing is put there, if it is the one being filled.
	part.bytes = 0;
}

bool idle(const Part &part, uint64_t frame)
{
	return part.frame + (part.given_up ? GIVEN_UP_FRAMES : IDLE_FRAMES) <= frame;
}

// Gives up the parts the least is read of, a little at a time.
void give_up_sparse(uint64_t frame)
{
	uint32_t moved = 0;
	while (g_vertex_totals.bytes >= SPARSE_FROM_BYTES) {
		Part *least = nullptr;
		for (uint32_t i = 0; i < g_part_count; i++) {
			Part &part = g_parts[i];
			if (i != g_part && part.words && !part.given_up && !idle(part, frame) && part.read < part.bytes / 2 &&
				(!least || part.read < least->read))
				least = &part;
		}
		if (!least || (moved && moved + least->read > MOVED_MOST_BYTES))
			break;
		moved += least->read;
		empty_part((uint32_t)(least - g_parts), true);
		least->given_up = least->whole = true;
		g_vertex_totals.given_up++;
	}
	for (uint32_t i = 0; i < g_part_count; i++)
		g_parts[i].read = 0;
	g_read_count++;
}

bool may_take(uint32_t bytes)
{
	return gpu_upload_frame() >= g_no_memory_till && (g_vertex_totals.bytes + bytes <= KEPT_MOST_BYTES ||
		guest_memory_use().free_mb >= KEPT_SPARE_MB + (bytes >> 20));
}

// Makes room for this many bytes in a part of their own to fill next; false if draws still read all there is.
bool next_part(uint32_t size)
{
	const uint32_t bytes = std::max<uint32_t>(size, KEPT_PART_BYTES);
	uint32_t place = 0;
	while (place < g_part_count && g_parts[place].words)
		place++;
	if (place < KEPT_PARTS && may_take(bytes)) {
		volatile uint32_t *words = xsdk_gpu_alloc(bytes);
		if (!words && guest_memory_make_room())
			words = xsdk_gpu_alloc(bytes);
		if (!words)
			g_no_memory_till = gpu_upload_frame() + NO_MEMORY_FRAMES;
		if (words) {
			g_part = place;
			g_part_count = std::max(g_part_count, place + 1);
			g_parts[g_part] = { words, bytes, g_parts[g_part].generation, gpu_upload_frame(), 0, false };
			g_vertex_totals.bytes += bytes;
			g_part_used = 0;
			return true;
		}
	}
	uint32_t oldest = KEPT_PARTS;
	for (uint32_t i = 0; i < g_part_count; i++)
		if (g_parts[i].words && g_parts[i].bytes >= size && idle(g_parts[i], gpu_upload_frame()) &&
			(oldest == KEPT_PARTS || g_parts[i].frame < g_parts[oldest].frame))
			oldest = i;
	if (oldest == KEPT_PARTS)
		return false;
	empty_part(oldest);
	g_part = oldest;
	g_part_used = 0;
	return true;
}

// What was copied from the file is looked at again now and then, a few words of each copy: one that isn't what was written
// is logged, and its part is given up.
struct Watched {
	uint32_t part, generation, address, bytes, sum;
};
std::vector<Watched> g_watched;

uint32_t watched_sum(const Watched &item)
{
	constexpr uint32_t WORDS_MOST = 32;
	const Part &part = g_parts[item.part];
	const volatile uint32_t *const words = part.words + (item.address - xsdk_gpu_address(part.words)) / 4;
	const uint32_t count = item.bytes / 4, step = std::max<uint32_t>(count / WORDS_MOST, 1);
	uint32_t sum = 0;
	for (uint32_t i = 0; i < count; i += step)
		sum = sum * 0x9E3779B1u + words[i];
	return sum;
}

// Not on X360 Mobile, which loses writes by itself (take_kept).
void watch(uint32_t part, uint32_t address, uint32_t bytes)
{
	if (!guest_memory_is_on_demand())
		return;
	Watched item = { part, g_parts[part].generation, address, bytes, 0 };
	item.sum = watched_sum(item);
	g_watched.push_back(item);
}

void look_at_watched()
{
	constexpr uint32_t EACH_FRAME = 4, LOGGED_MOST = 40;
	static uint32_t next, logged;
	for (uint32_t i = 0; i < EACH_FRAME && !g_watched.empty(); i++) {
		next = next < g_watched.size() ? next : 0;
		const Watched item = g_watched[next];
		Part &part = g_parts[item.part];
		if (part.words && part.generation == item.generation && watched_sum(item) == item.sum) {
			next++;
			continue;
		}
		const bool changed = part.words && part.generation == item.generation;
		g_watched[next] = g_watched.back();
		g_watched.pop_back();
		if (!changed)
			continue;
		if (logged++ < LOGGED_MOST)
			LOG("[x360] %u bytes at %08X, in part %u, aren't what was copied there", item.bytes, item.address, item.part);
		empty_part(item.part, true);
		part.given_up = true;
		if (item.part == g_part)
			g_part_used = part.bytes;
	}
}

// Memory in the part being filled, for vertices to stay in.
GpuUpload take_kept(uint32_t bytes)
{
	const uint32_t size = (bytes + KEPT_ALIGNMENT - 1) & ~(KEPT_ALIGNMENT - 1);
	XsdkGpuStats stats;
	xsdk_gpu_stats(&stats);
	if (stats.kicks != g_kept_kicks) {
		// As in gpu_upload.cpp: X360 Mobile can lose what is written to a page the GPU has read from. On the console it
		// would only leave most of the page unused.
		g_kept_kicks = stats.kicks;
		if (!guest_memory_is_on_demand())
			g_part_used = (g_part_used + EMULATOR_PAGE - 1) & ~(EMULATOR_PAGE - 1);
	}
	if (size > KEPT_LARGEST_BYTES)
		return {};
	if ((!g_part_count || g_part_used + size > g_parts[g_part].bytes) && !next_part(size))
		return {};
	Part &part = g_parts[g_part];
	const GpuUpload taken = { part.words + g_part_used / 4, xsdk_gpu_address(part.words) + g_part_used };
	g_part_used += size;
	part.frame = gpu_upload_frame();
	g_parts_taken |= 1ull << g_part;
	return taken;
}

}

GpuUpload kept_take(uint32_t bytes, KeptPlace &place)
{
	const GpuUpload taken = take_kept(bytes);
	place = { g_part, g_parts[g_part].generation, bytes, g_read_count };
	if (taken.words)
		g_parts[g_part].read += bytes;
	return taken;
}

void kept_watch(const KeptPlace &place, uint32_t address, uint32_t bytes) { watch(place.part, address, bytes); }

bool kept_there(KeptPlace &place)
{
	Part &part = g_parts[place.part];
	if (part.generation != place.generation)
		return false;
	if (place.counted != g_read_count)
		part.read += place.bytes;
	place.counted = g_read_count;
	part.frame = gpu_upload_frame();
	return true;
}

bool kept_still(const KeptPlace &place)
{
	Part &part = g_parts[place.part];
	if (!part.words || !part.given_up || !part.whole || part.generation != place.generation + 1)
		return false;
	part.frame = gpu_upload_frame();
	return true;
}

uint64_t kept_hash(uint32_t address, uint32_t bytes, bool all)
{
	static std::vector<Source> one(1);
	one[0] = { address, bytes };
	return hash_sources(one, all);
}

namespace {

// The registers that name a buffer: its address, bytes and stride. What the draw reads of them is all there is to compare.
void buffer_words(const uint32_t *registers, uint32_t buffer, uint32_t words[3])
{
	memcpy(words, &registers[ATTRIBUTE_BUFFERS + buffer * WORDS_PER_RESOURCE], 3 * 4);
}

bool same_attribute(const VertexAttribute &a, const VertexAttribute &b)
{
	return a.semantic == b.semantic && a.buffer == b.buffer && a.per_instance == b.per_instance && a.endian == b.endian &&
		a.format == b.format && a.divisor == b.divisor && a.offset == b.offset && !memcmp(a.selects, b.selects, 4);
}

bool known_draw(const KnownDraw &known, const uint32_t *registers, const std::vector<VertexAttribute> &attributes,
	const std::vector<uint8_t> &inputs, VertexRange range, uint32_t instances)
{
	if (known.inputs != &inputs || known.range.first != range.first || known.range.count != range.count ||
		known.instances != instances ||
		!std::equal(known.attributes.begin(), known.attributes.end(), attributes.begin(), attributes.end(), same_attribute))
		return false;
	for (uint32_t i = 0; i < known.buffer_count; i++) {
		uint32_t words[3];
		buffer_words(registers, known.buffers[i][0], words);
		if (memcmp(words, &known.buffers[i][1], sizeof words))
			return false;
	}
	return true;
}

void remember(KnownDraw &known, Kept &kept, const uint32_t *registers, const std::vector<VertexAttribute> &attributes,
	const std::vector<uint8_t> &inputs, VertexRange range, uint32_t instances)
{
	known = { &inputs, range, instances, g_erased, 0, {}, attributes, &kept };
	uint32_t buffers = 0;
	for (const VertexAttribute &attribute : attributes) {
		if (buffers >> attribute.buffer & 1)
			continue;
		buffers |= 1u << attribute.buffer;
		uint32_t *const words = known.buffers[known.buffer_count++];
		words[0] = attribute.buffer;
		buffer_words(registers, attribute.buffer, &words[1]);
	}
}

void use(Kept &kept, uint64_t frame)
{
	const uint32_t read = kept.counted != g_read_count ? kept.bytes : 0;
	kept.counted = g_read_count;
	kept.used = frame;
	for (uint64_t left = kept.parts; left; left &= left - 1) {
		Part &part = g_parts[std::countr_zero(left)];
		part.frame = frame;
		part.read += read;
	}
	g_vertex_totals.kept++;
}

// Whether the copy that was given up can be drawn once more: then its parts stay as long as that.
bool draw_leaving(const Kept &kept, uint64_t frame)
{
	if (!kept.leaving)
		return false;
	for (uint64_t left = kept.leaving; left; left &= left - 1) {
		const Part &part = g_parts[std::countr_zero(left)];
		if (!part.words || !part.given_up || !part.whole)
			return false;
	}
	for (uint64_t left = kept.leaving; left; left &= left - 1)
		g_parts[std::countr_zero(left)].frame = frame;
	g_vertex_totals.kept++;
	return true;
}

}

void vertex_stream_trim(bool memory_short)
{
	const uint64_t frame = gpu_upload_frame(), unused = memory_short ? UNUSED_FRAMES_SHORT : UNUSED_FRAMES;
	look_at_watched();
	if (frame % READ_FRAMES == 0)
		give_up_sparse(frame);
	for (uint32_t i = 0; i < g_part_count; i++) {
		Part &part = g_parts[i];
		if (!part.words || part.frame + (part.given_up ? GIVEN_UP_FRAMES : unused) > frame)
			continue;
		free_part(i);
	}
}

void vertex_stream_empty()
{
	for (uint32_t i = 0; i < g_part_count; i++)
		if (g_parts[i].words && g_parts[i].frame != gpu_upload_frame())
			free_part(i);
}

uint32_t vertex_stream_kept_bytes() { return g_vertex_totals.bytes; }

VertexTotals vertex_stream_totals()
{
	const VertexTotals totals = g_vertex_totals;
	g_vertex_totals.kept = g_vertex_totals.copied = g_vertex_totals.from_file = g_vertex_totals.given_up = 0;
	return totals;
}

bool vertex_streams_make(const uint32_t *registers, const std::vector<VertexAttribute> &attributes,
	const std::vector<uint8_t> &inputs, VertexRange range, uint32_t instances, const VertexStreams *&streams)
{
	const uint64_t frame = gpu_upload_frame();
	const uint32_t place = (uint32_t)(mix(mix((uintptr_t)&inputs, (uint64_t)range.first << 32 | range.count),
		registers[ATTRIBUTE_BUFFERS + (attributes.empty() ? 0 : attributes[0].buffer) * WORDS_PER_RESOURCE]) >> (32 - KNOWN_BITS)) &
		((1u << KNOWN_BITS) - 1);
	KnownDraw &known = g_known[place];
	if (known.kept && known.erased == g_erased && known.kept->parts && known_draw(known, registers, attributes, inputs, range, instances)) {
		use(*known.kept, frame);
		streams = &known.kept->streams;
		return true;
	}
	static std::vector<Source> sources;
	sources.clear();
	// In one word: mixed one after the other, 250 vertices from 62 on and 246 from 50 on had the same key.
	uint64_t key = mix(mix(0, (uint64_t)range.first << 32 | range.count), instances);
	uint32_t buffers = 0;
	// Buffers whose vertices are in a file, never change, and are only read to be kept.
	struct Fixed {
		uint32_t buffer, begin, bytes;
	};
	static std::vector<Fixed> fixed;
	fixed.clear();
	for (const uint8_t input : inputs) {
		key = mix(key, input);
		for (const VertexAttribute &attribute : attributes)
			if (attribute.semantic == input) {
				key = mix(key, (uint64_t)attribute.format << 32 | attribute.offset);
				key = mix(key, (uint64_t)attribute.divisor << 40 | (uint64_t)attribute.endian << 32 | attribute.buffer << 24 |
						(uint32_t)attribute.per_instance << 16 | attribute.selects[0] << 12 | attribute.selects[1] << 8 |
						attribute.selects[2] << 4 | attribute.selects[3]);
				const uint32_t *const buffer = &registers[ATTRIBUTE_BUFFERS + attribute.buffer * WORDS_PER_RESOURCE];
				const uint32_t stride = buffer[2] >> 11 & 0xFFFF;
				key = mix(key, (uint64_t)buffer[0] << 32 | buffer[1]);
				key = mix(key, stride);
				const uint32_t bit = 1u << attribute.buffer;
				if (buffer[0] && !(buffers & bit)) {
					const bool one = attribute.per_instance || !stride;
					const uint64_t begin = one ? 0 : (uint64_t)range.first * stride;
					const uint64_t whole = buffer[1] + 1ull;
					const uint64_t wanted = one ? std::max<uint64_t>((uint64_t)instances * stride, 16) : (uint64_t)range.count * stride;
					g_read_from[attribute.buffer] = buffer[0];
					if (begin < whole) {
						const uint32_t given = (uint32_t)std::min(whole - begin, wanted);
						if (streamed(buffer[0]))
							fixed.push_back({ attribute.buffer, (uint32_t)begin, given });
						else
							sources.push_back({ buffer[0] + (uint32_t)begin, given });
					}
				}
				buffers |= bit;
				break;
			}
	}
	if (g_kept.size() > ENTRIES_MOST) {
		std::erase_if(g_kept, [](const auto &item) { return !item.second.parts; });
		g_erased++;
	}
	const auto [found, fresh] = g_kept.try_emplace(key);
	Kept &kept = found->second;
	if (fresh) {
		kept.same = kept.changed = 0;
		kept.contents = 0;
		kept.parts = kept.leaving = 0;
		kept.used = 0;
		kept.retry = 0;
		kept.round = 0;
	}
	if (kept.parts) {
		const bool check = kept.checked + FRAMES_PER_CHECK <= frame;
		if (hash_sources(kept.sources, false) == kept.sampled &&
			(!check || hash_sources(kept.sources, true) == kept.contents)) {
			if (check)
				kept.checked = frame;
			use(kept, frame);
			if (kept.sources.empty())
				remember(known, kept, registers, attributes, inputs, range, instances);
			streams = &kept.streams;
			return true;
		}
		// Its old copy may be waiting to be drawn, so it stays till its part is emptied.
		kept.parts = 0;
		kept.same = 0;
		kept.changed = std::min<uint32_t>(kept.changed + 1, SAME_DOUBLES);
	}
	const uint64_t contents = hash_sources(sources, true);
	if (kept.round == gpu_upload_round() && kept.contents == contents) {
		kept.used = frame;
		g_vertex_totals.kept++;
		streams = &kept.streams;
		return true;
	}
	const bool waits = !fixed.empty() && kept.retry > frame;
	// What isn't here yet is drawn from its last copy: it was in the picture, and would be gone till the disk has it.
	const bool same_as_last = !fixed.empty() && kept.contents == contents;
	if (waits && !streamed_quick()) {
		streams = &kept.streams;
		return same_as_last && draw_leaving(kept, frame);
	}
	bool later = false;
	for (const Fixed &item : fixed)
		later |= streamed_later(g_read_from[item.buffer] + item.begin, item.bytes);
	if (later) {
		streams = &kept.streams;
		return same_as_last && draw_leaving(kept, frame);
	}
	kept.leaving = 0;
	for (const Fixed &item : fixed) {
		const uint32_t read = streamed_read(item.buffer, g_read_from[item.buffer] + item.begin, item.bytes);
		if (!read)
			return false;
		g_read_from[item.buffer] = read - item.begin;
	}
	// A model drawn for its shadow, its reflection and itself is the same in all three, and another in the next frame.
	kept.same = kept.contents == contents ? kept.same + (kept.used != frame) : 0;
	kept.contents = contents;
	kept.used = frame;
	g_vertex_totals.copied++;
	g_vertex_totals.from_file += !fixed.empty();
	if (!waits && (kept.same >= SAME_TIMES << kept.changed || (!fixed.empty() && sources.empty()) || large_first(sources, kept))) {
		// Emptying a part takes entries out of the table, but never this one, which is in none.
		g_take = take_kept;
		g_parts_taken = 0;
		const bool made = copy_streams(registers, attributes, inputs, range, instances, kept.streams);
		g_take = gpu_upload_take;
		if (made) {
			streamed_done();
			kept.parts = g_parts_taken;
			kept.counted = g_read_count;
			kept.bytes = 0;
			for (uint32_t i = 0; i < kept.streams.count; i++)
				kept.bytes += kept.streams.streams[i].bytes;
			for (uint64_t left = kept.parts; left; left &= left - 1)
				g_parts[std::countr_zero(left)].read += kept.bytes;
			if (!fixed.empty())
				for (uint32_t i = 0; i < kept.streams.count; i++) {
					const auto &stream = kept.streams.streams[i];
					for (uint64_t left = kept.parts; left; left &= left - 1) {
						const uint32_t index = std::countr_zero(left);
						if (stream.address - xsdk_gpu_address(g_parts[index].words) < g_parts[index].bytes)
							watch(index, stream.address, stream.bytes);
					}
				}
			kept.sources = sources;
			kept.sampled = hash_sources(sources, false);
			// Spread, so they aren't all compared in one frame.
			kept.checked = frame - key % FRAMES_PER_CHECK;
			kept.round = 0;
			streams = &kept.streams;
			return true;
		}
		kept.same = 0;
		// Copied for this frame then, as those after will be for a while.
		if (!fixed.empty())
			kept.retry = frame + (streamed_quick() ? QUICK_RETRY_FRAMES : NO_MEMORY_FRAMES);
	}
	const uint64_t round = gpu_upload_round();
	const bool made = copy_streams(registers, attributes, inputs, range, instances, kept.streams);
	kept.round = made && round == gpu_upload_round() ? round : 0;
	streams = &kept.streams;
	streamed_done();
	return made;
}
