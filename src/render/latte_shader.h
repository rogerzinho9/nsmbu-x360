// The game's shaders: Latte (R700) microcode to SPIR-V, which xsdk's compiler turns into Xenos microcode in the title.
//
// A register stays four floats. Integers are held as the floats of their values, as Xenos has no integer ALU: a literal
// or constant that is a small integer is recognised by its bits, a denormal or a NaN as a float, and converted. DX10's
// true, all bits set, is -1.
// Semantics: nsmbu-recomp/vendor/cemu/Cafe/HW/Latte/LegacyShaderDecompiler.
#ifndef X360_LATTE_SHADER_H
#define X360_LATTE_SHADER_H

#include <cstdint>
#include <string>
#include <vector>

enum : uint8_t { LATTE_TEXTURE_2D, LATTE_TEXTURE_3D, LATTE_TEXTURE_CUBE, LATTE_TEXTURE_ARRAY };
enum : uint8_t {
	// bank is the uniform block's number, index and count its vec4s.
	LATTE_CONSTANT_BLOCK,
	// index is the register's, in this stage's half of the register file.
	LATTE_CONSTANT_REGISTER,
	// bank is the texture unit: width, height, 1 / width, 1 / height.
	LATTE_CONSTANT_TEXTURE_SIZE,
	// bank is the texture unit: 1 / slices, levels, slices, 0.
	LATTE_CONSTANT_TEXTURE_SLICES,
	// x is the alpha test's reference.
	LATTE_CONSTANT_ALPHA_REFERENCE,
	// Clip space's z becomes x * z + y * w.
	LATTE_CONSTANT_DEPTH_RANGE,
	// Four of LatteShader::bit_fields, from index * 4 on.
	LATTE_CONSTANT_BIT_FIELDS,
};
enum { LATTE_TEXTURE_UNITS = 18, LATTE_UNIFORM_BLOCKS = 16, LATTE_ALPHA_ALWAYS = 7 };

// A constant's component, and its bits as the shader reads them.
struct LatteFixedConstant {
	uint8_t kind, bank;
	uint16_t index;
	uint8_t channel;
	uint32_t bits;

	bool operator==(const LatteFixedConstant &) const = default;
};

// Bits a shader takes out of a constant with shifts and masks. Xenos has no integer operations and its floats hold 24
// bits, so the CPU does it: width bits from low on, moved to bit up, and if is_signed the top one repeated above them.
struct LatteBitField {
	uint8_t kind, bank;
	uint16_t index;
	uint8_t channel, low, width, up;
	bool is_signed;

	bool operator==(const LatteBitField &) const = default;
	// bits: the constant's, as the shader reads them.
	float value(uint32_t bits) const
	{
		uint32_t taken = bits >> low;
		if (width < 32)
			taken &= (1u << width) - 1;
		taken <<= up;
		const uint32_t end = up + width;
		if (is_signed && end < 32 && taken >> (end - 1) & 1)
			taken |= ~0u << end;
		return (float)(int32_t)taken;
	}
};

// What a shader is translated for. All of it is part of what a translation is cached by.
struct LatteShaderKey {
	bool pixel = false;
	// SX_ALPHA_TEST_CONTROL's function, for a pixel shader; LATTE_ALPHA_ALWAYS for none.
	uint8_t alpha_function = LATTE_ALPHA_ALWAYS;
	uint8_t dimensions[LATTE_TEXTURE_UNITS] = {};
	// How many vec4s each uniform block has; what a shader indexes is uploaded up to there.
	uint16_t block_sizes[LATTE_UNIFORM_BLOCKS] = {};
	// The interpolators, by semantic, that the pixel shader reads and this vertex shader has to fill with 0.
	uint32_t interpolators = 0;
	// Keeps each register in one vector: more instructions in fewer registers, for a shader that needs too many.
	bool pack = false;
	// Constants taken for these values, so the branches on them go: LatteShader::branch_constants, as a draw has them.
	std::vector<LatteFixedConstant> fixed;
};

struct LatteConstantRange {
	uint8_t kind, bank;
	uint16_t index, count, slot;
};

struct LatteShader {
	std::vector<uint32_t> spirv;
	// Where each float constant of the one uniform block, set 0 and binding LATTE_TEXTURE_UNITS, comes from.
	std::vector<LatteConstantRange> constants;
	uint32_t constant_count = 0;
	std::vector<LatteBitField> bit_fields;
	// The shader has integer operations, so constants whose bits are small integers are uploaded as their values.
	bool integers = false;
	// By location: the vertex attribute's semantic.
	std::vector<uint8_t> inputs;
	// By semantic: a pixel shader's inputs, a vertex shader's outputs.
	uint32_t interpolators = 0;
	// Texture units, set 0 and the unit's binding; shadow ones are compared.
	uint32_t textures = 0, shadow_textures = 0;
	// Units a shader takes single texels from, so they are drawn without filtering.
	uint32_t gathered_textures = 0;
	// Blocks read at an index worked out in the shader.
	uint32_t indexed_blocks = 0;
	// Constants that alone decide a branch, their bits 0. Xenos runs both sides of a vertex shader's branches.
	std::vector<LatteFixedConstant> branch_constants;
	uint32_t color_outputs = 0;
	bool kills = false, writes_depth = false, loops = false;
	// Why it failed; empty if it didn't.
	std::string error;
};

// registers are the ones GX2VertexShader or GX2PixelShader starts with, in the CPU's byte order; microcode is as the
// game has it, little-endian. False with shader.error set if the shader does something that isn't done here.
bool latte_shader_translate(
	const LatteShaderKey &key, const uint32_t *registers, const uint8_t *microcode, uint32_t bytes, LatteShader &shader);

#endif
