#include "test_scene.h"

#include <string.h>

#include "nsmbu_shaders.h"
#include "platform/pad_map.h"
#include "xsdk/gpu.h"
#include "xsdk/log.h"

enum {
	TEXTURE_SIZE = 64,
	CHECK_SIZE = 8,
	QUADS = 2,
	VERTICES_PER_QUAD = 4,
	// A buffer for each frame the GPU may still be reading, and one to write.
	FRAMES = 3,
	FENCE_TIMEOUT_MS = 1000,
	WII_A = 0x8000,
	CLEAR_ARGB = 0xFF000000,
};

typedef struct {
	float x, y, z;
	float red, green, blue, alpha;
	float u, v;
} Vertex;

enum { FRAME_BYTES = QUADS * VERTICES_PER_QUAD * sizeof(Vertex) };

static const XsdkVertexElement layout[] = {
	{ .usage = XSDK_USAGE_POSITION, .format = XSDK_VERTEX_FLOAT3, .offset_bytes = offsetof(Vertex, x) },
	{ .usage = XSDK_USAGE_COLOR, .format = XSDK_VERTEX_FLOAT4, .offset_bytes = offsetof(Vertex, red) },
	{ .usage = XSDK_USAGE_TEXCOORD, .format = XSDK_VERTEX_FLOAT2, .offset_bytes = offsetof(Vertex, u) },
};

static void set_literals(void)
{
	xsdk_built_shader_set_literals(&sprite_vert);
	xsdk_built_shader_set_literals(&sprite_frag);
}

static NTSTATUS load_shaders(XsdkShader *vertex, XsdkShader *pixel)
{
	NTSTATUS status = xsdk_shader_load(vertex, sprite_vert.container, sprite_vert.container_bytes);
	if (NT_SUCCESS(status))
		status = xsdk_shader_load(pixel, sprite_frag.container, sprite_frag.container_bytes);
	if (NT_SUCCESS(status))
		status = xsdk_shader_set_vertex_layout(
			vertex, layout, sizeof layout / sizeof layout[0], (const uint32_t[]){ sizeof(Vertex) });
	return status;
}

static NTSTATUS make_texture(XsdkTexture *texture)
{
	static uint32_t texels[TEXTURE_SIZE][TEXTURE_SIZE];
	for (uint32_t y = 0; y < TEXTURE_SIZE; y++)
		for (uint32_t x = 0; x < TEXTURE_SIZE; x++)
			texels[y][x] = (x / CHECK_SIZE + y / CHECK_SIZE) % 2 ? 0xFFFFFFFF : 0xFFB0B0B0;
	const NTSTATUS status =
		xsdk_texture_create(texture, XSDK_FORMAT_A8R8G8B8, TEXTURE_SIZE, TEXTURE_SIZE, 1, true);
	if (!NT_SUCCESS(status))
		return status;
	xsdk_texture_upload(texture, 0, texels, sizeof texels[0]);
	xsdk_gpu_invalidate(texture->address, texture->size_bytes);
	return status;
}

// A strip's corners: top left, top right, bottom left, bottom right.
static void make_quad(Vertex *vertices, float x, float y, float half_width, float half_height, const float rgba[4],
	float repeats)
{
	for (uint32_t i = 0; i < VERTICES_PER_QUAD; i++) {
		const float right = (float)(i & 1);
		const float down = (float)(i >> 1);
		vertices[i] = (Vertex){ x + (right * 2 - 1) * half_width, y + (1 - down * 2) * half_height, 0.5f, rgba[0],
			rgba[1], rgba[2], rgba[3], right * repeats, down * repeats };
	}
}

static void write_frame(volatile uint32_t *memory, bool passed, const PadMapState *pad)
{
	static const float good[4] = { 0.1f, 0.5f, 0.15f, 1.0f };
	static const float bad[4] = { 0.6f, 0.1f, 0.1f, 1.0f };
	const float square[4] = { 1.0f, 0.8f, 0.2f, pad->buttons & WII_A ? 1.0f : 0.5f };
	Vertex vertices[QUADS * VERTICES_PER_QUAD];
	make_quad(&vertices[0], 0, 0, 1, 1, passed ? good : bad, 8);
	make_quad(&vertices[VERTICES_PER_QUAD], pad->left_x * 0.8f, pad->left_y * 0.7f, 0.11f, 0.2f, square, 1);
	uint32_t words[FRAME_BYTES / 4];
	memcpy(words, vertices, sizeof words);
	// GPU memory takes volatile 32-bit stores (xsdk:docs/PITFALLS.md).
	for (uint32_t i = 0; i < FRAME_BYTES / 4; i++)
		memory[i] = words[i];
	xsdk_gpu_invalidate(xsdk_gpu_address(memory), FRAME_BYTES);
}

