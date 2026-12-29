#include "render_targets.h"
#include "latte_draw.h"
#include "debug_panel.h"

#include <algorithm>
#include <cstring>
#include <memory>
#include <unordered_map>
#include <vector>

#include "cafe_shaders.h"
#include "core/runtime.h"
#include "gpu_pool.h"
#include "gpu_upload.h"
#include "guest_memory.h"
#include "gx2/gx2.h"
#include "latte_texture.h"
#include "texture_cache.h"
#include "xsdk/present.h"

namespace {

enum : uint32_t {
	CB_COLOR0_BASE = 0xA010,
	CB_COLOR0_SIZE = 0xA018,
	CB_COLOR0_INFO = 0xA028,
	CB_COLOR0_TILE = 0xA030,
	CB_COLOR0_FRAG = 0xA038,
	DB_DEPTH_SIZE = 0xA000,
	DB_DEPTH_BASE = 0xA003,
	DB_DEPTH_INFO = 0xA004,
	// The runtime keeps a depth buffer's width and height here.
	DB_HTILE_DATA_BASE = 0xA005,
	// A macro-tiled surface's swizzle is in these bits of its address.
	ADDRESS_MASK = ~0x7FFu,
	CORNERS = 4,
	WORDS_PER_CORNER = 7,
	// Where the scene's colours and depth end; smaller buffers go past it, so the scene stays in eDRAM meanwhile.
	SCENE_COLOR_AND_DEPTH = 2 * 13 * 36,
	X360_SCENE_WIDTH = 1024,
	X360_SCENE_HEIGHT = 576,
};

D3D9Device *g_device;
// By address: a frame puts several buffers in the same place, one after another. The one there now comes first.
std::unordered_map<uint32_t, std::vector<std::unique_ptr<RenderSurface>>> g_surfaces;
uint32_t g_made;
RenderSurface *g_colors[XSDK_COLOR_TARGETS];
RenderSurface *g_depth;
bool g_active;
XsdkColorTarget g_targets[XSDK_COLOR_TARGETS];
uint32_t g_target_count, g_depth_tile;
uint32_t g_frame;
// The last buffers asked for that eDRAM had no room for, by target.
RenderSurface *g_left_out[XSDK_COLOR_TARGETS], *g_depth_left_out;
// The depth's picture is in eDRAM; it waits for a draw that reads it.
bool g_depth_filled;
// Pictures still in eDRAM from the passes before, by the tiles they take: no draw since has written there.
struct Resident {
	RenderSurface *surface;
	uint32_t tile, end;
};
std::vector<Resident> g_residents;
uint32_t g_width, g_height, g_drawn_width, g_drawn_height;
XsdkShader g_quad, g_fill, g_copy, g_copy_depth;

bool load(XsdkShader &shader, const XsdkBuiltShader &built)
{
	return NT_SUCCESS(xsdk_shader_load(&shader, built.container, built.container_bytes));
}

uint32_t target_format(uint32_t gx2_format, uint32_t &texture_format)
{
	switch (gx2_format & 0x3F) {
	case 0x19:
		texture_format = XSDK_FORMAT_A2B10G10R10;
		return XSDK_TARGET_2_10_10_10;
	case 0x16:
	case 0x1F:
	case 0x20:
		// Floats of 7 bits and 3 of exponent, and 2 bits of alpha: the wider formats take twice the eDRAM, more than a
		// 720p picture and its depth leave.
		texture_format = XSDK_FORMAT_R16G16B16A16F;
		return XSDK_TARGET_2_10_10_10_FLOAT;
	case 0x0F:
	case 0x10:
		texture_format = XSDK_FORMAT_R16G16F;
		return XSDK_TARGET_16_16_FLOAT;
	case 0x0E:
	case 0x05:
	case 0x06:
		texture_format = XSDK_FORMAT_R32F;
		return XSDK_TARGET_32_FLOAT;
	default:
		texture_format = XSDK_FORMAT_R8G8B8A8;
		return XSDK_TARGET_8_8_8_8;
	}
}

void forget_resident(const RenderSurface *surface)
{
	std::erase_if(g_residents, [&](const Resident &resident) { return resident.surface == surface; });
}

const Resident *resident(const RenderSurface *surface)
{
	const auto found = std::find_if(g_residents.begin(), g_residents.end(),
		[&](const Resident &item) { return item.surface == surface; });
	return found == g_residents.end() ? nullptr : &*found;
}

void state_changed()
{
	d3d9_invalidate_state(g_device);
	latte_constants_lost();
}

// A rectangle over the whole target: value in every corner, or the texture's corners.
void draw_quad(const XsdkShader &pixel, const XsdkBuiltShader &built, float z, const float *value)
{
	const GpuUpload vertices = gpu_upload_take(CORNERS * WORDS_PER_CORNER * 4);
	for (uint32_t i = 0; i < CORNERS; i++) {
		const float right = (float)(i & 1), down = (float)(i >> 1);
		float corner[WORDS_PER_CORNER] = { right * 2 - 1, 1 - down * 2, z, right, down, 0, 0 };
		if (value)
			memcpy(&corner[3], value, 4 * sizeof(float));
		uint32_t words[WORDS_PER_CORNER];
		memcpy(words, corner, sizeof words);
		for (uint32_t word = 0; word < WORDS_PER_CORNER; word++)
			vertices.words[i * WORDS_PER_CORNER + word] = words[word];
	}
	xsdk_gpu_invalidate(vertices.address, CORNERS * WORDS_PER_CORNER * 4);
	XsdkRaster raster = {};
	raster.cull = XSDK_CULL_NONE;
	XsdkRasterState raster_state;
	xsdk_gpu_raster_state(&raster_state, &raster);
	xsdk_gpu_set_raster(&raster_state);
	xsdk_gpu_set_viewport(0, 0, (float)g_drawn_width, (float)g_drawn_height, 0, 1);
	xsdk_gpu_set_scissor(0, 0, g_drawn_width, g_drawn_height);
	xsdk_gpu_set_shaders(&g_quad, &pixel);
	xsdk_built_shader_set_literals(&quad_vert);
	xsdk_built_shader_set_literals(&built);
	xsdk_gpu_set_vertices(0, vertices.address, CORNERS * WORDS_PER_CORNER * 4);
	xsdk_gpu_draw(XSDK_PRIMITIVE_TRIANGLE_STRIP, CORNERS);
	state_changed();
}

// Writes only colour target `target`, or none for -1.
void write_only(int target)
{
	XsdkBlendState states[XSDK_COLOR_TARGETS];
	for (int i = 0; i < XSDK_COLOR_TARGETS; i++) {
		XsdkBlend blend = {};
		blend.color_source = blend.alpha_source = XSDK_BLEND_ONE;
		blend.write_mask = i == target ? XSDK_WRITE_ALL : 0;
		xsdk_gpu_blend_state(&states[i], &blend);
	}
	xsdk_gpu_set_blends(states, XSDK_COLOR_TARGETS);
}

void set_depth_writes(bool on, uint32_t stencil)
{
	XsdkDepthStencil setting = {};
	setting.depth_test = setting.depth_write = on;
	setting.depth_compare = XSDK_COMPARE_ALWAYS;
	setting.stencil_test = on;
	setting.stencil_compare = XSDK_COMPARE_ALWAYS;
	setting.stencil_fail = setting.stencil_depth_fail = setting.stencil_pass = XSDK_STENCIL_REPLACE;
	setting.stencil_reference = (uint8_t)stencil;
	setting.stencil_read_mask = setting.stencil_write_mask = 0xFF;
	XsdkDepthStencilState state;
	xsdk_gpu_depth_stencil_state(&state, &setting);
	xsdk_gpu_set_depth_stencil(&state);
}

void bind_whole(const XsdkTexture &texture, uint32_t filter)
{
	XsdkSampler sampler = {};
	sampler.mag_filter = sampler.min_filter = filter;
	sampler.address_u = sampler.address_v = sampler.address_w = XSDK_ADDRESS_CLAMP;
	XsdkSamplerState state;
	xsdk_texture_sampler_state(&state, &sampler);
	xsdk_gpu_set_texture(0, &texture, &state);
}

// A draw needs the picture the frame before left.
void asked(RenderSurface &surface)
{
	if (!surface.lost)
		return;
	LOG("[x360] buffer %08X, %ux%u, is read once left: kept from now on", surface.address, surface.width, surface.height);
	surface.lost = false;
	surface.carried = true;
}

uint32_t memory_bytes(const RenderSurface &surface)
{
	LatteTextureFormat format;
	return surface.width * surface.height * (latte_texture_format(surface.format, format) ? format.block_bytes : 4);
}

// Draws what the game's memory has as the buffer's picture. The common tileset starts so: its CPU loads the tiles, and
// the GPU draws only the moving ones, each frame, over them.
bool draw_memory(RenderSurface &surface)
{
	constexpr uint32_t RGBA8 = 0x1A, HARDWARE = 0x3F, TILE_MODE_2D_FIRST = 4;
	if (!surface.from_memory)
		return false;
	if (!surface.pitch || (surface.format & HARDWARE) != RGBA8) {
		surface.from_memory = false;
		return false;
	}
	LatteTextureInfo info = {};
	info.address = surface.address;
	info.width = surface.width;
	info.height = surface.height;
	info.pitch = surface.pitch;
	info.slices = info.levels = 1;
	info.format = RGBA8;
	info.dimension = LATTE_DIMENSION_2D;
	info.tile_mode = surface.tile_mode;
	info.swizzle = surface.tile_mode >= TILE_MODE_2D_FIRST ? surface.swizzle : 0;
	for (uint32_t i = 0; i < 4; i++)
		info.selects[i] = i;
	XsdkTexture texture;
	const bool loaded = texture_cache_load(info, texture);
	LOG("[x360] buffer %08X, %ux%u, starts as the game's memory has it: %s", surface.address, surface.width, surface.height,
		loaded ? "drawn" : "NOT DONE");
	// Tried again the next time its picture is brought back.
	if (!loaded)
		return false;
	surface.from_memory = false;
	bind_whole(texture, XSDK_FILTER_LINEAR);
	draw_quad(g_copy, copy_frag, 0.5f, nullptr);
	// The frames after draw over it.
	surface.carried = true;
	return true;
}

// Puts the buffer's picture into eDRAM, where it was just given a place.
void fill_in(RenderSurface &surface, int slot)
{
	if (!surface.cleared)
		asked(surface);
	if (surface.depth) {
		write_only(-1);
		// The stencil isn't kept: the texture gives back only the depth.
		set_depth_writes(true, surface.cleared ? surface.clear_stencil : 0);
		if (surface.stored && !surface.cleared) {
			bind_whole(surface.texture, XSDK_FILTER_POINT);
			draw_quad(g_copy_depth, copy_depth_frag, 0.5f, nullptr);
		} else {
			draw_quad(g_fill, fill_frag, surface.cleared ? surface.clear[0] : 1.0f, surface.clear);
		}
	} else {
		write_only(slot);
		set_depth_writes(false, 0);
		if (surface.cleared)
			surface.from_memory = false;
		if (draw_memory(surface)) {
			// All there is to do.
		} else if (surface.stored && !surface.cleared) {
			bind_whole(surface.texture, XSDK_FILTER_POINT);
			draw_quad(g_copy, copy_frag, 0.5f, nullptr);
		} else {
			draw_quad(g_fill, fill_frag, 0.5f, surface.clear);
		}
	}
	surface.dirty = surface.dirty || surface.cleared || !surface.stored;
	surface.cleared = false;
}

// The console has a third of the fill rate this game's passes were made for, and 10 MB of eDRAM: at 1024x576 a scene's
// two colour buffers and depth fit it together, and at 1280x720 they don't.
void drawn_size(uint32_t width, uint32_t height, uint32_t &drawn_width, uint32_t &drawn_height)
{
	drawn_width = width;
	drawn_height = height;
	if (width == 1280 && height == 720) {
		drawn_width = X360_SCENE_WIDTH;
		drawn_height = X360_SCENE_HEIGHT;
	} else if (width == 2048 && height == 512) {
		// The common tileset, 32 texels a tile then, which is what the screen shows. It is drawn in the middle of the
		// scene, and at this size has room in eDRAM besides it.
		drawn_width = 1024;
		drawn_height = 256;
	}
}

void leave()
{
	g_active = false;
	memset(g_colors, 0, sizeof g_colors);
	memset(g_left_out, 0, sizeof g_left_out);
	g_depth = g_depth_left_out = nullptr;
}

// The CPU may write where a buffer is: the start of a new picture of it, or a texture of the next course.
void look_at_memory(RenderSurface &surface)
{
	if (!texture_cache_written(surface.address, surface.writes))
		return;
	const uint64_t contents = texture_cache_sample(surface.address, memory_bytes(surface));
	if (contents == surface.contents)
		return;
	surface.contents = contents;
	if (targets_slot(&surface) >= 0)
		leave();
	forget_resident(&surface);
	surface.stored = surface.cleared = surface.dirty = surface.lost = false;
	surface.recipe = 0;
	surface.from_memory = contents && !surface.depth;
}

// eDRAM's picture of the buffer goes to its texture. Leaves the targets set as they were only if it is drawn to now.
void bring_out(const Resident &item)
{
	static const float nothing[4] = {};
	RenderSurface &surface = *item.surface;
	const int slot = targets_slot(&surface);
	if (slot < 0) {
		leave();
		XsdkColorTarget target = { surface.depth ? (uint32_t)XSDK_TARGET_8_8_8_8 : surface.target_format, item.tile };
		xsdk_gpu_set_targets(surface.drawn_width, surface.drawn_height, &target, 1, item.tile);
	}
	// X360 Mobile may copy before the last draws are in the picture. The second copy finds them there.
	if (!surface.depth && slot >= 0 && !guest_memory_is_on_demand()) {
		xsdk_gpu_resolve_target((uint32_t)slot, &surface.texture, nothing);
		xsdk_gpu_set_targets(g_drawn_width, g_drawn_height, g_targets, g_target_count, g_depth_tile);
	}
	if (surface.depth)
		xsdk_gpu_resolve_depth_texture(&surface.texture);
	else
		xsdk_gpu_resolve_target(slot < 0 ? 0 : (uint32_t)slot, &surface.texture, nothing);
	// A resolve leaves the targets unset; what is in eDRAM stays.
	if (slot >= 0)
		xsdk_gpu_set_targets(g_drawn_width, g_drawn_height, g_targets, g_target_count, g_depth_tile);
	surface.stored = true;
	surface.dirty = surface.lost = false;
	state_changed();
}

// Makes room in these tiles, for all but `keep`, whose picture may be there already.
void clear_tiles(uint32_t tile, uint32_t end, const RenderSurface *keep)
{
	for (size_t i = 0; i < g_residents.size();) {
		const Resident item = g_residents[i];
		if (item.tile >= end || item.end <= tile || (item.surface == keep && item.tile == tile)) {
			i++;
			continue;
		}
		if (item.surface->dirty && !item.surface->cleared)
			bring_out(item);
		g_residents.erase(g_residents.begin() + (long)i);
	}
}

// The tiles, with room made, are the surface's: whether its picture is there.
bool take_tiles(RenderSurface *surface, uint32_t tile, uint32_t end)
{
	const Resident *const item = resident(surface);
	if (item && item->tile == tile)
		return !surface->cleared;
	forget_resident(surface);
	g_residents.push_back({ surface, tile, end });
	return false;
}

// Frees the buffers of at least so many bytes that nothing has used for this many frames.
void free_surfaces(uint32_t frames_unused, uint32_t least_bytes)
{
	for (auto &[address, place] : g_surfaces)
		std::erase_if(place, [=](const std::unique_ptr<RenderSurface> &surface) {
			if (surface->used + frames_unused > g_frame || surface->texture.size_bytes < least_bytes || targets_slot(surface.get()) >= 0)
				return false;
			if (least_bytes)
				LOG("[x360] buffer %08X, %ux%u, let go for another scene's: unused for %u frames", surface->address, surface->width, surface->height,
					g_frame - surface->used);
			forget_resident(surface.get());
			gpu_pool_free(surface->texture);
			// Nobody may go on with what was found before.
			g_made++;
			return true;
		});
}

uint32_t depth_format(uint32_t info)
{
	static const uint32_t formats[8] = { 0, 0x005, 0, 0x011, 0, 0x811, 0x80E, 0x81C };
	return formats[info & 7];
}

}

