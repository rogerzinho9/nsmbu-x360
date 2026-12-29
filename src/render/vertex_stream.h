// A draw's vertices for the GPU: the guest's buffers copied as they are where Xenos can fetch their formats, and turned
// into floats where it can't.
#ifndef X360_VERTEX_STREAM_H
#define X360_VERTEX_STREAM_H

#include <cstdint>
#include <vector>

#include "gpu_upload.h"
#include "shader_cache.h"

struct VertexAttribute {
	uint8_t semantic, buffer;
	bool per_instance;
	uint8_t endian;
	// GX2AttribFormat, and the instances each element lasts.
	uint32_t format, divisor;
	uint32_t offset;
	// 0 to 3 for a component, 4 for 0, 5 for 1.
	uint8_t selects[4];
};

struct VertexRange {
	uint32_t first, count;
};

// The fetch shader's attributes. The game's models bring fetch shaders in the GPU's own code; the
// others are the runtime's. False if there is none.
bool vertex_attributes(const uint32_t *registers, std::vector<VertexAttribute> &attributes);

struct VertexStreams {
	VertexLayout layout;
	struct {
		uint32_t address, bytes;
	} streams[VERTEX_LAYOUT_STREAMS];
	uint32_t count;
	// The stream of what a whole instance has the same, NO_STREAM if there is none; each instance's is this many bytes on.
	uint32_t per_instance, step;
};
constexpr uint32_t NO_STREAM = ~0u;

// Lays out what the shader takes, by location, and copies those vertices; the draw's first vertex is range.first's.
// Vertices that stay the same from one frame to the next are copied once and kept. False if they don't fit a frame's
// block. The streams returned are good till the next call. All the instances share them, but for the one that says so.
bool vertex_streams_make(const uint32_t *registers, const std::vector<VertexAttribute> &attributes,
	const std::vector<uint8_t> &inputs, VertexRange range, uint32_t instances, const VertexStreams *&streams);
// For the log: draws whose vertices were kept, and copied, since the last call, how many of those with some from the
// world map's file; the bytes kept now; and the parts of them given up because little was read.
struct VertexTotals {
	uint32_t kept, copied, from_file, bytes, given_up;
};
VertexTotals vertex_stream_totals();
// Frees the kept ones no draw has read for a while; sooner if memory is short. Between frames.
void vertex_stream_trim(bool memory_short);
// Gives back all that this frame hasn't drawn. Only once the GPU is done with what it was given.
void vertex_stream_empty();
// What the kept ones take.
uint32_t vertex_stream_kept_bytes();

// Room among the kept vertices for something else that stays the same, as a draw's indices; words is NULL for none.
struct KeptPlace {
	uint32_t part, generation, bytes, counted;
};
GpuUpload kept_take(uint32_t bytes, KeptPlace &place);
// Whether what was put there still is; to be asked before each draw that reads it.
bool kept_there(KeptPlace &place);
// Whether it was given up but can be drawn all the same this frame, as what would take its place isn't here yet.
bool kept_still(const KeptPlace &place);
// Has what was written there looked at again now and then, as nothing else may change it.
void kept_watch(const KeptPlace &place, uint32_t address, uint32_t bytes);
// All the words there, or some spread over them.
uint64_t kept_hash(uint32_t address, uint32_t bytes, bool all);

#endif
