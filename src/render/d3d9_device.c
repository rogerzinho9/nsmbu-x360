#include "d3d9_device.h"

#include <assert.h>
#include <string.h>

#include "xsdk/log.h"
#include "xsdk/present.h"

enum {
	// Two, and one the GPU draws to while they wait for the display.
	BUFFERS = 3,
	SWAP_INTERVAL = 1,
	BEGIN_TIMEOUT_MS = 5000,
	DIRTY_DEPTH_STENCIL = 1 << 0,
	DIRTY_BLEND = 1 << 1,
	DIRTY_RASTER = 1 << 2,
	DIRTY_SHADERS = 1 << 3,
	DIRTY_TEXTURES = 1 << 4,
	DIRTY_STREAMS = 1 << 5,
	DIRTY_VIEWPORT = 1 << 6,
	// A resolve undoes the target and most of what is set with it, so each frame starts here.
	DIRTY_ALL = (1 << 7) - 1,
};

NTSTATUS d3d9_device_open(D3D9Device *device)
{
	memset(device, 0, sizeof *device);
	d3d9_states_reset(&device->states);
	NTSTATUS status = xsdk_gpu_open();
	if (!NT_SUCCESS(status)) {
		xsdk_log_write("d3d9: xsdk_gpu_open failed: 0x%08X", (unsigned)status);
		return status;
	}
	status = xsdk_present_open(XSDK_DISPLAY_720P, BUFFERS, SWAP_INTERVAL, &device->width, &device->height);
	if (!NT_SUCCESS(status)) {
		xsdk_log_write("d3d9: xsdk_present_open failed: 0x%08X", (unsigned)status);
		return status;
	}
	d3d9_set_viewport(device, 0, 0, (float)device->width, (float)device->height, 0, 1);
	return status;
}

void d3d9_device_close(D3D9Device *device)
{
	xsdk_present_close();
	const NTSTATUS status = xsdk_gpu_close();
	if (!NT_SUCCESS(status))
		xsdk_log_write("d3d9: xsdk_gpu_close failed: 0x%08X", (unsigned)status);
	memset(device, 0, sizeof *device);
}

NTSTATUS d3d9_begin_scene(D3D9Device *device)
{
	const NTSTATUS status = xsdk_present_begin(&device->front_buffer, BEGIN_TIMEOUT_MS);
	if (!NT_SUCCESS(status)) {
		xsdk_log_write("d3d9: xsdk_present_begin failed: 0x%08X", (unsigned)status);
		return status;
	}
	xsdk_gpu_set_target(device->width, device->height);
	device->targets = 1;
	device->dirty = DIRTY_ALL;
	device->draws = 0;
	return status;
}

void d3d9_present(D3D9Device *device, uint32_t next_clear_argb)
{
	xsdk_gpu_resolve(device->front_buffer, device->width, device->height, next_clear_argb);
	xsdk_present_end();
}

static uint32_t state_group(uint32_t state)
{
	switch (state) {
	case D3D9_RS_FILLMODE:
	case D3D9_RS_CULLMODE:
	case D3D9_RS_DEPTHBIAS:
	case D3D9_RS_SLOPESCALEDEPTHBIAS:
		return DIRTY_RASTER;
	case D3D9_RS_SRCBLEND:
	case D3D9_RS_DESTBLEND:
	case D3D9_RS_ALPHABLENDENABLE:
	case D3D9_RS_COLORWRITEENABLE:
	case D3D9_RS_COLORWRITEENABLE1:
	case D3D9_RS_COLORWRITEENABLE2:
	case D3D9_RS_COLORWRITEENABLE3:
	case D3D9_RS_BLENDOP:
	case D3D9_RS_SEPARATEALPHABLENDENABLE:
	case D3D9_RS_SRCBLENDALPHA:
	case D3D9_RS_DESTBLENDALPHA:
	case D3D9_RS_BLENDOPALPHA:
		return DIRTY_BLEND;
	default:
		return DIRTY_DEPTH_STENCIL;
	}
}

static void set_state(D3D9Device *device, uint32_t state, uint32_t value)
{
	if (device->states.values[state] == value)
		return;
	device->states.values[state] = value;
	device->dirty |= state_group(state);
}

void d3d9_set_render_state(D3D9Device *device, uint32_t state, uint32_t value)
{
	assert(state < D3D9_RS_COUNT);
	device->states_given++;
	set_state(device, state, value);
}

void d3d9_set_render_states(D3D9Device *device, const D3D9RenderStates *states)
{
	device->states_given++;
	for (uint32_t state = 0; state < D3D9_RS_COUNT; state++)
		set_state(device, state, states->values[state]);
}

void d3d9_set_shaders(
	D3D9Device *device, const XsdkShader *vertex, const XsdkShader *pixel, D3D9ShaderReady shader_ready)
{
	device->vertex_shader = vertex;
	device->pixel_shader = pixel;
	device->shader_ready = shader_ready;
	device->dirty |= DIRTY_SHADERS;
}

void d3d9_set_texture(D3D9Device *device, uint32_t slot, const XsdkTexture *texture, const XsdkSampler *sampler)
{
	assert(slot < D3D9_TEXTURE_SLOTS);
	device->textures[slot] = texture;
	if (texture)
		xsdk_texture_sampler_state(&device->samplers[slot], sampler);
	device->dirty |= DIRTY_TEXTURES;
}