bool targets_open(D3D9Device *device)
{
	g_device = device;
	static const XsdkVertexElement layout[] = {
		{ XSDK_USAGE_POSITION, 0, XSDK_VERTEX_FLOAT3, 0, 0, {}, false },
		{ XSDK_USAGE_COLOR, 0, XSDK_VERTEX_FLOAT4, 0, 12, {}, false },
	};
	const uint32_t stride = WORDS_PER_CORNER * 4;
	xsdk_gpu_set_resolve_clears(false, false);
	return gpu_upload_open() && load(g_quad, quad_vert) && load(g_fill, fill_frag) && load(g_copy, copy_frag) &&
		load(g_copy_depth, copy_depth_frag) &&
		NT_SUCCESS(xsdk_shader_set_vertex_layout(&g_quad, layout, 2, &stride));
}

uint32_t targets_made() { return g_made; }

void targets_trim(bool memory_short)
{
	constexpr uint32_t FRAMES_UNUSED = 600, FRAMES_UNUSED_SHORT = 90, FRAMES_PER_SWEEP = 64;
	if (g_frame % FRAMES_PER_SWEEP && !memory_short)
		return;
	free_surfaces(memory_short ? FRAMES_UNUSED_SHORT : FRAMES_UNUSED, 0);
}

uint32_t targets_bytes()
{
	uint32_t bytes = 0;
	for (const auto &[address, place] : g_surfaces)
		for (const auto &surface : place)
			bytes += surface->texture.size_bytes;
	return bytes;
}

