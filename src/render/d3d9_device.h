// A Direct3D 9-style device over xsdk's GPU layer: states set at any time, applied at the next draw.
#ifndef X360_D3D9_DEVICE_H
#define X360_D3D9_DEVICE_H

#include <stdbool.h>
#include <stdint.h>

#include "d3d9_state.h"
#include "xsdk/kernel.h"
#include "xsdk/shader.h"
#include "xsdk/texture.h"

#ifdef __cplusplus
extern "C" {
#endif

enum { D3D9_TEXTURE_SLOTS = 16, D3D9_STREAMS = 4 };
enum {
	D3D9_PT_POINTLIST = 1,
	D3D9_PT_LINELIST,
	D3D9_PT_LINESTRIP,
	D3D9_PT_TRIANGLELIST,
	D3D9_PT_TRIANGLESTRIP,
	D3D9_PT_TRIANGLEFAN,
};

// Sets what the shader's own literals need, after the shaders are loaded; NULL for none.
typedef void (*D3D9ShaderReady)(void);

typedef struct {
	D3D9RenderStates states;
	// Goes up each time states are given, so who gave the last ones can tell that they still are what is set.
	uint32_t states_given;
	uint32_t width, height;
	// Colour targets drawn to at once, for whoever sets more than the one d3d9_begin_scene does.
	uint32_t targets;
	uint32_t front_buffer;
	const XsdkShader *vertex_shader, *pixel_shader;
	D3D9ShaderReady shader_ready;
	const XsdkTexture *textures[D3D9_TEXTURE_SLOTS];
	XsdkSamplerState samplers[D3D9_TEXTURE_SLOTS];
	struct {
		uint32_t address, bytes;
	} streams[D3D9_STREAMS];
	float viewport[6];
	uint32_t dirty;
	uint32_t draws;
} D3D9Device;

// Opens the GPU and a 720p display.
NTSTATUS d3d9_device_open(D3D9Device *device);
void d3d9_device_close(D3D9Device *device);

// Every BeginScene pairs with one Present. The frame starts cleared to the colour the Present before was given.
NTSTATUS d3d9_begin_scene(D3D9Device *device);
void d3d9_present(D3D9Device *device, uint32_t next_clear_argb);

void d3d9_set_render_state(D3D9Device *device, uint32_t state, uint32_t value);
void d3d9_set_render_states(D3D9Device *device, const D3D9RenderStates *states);
void d3d9_set_shaders(
	D3D9Device *device, const XsdkShader *vertex, const XsdkShader *pixel, D3D9ShaderReady shader_ready);
void d3d9_set_texture(D3D9Device *device, uint32_t slot, const XsdkTexture *texture, const XsdkSampler *sampler);
// Vertices in memory from xsdk_gpu_alloc, by GPU address, written and invalidated before the draw.
void d3d9_set_stream_source(D3D9Device *device, uint32_t stream, uint32_t address, uint32_t bytes);
void d3d9_set_viewport(
	D3D9Device *device, float x, float y, float width, float height, float min_depth, float max_depth);
// Sets what changed since the last draw; the draws below do it themselves.
void d3d9_apply(D3D9Device *device);
// For code that set the GPU's state itself, or its targets: everything is set again at the next draw.
void d3d9_invalidate_state(D3D9Device *device);
void d3d9_draw_primitive(D3D9Device *device, uint32_t primitive_type, uint32_t primitive_count);
void d3d9_draw_indexed_primitive(D3D9Device *device, uint32_t primitive_type, uint32_t index_address,
	uint32_t primitive_count, bool indices_32_bit);

#ifdef __cplusplus
}
#endif

#endif