void d3d9_set_stream_source(D3D9Device *device, uint32_t stream, uint32_t address, uint32_t bytes)
{
	assert(stream < D3D9_STREAMS);
	device->streams[stream].address = address;
	device->streams[stream].bytes = bytes;
	device->dirty |= DIRTY_STREAMS;
}

void d3d9_set_viewport(
	D3D9Device *device, float x, float y, float width, float height, float min_depth, float max_depth)
{
	const float viewport[6] = { x, y, width, height, min_depth, max_depth };
	memcpy(device->viewport, viewport, sizeof viewport);
	device->dirty |= DIRTY_VIEWPORT;
}

void d3d9_invalidate_state(D3D9Device *device)
{
	device->dirty = DIRTY_ALL;
}

static void apply_states(const D3D9Device *device)
{
	if (device->dirty & DIRTY_DEPTH_STENCIL) {
		XsdkDepthStencil setting;
		XsdkDepthStencilState state;
		d3d9_states_depth_stencil(&device->states, &setting);
		xsdk_gpu_depth_stencil_state(&state, &setting);
		xsdk_gpu_set_depth_stencil(&state);
	}
	if (device->dirty & DIRTY_BLEND) {
		XsdkBlendState states[XSDK_COLOR_TARGETS];
		for (uint32_t target = 0; target < device->targets; target++) {
			XsdkBlend setting;
			d3d9_states_blend(&device->states, target, &setting);
			xsdk_gpu_blend_state(&states[target], &setting);
		}
		xsdk_gpu_set_blends(states, device->targets);
	}
	if (device->dirty & DIRTY_RASTER) {
		XsdkRaster setting;
		XsdkRasterState state;
		d3d9_states_raster(&device->states, &setting);
		xsdk_gpu_raster_state(&state, &setting);
		xsdk_gpu_set_raster(&state);
	}
}

void d3d9_apply(D3D9Device *device)
{
	assert(device->vertex_shader && device->pixel_shader);
	apply_states(device);
	if (device->dirty & DIRTY_VIEWPORT) {
		const float *const v = device->viewport;
		xsdk_gpu_set_viewport(v[0], v[1], v[2], v[3], v[4], v[5]);
	}
	if (device->dirty & DIRTY_SHADERS) {
		xsdk_gpu_set_shaders(device->vertex_shader, device->pixel_shader);
		if (device->shader_ready)
			device->shader_ready();
	}
	if (device->dirty & DIRTY_TEXTURES)
		for (uint32_t slot = 0; slot < D3D9_TEXTURE_SLOTS; slot++)
			if (device->textures[slot])
				xsdk_gpu_set_texture(slot, device->textures[slot], &device->samplers[slot]);
	if (device->dirty & DIRTY_STREAMS)
		for (uint32_t stream = 0; stream < D3D9_STREAMS; stream++)
			if (device->streams[stream].bytes)
				xsdk_gpu_set_vertices(stream, device->streams[stream].address, device->streams[stream].bytes);
	device->dirty = 0;
	device->draws++;
}

static uint32_t vertex_count(uint32_t primitive_type, uint32_t primitives, uint32_t *xenos_type)
{
	switch (primitive_type) {
	case D3D9_PT_POINTLIST:
		*xenos_type = XSDK_PRIMITIVE_POINT_LIST;
		return primitives;
	case D3D9_PT_LINELIST:
		*xenos_type = XSDK_PRIMITIVE_LINE_LIST;
		return primitives * 2;
	case D3D9_PT_LINESTRIP:
		*xenos_type = XSDK_PRIMITIVE_LINE_STRIP;
		return primitives + 1;
	case D3D9_PT_TRIANGLESTRIP:
		*xenos_type = XSDK_PRIMITIVE_TRIANGLE_STRIP;
		return primitives + 2;
	case D3D9_PT_TRIANGLEFAN:
		*xenos_type = XSDK_PRIMITIVE_TRIANGLE_FAN;
		return primitives + 2;
	default:
		assert(primitive_type == D3D9_PT_TRIANGLELIST);
		*xenos_type = XSDK_PRIMITIVE_TRIANGLE_LIST;
		return primitives * 3;
	}
}

void d3d9_draw_primitive(D3D9Device *device, uint32_t primitive_type, uint32_t primitive_count)
{
	if (!primitive_count)
		return;
	uint32_t xenos_type;
	const uint32_t vertices = vertex_count(primitive_type, primitive_count, &xenos_type);
	d3d9_apply(device);
	xsdk_gpu_draw(xenos_type, vertices);
}

void d3d9_draw_indexed_primitive(D3D9Device *device, uint32_t primitive_type, uint32_t index_address,
	uint32_t primitive_count, bool indices_32_bit)
{
	if (!primitive_count)
		return;
	uint32_t xenos_type;
	const uint32_t indices = vertex_count(primitive_type, primitive_count, &xenos_type);
	d3d9_apply(device);
	xsdk_gpu_draw_indexed(xenos_type, index_address, indices, indices_32_bit);
}