RenderSurface *targets_get(uint32_t address, uint32_t width, uint32_t height, uint32_t format, bool depth)
{
	address &= ADDRESS_MASK;
	std::vector<std::unique_ptr<RenderSurface>> &place = g_surfaces[address];
	const auto found = std::find_if(place.begin(), place.end(), [&](const auto &made) {
		return made->width == width && made->height == height && made->format == format && made->depth == depth;
	});
	if (found != place.end())
		(*found)->used = g_frame;
	if (found == place.begin() && found != place.end()) {
		look_at_memory(**found);
		return found->get();
	}
	if (!place.empty()) {
		// What the last buffer held is written over.
		RenderSurface &last = *place.front();
		if (targets_slot(&last) >= 0)
			leave();
		last.stored = last.cleared = last.dirty = last.lost = last.from_memory = false;
		forget_resident(&last);
	}
	if (found != place.end()) {
		std::rotate(place.begin(), found, found + 1);
		return place.front().get();
	}
	g_made++;
	// The scene changed, then. A course's buffers take 23 MB and the map's 12, and a scene's first frame, which makes all of
	// its own, is when memory is shortest: those of the scene before go first. A frame's other buffers are used every frame.
	constexpr uint32_t FRAMES_OTHER_SCENE = 8, LARGE_BYTES = 512 << 10;
	const bool alone = place.empty();
	free_surfaces(FRAMES_OTHER_SCENE, LARGE_BYTES);
	auto surface = std::make_unique<RenderSurface>();
	*surface = {};
	surface->address = address;
	surface->used = g_frame;
	surface->width = width;
	surface->height = height;
	surface->format = format;
	surface->depth = depth;
	texture_cache_written(address, surface->writes);
	surface->contents = texture_cache_sample(address, memory_bytes(*surface));
	// Only the first buffer of a place: another's picture is there else.
	surface->from_memory = surface->contents && alone && !depth;
	drawn_size(width, height, surface->drawn_width, surface->drawn_height);
	uint32_t texture_format = XSDK_FORMAT_D24S8;
	if (!depth)
		surface->target_format = target_format(format, texture_format);
	NTSTATUS status = xsdk_texture_init(&surface->texture, texture_format, surface->drawn_width, surface->drawn_height, 1, true);
	if (NT_SUCCESS(status)) {
		status = gpu_pool_attach(surface->texture);
		if (!NT_SUCCESS(status)) {
			texture_cache_make_room();
			status = gpu_pool_attach(surface->texture);
		}
	}
	LOG("[x360] %s buffer %08X, %ux%u, format %X: %s", depth ? "depth" : "colour", address, width, height, format,
		NT_SUCCESS(status) ? "made" : "NO MEMORY");
	if (!NT_SUCCESS(status))
		return nullptr;
	xsdk_texture_base_at_corner(&surface->texture);
	return place.insert(place.begin(), std::move(surface))->get();
}

