// The runtime's renderer on this project's D3D9 device: what nsmbu-recomp's Metal and Vulkan backends are on a PC.
// One screen is shown, the TV's.
#include <malloc.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <new>
#include <stdexcept>
#include <string>
#include <thread>

#include "core/runtime.h"
#include "d3d9_device.h"
#include "debug_panel.h"
#include "file_reads.h"
#include "gfx/renderer.h"
#include "gx2/gx2.h"
#include "latte_draw.h"
#include "latte_texture.h"
#include "map_textures.h"
#include "render_idle.h"
#include "render_targets.h"
#include "shader_cache.h"
#include "fault_log.h"
#include "guest_memory.h"
#include "host_room.h"
#include "gpu_upload.h"
#include "shader_pack.h"
#include "streamed_data.h"
#include "streamed_data_host.h"
#include "texture_cache.h"
#include "vertex_stream.h"
#include "xsdk/gpu.h"

namespace {

constexpr uint32_t kScanGamePad = 4;
// tools/make_shader_pack.py's.
constexpr const char *kShaderPack = "game:\\shaders.bin";
constexpr uint64_t kFramesPerReport = 600;
// GX2_INVALIDATE_TEXTURE and GX2_INVALIDATE_SHADER.
constexpr uint32_t kInvalidateTextures = 2, kInvalidateShaders = 8;

D3D9Device g_device;
// The buffer last sent to the TV, by address: 0 before the first.
uint32_t g_shown;
std::atomic<uint64_t> g_frames{ 0 };
uint64_t g_surface_copies_skipped;
bool g_trace;
// The last picture stays on the screen (guest_memory_picture_held).
bool g_held;

// At once for a new scene: some of what it draws first is drawn only once.
bool skips()
{
	return g_held && (g_held = guest_memory_picture_held());
}

// GX2Surface, at the start of a colour buffer and a depth buffer.
enum : uint32_t {
	SURFACE_WIDTH = 4,
	SURFACE_HEIGHT = 8,
	SURFACE_FORMAT = 20,
	SURFACE_BYTES = 32,
	SURFACE_IMAGE = 36,
	// GX2ColorBuffer's, after its surface: the level drawn to.
	COLOR_BUFFER_LEVEL = 116,
	CLEAR_DEPTH = 1,
};

RenderSurface *surface_at(uint32_t buffer, uint32_t address, uint32_t level, bool depth)
{
	return targets_get(address, std::max<uint32_t>(ld32(buffer + SURFACE_WIDTH) >> level, 1),
		std::max<uint32_t>(ld32(buffer + SURFACE_HEIGHT) >> level, 1), ld32(buffer + SURFACE_FORMAT), depth);
}

LatteSurface guest_surface(uint32_t at)
{
	return { ld32(at), ld32(at + SURFACE_WIDTH), ld32(at + SURFACE_HEIGHT), std::max(ld32(at + 12), 1u),
		ld32(at + SURFACE_FORMAT), ld32(at + SURFACE_IMAGE), ld32(at + 48), ld32(at + 52) };
}

RenderSurface *color_surface(uint32_t buffer)
{
	return surface_at(buffer, gx2::color_buffer_address((const GX2::GX2ColorBuffer *)mem::ptr(buffer)),
		ld32(buffer + COLOR_BUFFER_LEVEL), false);
}

void init()
{
	guest_memory_on_short(streamed_give_back);
	// The runtime's and the renderer's own memory too: an exception here loses the frame.
	std::set_new_handler([] {
		if (!guest_memory_make_host_room())
			throw std::bad_alloc();
	});
	const NTSTATUS status = d3d9_device_open(&g_device);
	if (!NT_SUCCESS(status))
		throw std::runtime_error("d3d9_device_open failed; see the lines above");
	if (!targets_open(&g_device))
		throw std::runtime_error("no memory for the renderer's own shaders and vertices");
	debug_panel_open();
	LOG("[x360] %s: %s", kShaderPack,
		shader_pack_open(kShaderPack, streamed_host_memory) ? "the optimised shaders are used" : "not there, so shaders are made as they come");
	LOG("[x360] display %ux%u", (unsigned)g_device.width, (unsigned)g_device.height);
}

// The game's threads and the render thread do the work, and VPADRead polls the controllers.
void run_main_loop()
{
	for (;;)
		std::this_thread::sleep_for(std::chrono::seconds(1));
}

void draw(const uint32_t *registers, uint32_t primitive, uint32_t count, uint32_t index_type, uint32_t index_address,
	uint32_t base_vertex, uint32_t instances)
{
	if (skips())
		return;
	latte_draw(&g_device, registers, primitive, count, index_type, index_address, base_vertex, instances);
}

void clear_color(const uint32_t *, uint32_t color_buffer, const float rgba[4])
{
	if (skips())
		return;
	if (RenderSurface *const surface = color_surface(color_buffer)) {
		if (g_trace)
			LOG("[trace] clear %08X to %.2f %.2f %.2f %.2f", (unsigned)surface->address, rgba[0], rgba[1], rgba[2], rgba[3]);
		targets_clear(surface, rgba, 0);
	}
}

void clear_depth_stencil(const uint32_t *, uint32_t depth_buffer, float depth, uint32_t stencil, uint32_t flags)
{
	// The stencil alone isn't done: a clear writes both.
	if (skips() || !(flags & CLEAR_DEPTH))
		return;
	const float value[4] = { depth };
	if (RenderSurface *const surface = surface_at(depth_buffer, ld32(depth_buffer + SURFACE_IMAGE), 0, true))
		targets_clear(surface, value, stencil);
}

void copy_surface(
	uint32_t source, uint32_t source_level, uint32_t source_slice, uint32_t target, uint32_t level, uint32_t slice)
{
	RenderSurface *const from = targets_find(ld32(source + SURFACE_IMAGE));
	if (!from && !source_level && !source_slice && !level && !slice) {
		// The light maps are drawn from two tables the game's CPU makes as it starts, and has the GPU tile.
		const LatteSurface made = guest_surface(source), tiled = guest_surface(target);
		const uint32_t bytes = ld32(target + SURFACE_BYTES);
		if (tiled.address < X360_LOW_HEAPS_BASE)
			guest_heap_commit(tiled.address, bytes);
		if (guest_memory_give(made.address, ld32(source + SURFACE_BYTES)) && guest_memory_give(tiled.address, bytes) &&
			latte_surface_copy(made, tiled, (uint8_t *)mem::ptr(0))) {
			texture_cache_invalidate(tiled.address, bytes);
			return;
		}
	}
	if (skips() || !from || source_level || source_slice || level || slice) {
		g_surface_copies_skipped++;
		return;
	}
	if (RenderSurface *const to = surface_at(target, ld32(target + SURFACE_IMAGE), 0, from->depth))
		targets_copy(from, to);
}

void copy_to_scan(uint32_t color_buffer, uint32_t target)
{
	// There is one screen, and it is the TV's.
	if (g_trace)
		LOG("[trace] buffer %08X to screen %u", (unsigned)ld32(color_buffer + SURFACE_IMAGE), (unsigned)target);
	if (target == kScanGamePad)
		return;
	if (const RenderSurface *const surface = color_surface(color_buffer))
		g_shown = surface->address;
}

void report()
{
	const DrawTotals totals = latte_draw_totals();
	static std::chrono::steady_clock::time_point last;
	const auto now = std::chrono::steady_clock::now();
	const auto spent = std::chrono::duration_cast<std::chrono::milliseconds>(now - last).count();
	last = now;
	if (g_frames.load() > 1)
		LOG("[x360] %.1f ms a frame", (double)spent / (double)kFramesPerReport);
	LOG("[x360] frame %llu: %u draws; skipped %u without a shader, %u without a target, %u without room, %u of odd "
		"primitives, %llu surface copies",
		(unsigned long long)g_frames.load(), totals.drawn, totals.no_shader, totals.no_target, totals.no_room,
		totals.odd_primitive, (unsigned long long)g_surface_copies_skipped);
	g_surface_copies_skipped = 0;
	const VertexTotals vertices = vertex_stream_totals();
	LOG("[x360] vertices: %u draws kept, %u copied, %u of them with the map's file, %u KB kept, %u parts given up",
		vertices.kept, vertices.copied, vertices.from_file, vertices.bytes >> 10, vertices.given_up);
	texture_cache_log_use();
	streamed_log_use();
	file_reads_log_use();
	shader_cache_log_use();
	guest_memory_log_use();
	const struct mallinfo heap = mallinfo();
	LOG("[x360] buffers drawn to: %u KB; upload: %u KB at most; host heap: %u KB, %u KB of it free; faults put right: %u",
		targets_bytes() >> 10, gpu_upload_most() >> 10, (unsigned)heap.arena >> 10, (unsigned)heap.fordblks >> 10,
		fault_log_repaired());
}

void trim(bool memory_short)
{
	texture_cache_trim(memory_short);
	vertex_stream_trim(memory_short);
	streamed_end_frame(memory_short, texture_cache_map_drawn());
	targets_trim(memory_short);
	guest_memory_trimmed();
}

// Lets go of all the renderer can make again.
void let_go_of_all()
{
	constexpr uint32_t TIMEOUT_MS = 500;
	if (!NT_SUCCESS(xsdk_gpu_wait(xsdk_gpu_fence(), TIMEOUT_MS)))
		return;
	texture_cache_empty();
	latte_texture_forget_encoded();
	vertex_stream_empty();
	targets_trim(true);
}

// While the picture is held nothing is drawn, so nothing takes memory: the screen keeps the last one. The game goes on, a
// frame of its own at a time.
bool held_frame()
{
	constexpr uint32_t FRAME_MS = 16;
	if (!guest_memory_picture_held()) {
		g_held = false;
		return false;
	}
	if (!g_held) {
		g_held = true;
		// This frame was drawn whole, and is shown.
		targets_present(g_shown ? targets_find(g_shown) : nullptr);
	}
	guest_memory_short();
	let_go_of_all();
	trim(true);
	render::note_host_present();
	std::this_thread::sleep_for(std::chrono::milliseconds(FRAME_MS));
	return true;
}

void swap()
{
	// The game's next frame waits for this count. All of this one is read by now, so it needn't wait for the GPU too.
	debug_stage(STAGE_COMMANDS);
	const uint64_t frame = ++g_frames;
	if (held_frame())
		return;
	const auto begin = std::chrono::steady_clock::now();
	// The map's first frame has nothing of its file yet: it is not shown, and the next one has all it asked for.
	targets_present(g_shown ? targets_find(g_shown) : nullptr, !streamed_gather());
	debug_panel_end_frame((uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(
		std::chrono::steady_clock::now() - begin).count());
	const bool memory_short = guest_memory_short();
	if (!memory_short)
		map_textures_step();
	trim(memory_short);
	render::note_host_present();
	debug_stage(STAGE_SHOW);
	if (frame == 1 || frame % kFramesPerReport == 0)
		report();
#if X360_TRACE_FRAME
	g_trace = frame % X360_TRACE_FRAME == 0;
	latte_draw_trace(g_trace);
#endif
}

// The CPU never reads what the GPU draws.
void nothing() {}
void peek_z(const uint32_t *, uint32_t) {}
void set_frame_aspect(float) {}
bool target_aspect_factors(uint32_t, uint32_t, float &kx, float &ky)
{
	kx = ky = 1;
	return false;
}
uint64_t frames() { return g_frames.load(); }
void with_autorelease_pool(void (*fn)()) { fn(); }
void set_tv_format(uint32_t, bool) {}
void invalidate(uint32_t flags, uint32_t address, uint32_t bytes)
{
	latte_constants_changed(address, bytes);
	if (flags & kInvalidateTextures)
		texture_cache_invalidate(address, bytes);
	if (flags & kInvalidateShaders)
		shader_cache_invalidate(address, bytes);
}
void request_tv_dump(const std::string &, int) {}
float res_scale() { return 1; }
void set_res_scale(float) {}
bool off() { return false; }
void set_flag(bool) {}
bool feature_available(int) { return false; }
std::string device() { return "Xenos"; }

render::Backend make_backend()
{
	render::Backend backend{};
	backend.api = render::Api::Vulkan;
	backend.init = init;
	backend.run_main_loop = run_main_loop;
	backend.draw = draw;
	backend.clear_color = clear_color;
	backend.clear_depth_stencil = clear_depth_stencil;
	backend.copy_surface = copy_surface;
	backend.copy_to_scan = copy_to_scan;
	backend.swap = swap;
	backend.peek_z = peek_z;
	backend.set_frame_aspect = set_frame_aspect;
	backend.target_aspect_factors = target_aspect_factors;
	backend.frames_completed = frames;
	backend.with_autorelease_pool = with_autorelease_pool;
	backend.set_tv_format = set_tv_format;
	backend.invalidate = invalidate;
	backend.guest_flush = nothing;
	// The game may change its blocks after it.
	backend.wait_idle = latte_constants_lost;
	backend.ss_reset = nothing;
	backend.frame_count = frames;
	backend.request_tv_dump = request_tv_dump;
	backend.request_capture = nothing;
	backend.shutdown = [] { d3d9_device_close(&g_device); };
	backend.res_scale = res_scale;
	backend.set_res_scale = set_res_scale;
	backend.aniso = off;
	backend.set_aniso = set_flag;
	backend.fxaa = off;
	backend.set_fxaa = set_flag;
	backend.feature_available = feature_available;
	backend.device = device;
	return backend;
}

}

void x360_render_idle()
{
	if (!guest_memory_asked() || !g_frames.load())
		return;
	let_go_of_all();
	guest_memory_trimmed();
}

namespace render {
// repeat_present, write_back, on_layout_root and scene_already_filtered stay null: the runtime asks before each.
const Backend &x360_backend()
{
	static const Backend backend = make_backend();
	return backend;
}
}