static void draw_quad(D3D9Device *device, uint32_t frame_address, uint32_t quad)
{
	const uint32_t bytes = VERTICES_PER_QUAD * sizeof(Vertex);
	d3d9_set_stream_source(device, 0, frame_address + quad * bytes, bytes);
	d3d9_draw_primitive(device, D3D9_PT_TRIANGLESTRIP, 2);
}

static bool run(D3D9Device *device, bool passed, volatile uint32_t *memory)
{
	uint32_t fences[FRAMES] = { 0 };
	for (uint32_t frame = 0;; frame++) {
		INPUT_STATE input = { 0 };
		PadMapState pad;
		(void)XamInputGetState(0, 0, &input);
		if (input.gamepad.buttons & INPUT_GAMEPAD_BACK)
			return true;
		pad_map(&input.gamepad, &pad);
		if (!NT_SUCCESS(d3d9_begin_scene(device)))
			return false;
		const uint32_t slot = frame % FRAMES;
		if (frame >= FRAMES && !NT_SUCCESS(xsdk_gpu_wait(fences[slot], FENCE_TIMEOUT_MS))) {
			xsdk_log_write("scene: the GPU didn't finish a frame");
			return false;
		}
		volatile uint32_t *const vertices = memory + slot * (FRAME_BYTES / 4);
		write_frame(vertices, passed, &pad);
		const uint32_t address = xsdk_gpu_address(vertices);
		d3d9_set_render_state(device, D3D9_RS_ALPHABLENDENABLE, 0);
		draw_quad(device, address, 0);
		d3d9_set_render_state(device, D3D9_RS_ALPHABLENDENABLE, 1);
		draw_quad(device, address, 1);
		d3d9_present(device, CLEAR_ARGB);
		fences[slot] = xsdk_gpu_fence();
	}
}

bool test_scene_run(D3D9Device *device, bool passed)
{
	static const XsdkSampler sampler = { .mag_filter = XSDK_FILTER_POINT, .min_filter = XSDK_FILTER_LINEAR };
	XsdkShader vertex = { .microcode = NULL };
	XsdkShader pixel = { .microcode = NULL };
	XsdkTexture texture;
	NTSTATUS status = load_shaders(&vertex, &pixel);
	if (NT_SUCCESS(status))
		status = make_texture(&texture);
	volatile uint32_t *const memory = NT_SUCCESS(status) ? xsdk_gpu_alloc(FRAMES * FRAME_BYTES) : NULL;
	// What was made is freed by the title's exit when this fails.
	if (!memory) {
		xsdk_log_write("scene: set-up failed: 0x%08X", (unsigned)status);
		return false;
	}
	d3d9_set_shaders(device, &vertex, &pixel, set_literals);
	d3d9_set_texture(device, SPRITE_FRAG_SAMPLER_0_0, &texture, &sampler);
	d3d9_set_render_state(device, D3D9_RS_ZENABLE, 0);
	d3d9_set_render_state(device, D3D9_RS_CULLMODE, D3D9_CULL_NONE);
	d3d9_set_render_state(device, D3D9_RS_SRCBLEND, D3D9_BLEND_SRCALPHA);
	d3d9_set_render_state(device, D3D9_RS_DESTBLEND, D3D9_BLEND_INVSRCALPHA);
	const bool ran = run(device, passed, memory);
	status = xsdk_gpu_wait(xsdk_gpu_fence(), FENCE_TIMEOUT_MS);
	xsdk_log_write("%s: scene drawn (0x%08X)", ran && NT_SUCCESS(status) ? "PASS" : "FAIL", (unsigned)status);
	xsdk_gpu_free(memory);
	xsdk_texture_free(&texture);
	xsdk_shader_free(&pixel);
	xsdk_shader_free(&vertex);
	return ran;
}