RenderSurface *targets_color(const uint32_t *registers, uint32_t index)
{
	const uint32_t base = registers[CB_COLOR0_BASE + index];
	if (!base)
		return nullptr;
	const uint32_t size = registers[CB_COLOR0_SIZE + index], info = registers[CB_COLOR0_INFO + index];
	const uint32_t pitch = ((size & 0x3FF) + 1) * 8, rows = ((size >> 10 & 0xFFFFF) + 1) * 64 / pitch;
	static const uint32_t numbers[8] = { 0, 0x200, 0, 0, 0x100, 0x300, 0x400, 0x800 };
	const uint32_t width = registers[CB_COLOR0_TILE + index] & 0xFFFF, height = registers[CB_COLOR0_FRAG + index];
	RenderSurface *const surface = targets_get(base, width ? width : pitch, height ? height : rows,
		(info >> 2 & 0x3F) | numbers[info >> 12 & 7], false);
	if (surface) {
		surface->pitch = pitch;
		surface->tile_mode = info >> 8 & 0xF;
		surface->swizzle = base & 0x700;
	}
	return surface;
}

RenderSurface *targets_depth(const uint32_t *registers)
{
	const uint32_t base = registers[DB_DEPTH_BASE];
	if (!base)
		return nullptr;
	const uint32_t size = registers[DB_DEPTH_SIZE], sides = registers[DB_HTILE_DATA_BASE];
	const uint32_t pitch = ((size & 0x3FF) + 1) * 8, rows = ((size >> 10 & 0xFFFFF) + 1) * 64 / pitch;
	return targets_get(base, sides ? sides >> 16 : pitch, sides ? sides & 0xFFFF : rows,
		depth_format(registers[DB_DEPTH_INFO]), true);
}

