// The game's shaders as Xenos programs, translated and compiled the first time a draw uses them.
#ifndef X360_SHADER_CACHE_H
#define X360_SHADER_CACHE_H

#include <cstdint>
#include <memory>
#include <vector>

#include "latte_shader.h"
#include "xsdk/shader.h"

enum : uint8_t { NO_SLOT = 0xFF };
enum { VERTEX_LAYOUT_STREAMS = 16 };

struct VertexLayout {
	std::vector<XsdkVertexElement> elements;
	uint32_t strides[VERTEX_LAYOUT_STREAMS];
};

struct ShaderProgram {
	// False for a shader that can't be done; its draws are skipped.
	bool usable;
	// A vertex shader with branches a constant decides, not made yet: it is made for the constant's values.
	bool waits;
	bool pixel;
	// Of its microcode, as the log's "shader variant" lines give it.
	uint64_t code_hash;
	LatteShader facts;
	// The pixel shader's own; a vertex shader is loaded once a layout, as its fetches are written for one.
	XsdkShader shader;
	std::vector<uint32_t> container;
	struct Laid {
		VertexLayout layout;
		XsdkShader shader;
	};
	std::vector<std::unique_ptr<Laid>> laid;
	// The float constant the uniform block starts at, and one past the last the shader reads.
	uint32_t constants, constants_end;
	struct Literal {
		uint32_t place;
		float value[4];
	};
	std::vector<Literal> literals;
	// The constants in order (latte_draw.cpp makes it at the first draw): what is copied from the game as it is, by its
	// place in facts.constants, and what is worked out first, NO_RANGE.
	struct ConstantStep {
		uint16_t first, count, range;
	};
	enum : uint16_t { NO_RANGE = 0xFFFF };
	std::vector<ConstantStep> constant_steps;
	// By unit: the texture fetch constant before a vertex shader's are moved, and a shadow sampler's weights.
	uint8_t slots[LATTE_TEXTURE_UNITS], comparisons[LATTE_TEXTURE_UNITS];
	// Loop constants for loops the shader leaves by itself.
	std::vector<uint32_t> loops;
};

// Vertex shaders' textures come after pixel shaders'.
enum { VERTEX_TEXTURE_SLOT = 16 };

ShaderProgram *shader_cache_pixel(const uint32_t *registers);
// attributes: a bit for each semantic the fetch shader gives.
ShaderProgram *shader_cache_vertex(const uint32_t *registers, const uint32_t attributes[8], uint32_t pixel_interpolators);
struct ShaderCounts {
	// compiled: those the pack lacks, each a pause.
	uint32_t made, compiled, failed;
};
ShaderCounts shader_cache_counts();
// What those made since the last call took, for the log.
void shader_cache_log_use();
// The game wrote guest memory there.
void shader_cache_invalidate(uint32_t address, uint32_t bytes);
// The vertex shader reading vertices laid out so, or NULL.
const XsdkShader *shader_cache_laid_out(ShaderProgram &vertex, const VertexLayout &layout);

#endif