RenderSurface *targets_find(uint32_t address)
{
	const auto found = g_surfaces.find(address & ADDRESS_MASK);
	if (found == g_surfaces.end() || found->second.empty())
		return nullptr;
	found->second.front()->used = g_frame;
	look_at_memory(*found->second.front());
	return found->second.front().get();
}

int targets_slot(const RenderSurface *surface)
{
	if (g_active && surface) {
		for (int i = 0; i < XSDK_COLOR_TARGETS; i++)
			if (g_colors[i] == surface)
				return i;
		if (g_depth == surface)
			return XSDK_COLOR_TARGETS;
	}
	return -1;
}

uint32_t targets_width() { return g_width; }
uint32_t targets_height() { return g_height; }
uint32_t targets_drawn_width() { return g_drawn_width; }
uint32_t targets_drawn_height() { return g_drawn_height; }
bool targets_have_depth() { return g_active && g_depth; }

void targets_use_depth()
{
	if (!g_active || !g_depth || g_depth_filled)
		return;
	g_depth_filled = true;
	if (!take_tiles(g_depth, g_depth_tile, g_depth_tile + xsdk_gpu_target_tiles(g_drawn_width, g_drawn_height))) {
		fill_in(*g_depth, XSDK_COLOR_TARGETS);
		state_changed();
	}
}

bool targets_begin(RenderSurface *const colors[XSDK_COLOR_TARGETS], RenderSurface *depth, bool whole)
{
	bool same = g_active && (!depth || depth == g_depth || depth == g_depth_left_out);
	for (uint32_t i = 0; same && i < XSDK_COLOR_TARGETS; i++)
		same = !colors[i] || colors[i] == g_colors[i] || colors[i] == g_left_out[i];
	if (same) {
		for (uint32_t i = 0; i < XSDK_COLOR_TARGETS; i++)
			if (colors[i] && colors[i] == g_colors[i]) {
				colors[i]->dirty = true;
				colors[i]->recipe = 0;
			}
		return true;
	}
	leave();
	const RenderSurface *first = depth;
	for (int i = XSDK_COLOR_TARGETS - 1; i >= 0; i--)
		if (colors[i])
			first = colors[i];
	if (!first)
		return false;
	const uint32_t width = first->width, height = first->height;
	g_debug_counts.passes++;
	latte_constants_lost();
	const uint32_t drawn_width = first->drawn_width, drawn_height = first->drawn_height;
	RenderSurface *used[XSDK_COLOR_TARGETS] = {}, *left_out[XSDK_COLOR_TARGETS] = {}, *depth_left_out = nullptr;
	if (depth && (depth->width != width || depth->height != height)) {
		static bool logged;
		if (!logged)
			LOG("[x360] a %ux%u depth buffer left out of a %ux%u pass", depth->width, depth->height, width, height);
		logged = true;
		depth_left_out = depth;
		depth = nullptr;
	}

	const uint32_t depth_tiles = xsdk_gpu_target_tiles(drawn_width, drawn_height);
	// Buffers of the scene's size have the same places in every pass, depth first. Smaller ones go to the end.
	uint32_t base = 0, colors_wanted = 0;
	for (uint32_t i = 0; i < XSDK_COLOR_TARGETS; i++)
		if (colors[i])
			colors_wanted = i + 1;
	const uint32_t small = depth_tiles * ((depth ? 1 : 0) + std::max<uint32_t>(colors_wanted, 1));
	bool reserve = 2 * depth_tiles <= XSDK_EDRAM_TILES;
	if (depth_tiles < SCENE_COLOR_AND_DEPTH / 2 && small <= XSDK_EDRAM_TILES - SCENE_COLOR_AND_DEPTH) {
		base = XSDK_EDRAM_TILES - small;
		reserve = false;
	}
	XsdkColorTarget targets[XSDK_COLOR_TARGETS] = {};
	uint32_t count = 0, tile = base + (depth || reserve ? depth_tiles : 0);
	uint32_t tiles[XSDK_COLOR_TARGETS + 1] = { tile };
	for (uint32_t i = 0; i < std::max<uint32_t>(colors_wanted, 1); i++) {
		const bool fits = colors[i] && colors[i]->width == width && colors[i]->height == height;
		// A hole, or none at all for a depth-only draw, still needs a target: one no draw writes, of the format of what
		// is there, which stays.
		targets[i] = { fits ? colors[i]->target_format : (uint32_t)XSDK_TARGET_8_8_8_8, tile };
		if (!fits)
			for (const Resident &item : g_residents)
				if (item.tile == tile && !item.surface->depth && item.surface->drawn_width == drawn_width)
					targets[i].format = item.surface->target_format;
		tile += xsdk_gpu_color_target_tiles(drawn_width, drawn_height, targets[i].format);
		tiles[i + 1] = tile;
		if (tile > XSDK_EDRAM_TILES)
			break;
		count = i + 1;
		used[i] = fits ? colors[i] : nullptr;
	}
	if (!count) {
		static bool logged;
		if (!logged)
			LOG("[x360] a %ux%u target doesn't fit eDRAM: its draws are skipped", width, height);
		logged = true;
		return false;
	}
	for (uint32_t i = 0; i < XSDK_COLOR_TARGETS; i++)
		if (colors[i] && !used[i]) {
			left_out[i] = colors[i];
			static bool logged;
			if (!logged)
				LOG("[x360] colour target %u (%ux%u) left out of a %ux%u pass", i, colors[i]->width, colors[i]->height,
					width, height);
			logged = true;
		}
	// Whatever is in the way goes to its texture while no target is set; so does a buffer that is somewhere else.
	const auto make_room = [&](RenderSurface *surface, uint32_t from, uint32_t to) {
		const Resident *const item = resident(surface);
		if (item && item->tile != from) {
			if (surface->dirty && !surface->cleared)
				bring_out(*item);
			forget_resident(surface);
		}
		clear_tiles(from, to, surface);
	};
	if (depth)
		make_room(depth, base, base + depth_tiles);
	for (uint32_t i = 0; i < count; i++)
		if (used[i])
			make_room(used[i], tiles[i], tiles[i + 1]);

	g_width = width;
	g_height = height;
	g_drawn_width = drawn_width;
	g_drawn_height = drawn_height;
	memcpy(g_colors, used, sizeof g_colors);
	memcpy(g_left_out, left_out, sizeof g_left_out);
	g_depth = depth;
	g_depth_left_out = depth_left_out;
	g_depth_filled = false;
	g_depth_tile = base;
	g_active = true;
	memcpy(g_targets, targets, sizeof g_targets);
	g_target_count = count;
	xsdk_gpu_set_targets(g_drawn_width, g_drawn_height, targets, count, base);
	g_device->targets = count;
	for (uint32_t i = 0; i < count; i++)
		if (g_colors[i]) {
			RenderSurface &surface = *g_colors[i];
			const bool there = take_tiles(&surface, tiles[i], tiles[i + 1]);
			if (whole)
				surface.cleared = surface.lost = surface.from_memory = false;
			else if (!there)
				fill_in(surface, (int)i);
			surface.dirty = true;
			surface.recipe = 0;
		}
	state_changed();
	return true;
}

void targets_clear(RenderSurface *surface, const float value[4], uint32_t stencil)
{
	surface->cleared = true;
	// The frame before's picture goes unread.
	surface->lost = false;
	memcpy(surface->clear, value, sizeof surface->clear);
	surface->clear_stencil = (uint8_t)stencil;
	const int slot = targets_slot(surface);
	if (slot == XSDK_COLOR_TARGETS && !g_depth_filled)
		targets_use_depth();
	else if (slot >= 0)
		fill_in(*surface, slot);
	if (slot >= 0)
		state_changed();
}

void targets_store(RenderSurface *surface)
{
	if (surface->cleared) {
		RenderSurface *colors[XSDK_COLOR_TARGETS] = { surface->depth ? nullptr : surface };
		targets_begin(colors, surface->depth ? surface : nullptr);
		if (surface->depth)
			targets_use_depth();
	}
	const Resident *const item = resident(surface);
	if (item && surface->dirty)
		bring_out(*item);
	else if (surface->lost)
		asked(*surface);
	// Drawing to it and reading its texture don't mix: the next draw sets the targets again.
	if (targets_slot(surface) >= 0)
		leave();
}

void targets_copy(RenderSurface *from, RenderSurface *to)
{
	if (from == to || from->depth != to->depth)
		return;
	targets_store(from);
	leave();
	to->cleared = false;
	RenderSurface *colors[XSDK_COLOR_TARGETS] = { to->depth ? nullptr : to };
	if (!targets_begin(colors, to->depth ? to : nullptr, true))
		return;
	bind_whole(from->texture, XSDK_FILTER_POINT);
	if (to->depth) {
		targets_use_depth();
		write_only(-1);
		set_depth_writes(true, 0);
		draw_quad(g_copy_depth, copy_depth_frag, 0.5f, nullptr);
	} else {
		write_only(0);
		set_depth_writes(false, 0);
		draw_quad(g_copy, copy_frag, 0.5f, nullptr);
	}
	to->dirty = true;
}

namespace {

bool alike(const RenderSurface *from, const RenderSurface *to)
{
	return from != to && resident(from) && from->dirty && targets_slot(to) < 0 && !from->depth && !to->depth && !from->cleared &&
		from->drawn_width == to->drawn_width && from->drawn_height == to->drawn_height &&
		from->target_format == to->target_format;
}

}

bool targets_hand_over(RenderSurface *from, RenderSurface *to)
{
	if (!alike(from, to))
		return false;
	if (to->copies_frame != g_frame) {
		// Whether anything reads it is known only of a copy each frame makes.
		if (to->copies_frame + 1 != g_frame)
			to->copies_read = ~0u;
		to->copies_frame = g_frame;
		to->copies = 0;
	}
	const uint32_t bit = 1u << std::min<uint32_t>(to->copies++, 31);
	forget_resident(to);
	to->cleared = to->dirty = to->lost = false;
	to->recipe = 0;
	to->stored = true;
	if (!(to->copies_read & bit))
		return true;
	to->copies_read &= ~bit;
	bring_out(*resident(from));
	std::swap(from->texture, to->texture);
	// Its own texture is old now.
	from->dirty = true;
	return true;
}

void targets_copy_read(RenderSurface *surface)
{
	if (surface->copies && surface->copies_frame + 1 >= g_frame)
		surface->copies_read |= 1u << std::min<uint32_t>(surface->copies - 1, 31);
	surface->recipe_reads |= 1u << surface->recipe_draw;
}

void targets_forget(RenderSurface *surface)
{
	if (targets_slot(surface) >= 0)
		leave();
	forget_resident(surface);
	surface->stored = surface->cleared = surface->dirty = surface->lost = surface->from_memory = false;
	surface->recipe = 0;
}

bool targets_rename(RenderSurface *from, RenderSurface *to)
{
	if (!alike(from, to))
		return false;
	if (from->carried)
		bring_out(*resident(from));
	else
		from->lost = true;
	from->dirty = false;
	forget_resident(to);
	for (Resident &item : g_residents)
		if (item.surface == from)
			item.surface = to;
	to->stored = to->dirty = true;
	to->cleared = to->lost = false;
	to->recipe = 0;
	leave();
	return true;
}

void targets_present(RenderSurface *shown)
{
	if (shown)
		targets_store(shown);
	// The screen's picture takes all of eDRAM. What is left there goes, but for what the next frame is known to read.
	for (const Resident item : std::vector<Resident>(g_residents)) {
		if (!item.surface->dirty)
			continue;
		if (item.surface->cleared)
			continue;
		const bool every_frame = item.surface->depth || item.surface->left + 1 == g_frame;
		item.surface->left = (uint32_t)g_frame;
		if (item.surface->carried || item.surface->recipe || !every_frame)
			bring_out(item);
		else
			item.surface->lost = true;
		item.surface->dirty = false;
	}
	leave();
	g_residents.clear();
	if (NT_SUCCESS(d3d9_begin_scene(g_device))) {
		g_width = g_drawn_width = g_device->width;
		g_height = g_drawn_height = g_device->height;
		static const float black[4] = { 0, 0, 0, 1 };
		write_only(0);
		set_depth_writes(false, 0);
		if (shown && shown->stored) {
			bind_whole(shown->texture, XSDK_FILTER_LINEAR);
			draw_quad(g_copy, copy_frag, 0.5f, nullptr);
		} else {
			draw_quad(g_fill, fill_frag, 0.5f, black);
		}
		if (debug_panel_draw())
			d3d9_invalidate_state(g_device);
		d3d9_present(g_device, 0xFF000000);
	}
	gpu_upload_end_frame();
	g_frame++;
}
