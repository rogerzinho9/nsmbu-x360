#include "texture_cache.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "core/runtime.h"
#include "debug_panel.h"
#include "gpu_pool.h"
#include "gpu_upload.h"
#include "guest_memory.h"
#include "latte_shader.h"
#include "latte_texture.h"
#include "map_textures.h"
#include "render_targets.h"
#include "streamed_data.h"
#include "x360_prefetch.h"
#include "xsdk/gpu.h"

namespace {

constexpr uint32_t SAMPLED_WORDS = 1024;
// GX2's tile modes from here on are tiled; those before are rows.
constexpr uint32_t TILED_FIRST = 2;
// A compressed texture's guest copy is let go once this many frames have drawn it unchanged, if it is this large.
constexpr uint32_t FRAMES_TO_TAKE = 4, TAKEN_LEAST_BYTES = 16 << 10;
// How often what nothing draws is looked for, and for how long it wasn't.
constexpr uint32_t FRAMES_PER_SWEEP = 64, FRAMES_UNUSED = 600, FRAMES_UNUSED_SHORT = 8;
// How long until one there was no memory for is tried again.
constexpr uint32_t FRAMES_TO_RETRY = 30;
constexpr uint32_t TILE_ROWS = 32, BLOCK_SIDE = 4, STREAMED_ALIGNMENT = 0x2000;
// A world map's texture this large is made half the size: the picture is 1024 wide, and it is read from a slow disk.
constexpr uint32_t STREAMED_LARGE = 1024, GUEST_SWIZZLE_BITS = 0x700;
// In frames: how long after its last texture was drawn the map is taken to be gone. Till then what it drew once stays, unless
// memory is short.
constexpr uint32_t MAP_GONE_FRAMES = 300;
// Free memory that is left alone when the map's textures are made ahead: those the game has drawn before, in an earlier
// visit; then the castle's 9 MB; and then all the others.
constexpr uint32_t DRAWN_SPARE_MB = 20, CASTLE_SPARE_MB = 28, OTHERS_SPARE_MB = 44;
// How long a frame makes the map's textures for once the map is there; those left are made in the next ones.
constexpr uint64_t MAKING_MOST_US = 20000;
constexpr uint32_t STAND_IN_SIZE = 4, SOLIDS_MOST = 64;

struct Cached {
	XsdkTexture texture;
	uint32_t address, bytes;
	uint64_t contents, used;
	uint32_t frames;
	// How many of the game's writes were looked at for this one.
	uint32_t writes;
	// A few of the words of `contents`, the last frame they were compared in, and the last that compared all of them.
	uint64_t few, few_compared, all_compared;
	// Made before anything drew it, and not drawn yet.
	bool ahead;
	// taken: the guest's copy is gone, so this one can't be made again.
	bool made, taken;
	// It couldn't be made for now, as there was no memory or its file didn't answer: when to try again; 0 if it never can.
	uint64_t retry;
};

struct InfoHash {
	size_t operator()(const LatteTextureInfo &info) const
	{
		return (info.address >> 8) * 2654435761u ^ info.format * 31 ^ info.width << 16 ^ info.height ^ info.selects[3] << 8;
	}
};

std::unordered_map<LatteTextureInfo, Cached, InfoHash> g_textures;
// The last frame that drew a texture of the map's.
uint64_t g_map_drawn;
// Whether one was drawn since texture_cache_map_drawn was last asked.
bool g_map_seen;
// All that were drawn so far, by address.
std::unordered_set<uint32_t> g_map_were_drawn;
uint32_t g_made, g_ahead_made, g_ahead_drawn;
// For the log: how many times one the game may have written was compared, what that took, and those that had changed.
uint32_t g_compared, g_compared_bytes, g_changed;

// The frame the map began to load in, till it is drawn; 0 else. map_prepare is called on the game's thread.
std::atomic<bool> g_map_asked;
uint64_t g_map_loading;
constexpr uint32_t MAP_LOADING_FRAMES = 1800;
// How long a frame makes textures for while it is.
constexpr uint64_t MAKING_AHEAD_US = 9000;

bool map_there()
{
	return g_map_loading || (g_map_drawn && g_map_drawn + MAP_GONE_FRAMES > gpu_upload_frame());
}

// What registers named lately, so that the draws after needn't look it up. It stays while nothing was made, replaced or
// freed (`changes`) and, unless the texture can't change any more (`fixed`), for the frame.
struct Known {
	uint32_t words[7];
	uint32_t changes;
	uint64_t frame;
	Cached *cached;
	XsdkTexture texture;
	uint8_t dimension;
	bool fixed;
};
constexpr uint32_t KNOWN_BITS = 10;
Known g_known[1 << KNOWN_BITS];
uint32_t g_changes = 1;

// Where the game said it wrote, the last of them; and how many came before those. It says so many times a frame, so each
// texture looks for itself among them when it is drawn.
struct Written {
	uint32_t address;
	uint64_t end;
};
constexpr uint32_t WRITES_MOST = 512;
std::vector<Written> g_writes;
uint32_t g_writes_gone;

// Several times a frame it says so of all memory, whatever it wrote, if anything. Comparing every texture each time took a
// third of a course's frame, and none was ever another; so then a few of a texture's words are compared, once a frame, and
// the rest every so many frames.
constexpr uint32_t WHOLE_LEAST_BYTES = 32 << 20, FEW_WORDS = 16, FRAMES_PER_WHOLE = 8;

uint64_t sample_contents(uint32_t address, uint32_t bytes, uint32_t most = SAMPLED_WORDS);

// Whether any was on this texture since the last call for it that said no, or the last mark_seen.
bool written(Cached &cached)
{
	const uint32_t count = g_writes_gone + (uint32_t)g_writes.size();
	if (cached.writes < g_writes_gone)
		return true;
	bool whole = false;
	for (uint32_t i = cached.writes; i < count; i++) {
		const Written &write = g_writes[i - g_writes_gone];
		if (cached.address < write.end && (uint64_t)cached.address + cached.bytes > write.address) {
			if (write.end - write.address < WHOLE_LEAST_BYTES)
				return true;
			whole = true;
		}
	}
	const uint64_t frame = gpu_upload_frame();
	if (whole && cached.few_compared != frame) {
		if (cached.all_compared + FRAMES_PER_WHOLE <= frame || !guest_memory_has(cached.address, cached.bytes) ||
			sample_contents(cached.address, cached.bytes, FEW_WORDS) != cached.few)
			return true;
		cached.few_compared = frame;
	}
	cached.writes = count;
	return false;
}

void mark_seen(Cached &cached) { cached.writes = g_writes_gone + (uint32_t)g_writes.size(); }

uint32_t changes() { return g_changes + guest_memory_returned() + targets_made(); }

// Replaced ones the GPU may still read.
std::vector<std::pair<XsdkTexture, uint64_t>> g_retired;

uint32_t base_bytes(const LatteTextureInfo &info)
{
	LatteTextureFormat format;
	if (!latte_texture_format(info.format, format))
		return 0;
	const uint32_t rows = format.blocks ? (info.height + 3) / 4 : info.height;
	return info.pitch * rows * format.block_bytes * info.slices;
}

// The least the levels below the base take, from mip_address on.
uint32_t mip_bytes(const LatteTextureInfo &info)
{
	LatteTextureFormat format;
	if (!info.mip_address || !latte_texture_format(info.format, format))
		return 0;
	uint32_t bytes = 0;
	for (uint32_t level = 1; level < info.levels; level++)
		bytes += (std::max<uint32_t>(info.width >> level, 1) + 3) / 4 * ((std::max<uint32_t>(info.height >> level, 1) + 3) / 4) *
			format.block_bytes * info.slices;
	return bytes;
}

bool compressed(const LatteTextureInfo &info)
{
	LatteTextureFormat format;
	return latte_texture_format(info.format, format) && format.blocks;
}

// Lets go of the guest's copy of a texture that came with the game and only the GPU reads: compressed and tiled, which the
// game's own code never writes texel by texel.
void take_source(const LatteTextureInfo &info, Cached &cached)
{
	if (cached.taken || !cached.made || cached.bytes < TAKEN_LEAST_BYTES || info.tile_mode < TILED_FIRST || !compressed(info))
		return;
	guest_memory_take(info.address, cached.bytes);
	cached.taken = guest_memory_taken(info.address, cached.bytes);
	if (cached.taken)
		guest_memory_take(info.mip_address, mip_bytes(info));
}

// Words spread over the base level, so a texture the game wrote again is told from one it only named.
uint64_t sample_contents(uint32_t address, uint32_t bytes, uint32_t most)
{
	const uint32_t *const words = (const uint32_t *)mem::ptr(address);
	const uint32_t count = bytes / 4, step = count > most ? count / most : 1;
	uint64_t hash = 0xCBF29CE484222325ull;
	// Each is in a line of its own, as a rule.
	constexpr uint32_t AHEAD = 8;
	const uint32_t lines = step * 4 >= X360_CACHE_LINE ? 1 : X360_CACHE_LINE / 4 / step;
	for (uint32_t i = 0, n = 0; i < count; i += step, n++) {
		if (n % lines == 0)
			x360_prefetch(&words[i + AHEAD * lines * step]);
		hash = (hash ^ words[i]) * 0x100000001B3ull;
	}
	return hash;
}

void free_retired()
{
	std::erase_if(g_retired, [](std::pair<XsdkTexture, uint64_t> &item) {
		if (item.second + GPU_UPLOAD_FRAMES > gpu_upload_frame())
			return false;
		gpu_pool_free(item.first);
		return true;
	});
}

// Frees what no draw has read for this many frames, but not what the game may still draw and can't be made again.
void free_unused(uint64_t frames)
{
	const bool keep_map = frames >= FRAMES_UNUSED && map_there();
	for (auto it = g_textures.begin(); it != g_textures.end();) {
		const Cached &cached = it->second;
		const bool of_map = streamed(cached.address);
		const uint64_t limit = of_map && !keep_map ? std::min<uint64_t>(frames, MAP_GONE_FRAMES) : frames;
		const bool gone = cached.taken && !guest_memory_taken(it->first.address, cached.bytes);
		if (cached.made && (gone || !cached.taken) && !(keep_map && of_map) &&
			cached.used + (gone ? GPU_UPLOAD_FRAMES + 1 : limit) <= gpu_upload_frame()) {
			gpu_pool_free(it->second.texture);
			it = g_textures.erase(it);
			g_changes++;
		} else {
			++it;
		}
	}
}

void set_channels(const uint32_t selects[4], XsdkTexture &texture)
{
	static const uint32_t channels[8] = { XSDK_CHANNEL_RED, XSDK_CHANNEL_GREEN, XSDK_CHANNEL_BLUE, XSDK_CHANNEL_ALPHA,
		XSDK_CHANNEL_ZERO, XSDK_CHANNEL_ONE, XSDK_CHANNEL_ZERO, XSDK_CHANNEL_ZERO };
	uint32_t swizzle[4];
	for (uint32_t i = 0; i < 4; i++)
		swizzle[i] = channels[selects[i]];
	xsdk_texture_swizzle(&texture, swizzle);
}

XsdkTexture stand_in(uint8_t dimension)
{
	static XsdkTexture textures[3];
	static bool made[3];
	const uint32_t which = dimension == LATTE_TEXTURE_CUBE ? 2 : dimension == LATTE_TEXTURE_2D ? 0 : 1;
	XsdkTexture &texture = textures[which];
	if (!made[which]) {
		made[which] = true;
		if (which == 0)
			xsdk_texture_init(&texture, XSDK_FORMAT_A8R8G8B8, STAND_IN_SIZE, STAND_IN_SIZE, 1, true);
		else if (which == 1)
			xsdk_texture_init_3d(&texture, XSDK_FORMAT_A8R8G8B8, STAND_IN_SIZE, STAND_IN_SIZE, 1);
		else
			xsdk_texture_init_cube(&texture, XSDK_FORMAT_A8R8G8B8, STAND_IN_SIZE, 1);
		if (NT_SUCCESS(gpu_pool_attach(texture))) {
			for (uint32_t i = 0; i < texture.size_bytes / 4; i++)
				texture.texels[i] = 0xFFFFFFFF;
			xsdk_gpu_invalidate(texture.address, texture.size_bytes);
		}
	}
	return texture;
}

// A small texture of one colour, for a picture that was only cleared; false for a colour 8 bits don't hold.
bool solid(const float value[4], XsdkTexture &texture)
{
	static std::unordered_map<uint32_t, XsdkTexture> made;
	uint32_t argb = 0;
	for (uint32_t i = 0; i < 4; i++) {
		if (!(value[i] >= 0 && value[i] <= 1))
			return false;
		argb |= (uint32_t)(value[i] * 255 + 0.5f) << (i == 3 ? 24 : 16 - 8 * i);
	}
	const auto found = made.find(argb);
	if (found != made.end()) {
		texture = found->second;
		return true;
	}
	if (made.size() >= SOLIDS_MOST)
		return false;
	xsdk_texture_init(&texture, XSDK_FORMAT_A8R8G8B8, STAND_IN_SIZE, STAND_IN_SIZE, 1, true);
	if (!NT_SUCCESS(gpu_pool_attach(texture)))
		return false;
	for (uint32_t i = 0; i < texture.size_bytes / 4; i++)
		texture.texels[i] = argb;
	xsdk_gpu_invalidate(texture.address, texture.size_bytes);
	made.emplace(argb, texture);
	return true;
}

// What of the file one of the map's textures is made from.
struct FilePart {
	uint32_t first, address, bytes;
};
FilePart file_part(const LatteTextureInfo &info)
{
	// Its smaller levels come right after the first in the file. A level is made of whole tiles of 32 rows, and all the
	// smaller ones take no more than the first.
	LatteTextureInfo whole = info;
	whole.height = (info.height + TILE_ROWS * BLOCK_SIDE - 1) & ~(TILE_ROWS * BLOCK_SIDE - 1);
	const uint32_t first = info.dimension == LATTE_DIMENSION_2D && info.levels > 1 && streamed(info.mip_address) &&
		std::max(info.width, info.height) >= STREAMED_LARGE;
	return { first, first ? info.mip_address & ~GUEST_SWIZZLE_BITS : info.address,
		base_bytes(whole) * (first ? 1 : 2) + STREAMED_ALIGNMENT };
}

// Whether what is drawn with one of the map's textures waits for a later frame: the file's part isn't here yet, or this
// frame made enough of them.
uint64_t g_making_frame, g_making_us;
bool g_took_later;
bool make_later(const LatteTextureInfo &info)
{
	if (!streamed(info.address))
		return false;
	const FilePart part = file_part(info);
	return streamed_later(part.address, part.bytes) || (!streamed_opening() && g_making_frame == gpu_upload_frame() && g_making_us >= MAKING_MOST_US);
}

struct MakingTimer {
	std::chrono::steady_clock::time_point began = std::chrono::steady_clock::now();
	~MakingTimer()
	{
		if (g_making_frame != gpu_upload_frame())
			g_making_us = 0;
		g_making_frame = gpu_upload_frame();
		g_making_us += (uint64_t)std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - began).count();
	}
};

// An allocation failed: the guest's copies go now, and not a few frames on, but for the ones the texture being made is read
// from. A scene's first frame makes all of its textures, with both copies of each there until then.
void take_sources(const LatteTextureInfo *making)
{
	const uint32_t before = guest_memory_free_mb();
	for (auto &[info, cached] : g_textures)
		if (!making || (info.address != making->address && (!info.mip_address || info.mip_address != making->mip_address)))
			take_source(info, cached);
	static uint32_t logged;
	if (logged++ < 30)
		LOG("[x360] no memory: textures' first copies let go, %u MB free, then %u", before, guest_memory_free_mb());
}

bool make(const LatteTextureInfo &info, Cached &cached)
{
	const MakingTimer timer;
	g_made++;
	const uint8_t *guest = (const uint8_t *)mem::ptr(0);
	uint32_t first = 0;
	// From the start, as running out of memory on the way may leave by an exception.
	cached.retry = gpu_upload_frame() + FRAMES_TO_RETRY;
	if (streamed(info.address)) {
		const FilePart part = file_part(info);
		first = part.first;
		uint32_t read;
		{
			const DebugTimer timer(g_debug_reads);
			read = streamed_read(STREAMED_TEXTURE, part.address, part.bytes);
		}
		if (!read)
			return false;
		guest = (const uint8_t *)(uintptr_t)(read - part.address);
	}
	NTSTATUS status = latte_texture_create(info, guest, cached.texture, first);
	if (status == STATUS_NO_MEMORY) {
		free_unused(GPU_UPLOAD_FRAMES + 1);
		take_sources(&info);
		status = latte_texture_create(info, guest, cached.texture, first);
	}
	streamed_done();
	if (status != STATUS_NO_MEMORY)
		cached.retry = 0;
	if (NT_SUCCESS(status)) {
		constexpr uint32_t LARGE_BYTES = 4 << 20;
		if (cached.texture.size_bytes >= LARGE_BYTES)
			LOG("[x360] texture %08X takes %u KB: %ux%ux%u, format %X, %u levels", info.address, cached.texture.size_bytes >> 10,
				info.width, info.height, info.slices, info.format, info.levels);
		return true;
	}
	static uint32_t logged;
	if (logged++ < 30)
		LOG("[x360] texture %08X can't be made (0x%08X): %ux%ux%u, format %X, dimension %u, tiling %u", info.address,
			(unsigned)status, info.width, info.height, info.slices, info.format, info.dimension, info.tile_mode);
	return false;
}

}

XsdkTexture texture_cache_get(const uint32_t words[7], uint8_t dimension)
{
	const uint64_t frame = gpu_upload_frame();
	Known &known = g_known[(words[2] * 2654435761u ^ words[4] * 0x9E3779B1u) >> (32 - KNOWN_BITS)];
	if (known.changes == changes() && known.dimension == dimension && !memcmp(known.words, words, sizeof known.words) &&
		(known.fixed || ((known.frame == frame || known.cached->frames > FRAMES_TO_TAKE) && !written(*known.cached)))) {
		known.cached->used = frame;
		if (streamed(known.cached->address)) {
			g_map_drawn = frame;
			g_map_seen = true;
		}
		return known.texture;
	}
	LatteTextureInfo info;
	if (!latte_texture_info(words, info))
		return stand_in(dimension);
	RenderSurface *const surface = targets_find(info.address);
	if (surface) {
		targets_copy_read(surface);
		if (dimension == LATTE_TEXTURE_2D && (surface->stored || surface->cleared || surface->dirty)) {
			XsdkTexture texture;
			if (surface->cleared && !surface->depth && solid(surface->clear, texture)) {
				set_channels(info.selects, texture);
				return texture;
			}
			targets_store(surface);
			texture = surface->texture;
			set_channels(info.selects, texture);
			return texture;
		}
	}
	// One copy serves every order of its channels.
	uint32_t selects[4];
	const bool blocks = compressed(info);
	if (blocks) {
		memcpy(selects, info.selects, sizeof selects);
		for (uint32_t i = 0; i < 4; i++)
			info.selects[i] = i;
	}
	const auto result = [&](Cached &cached) {
		if (!cached.made) {
			// One of the map's that will be there soon: the white one would only be seen as a pale piece that blinks.
			g_took_later |= cached.retry && streamed(info.address);
			return stand_in(dimension);
		}
		XsdkTexture texture = cached.texture;
		if (blocks)
			set_channels(selects, texture);
		// A buffer here may be drawn to next.
		if (surface)
			return texture;
		memcpy(known.words, words, sizeof known.words);
		known.dimension = dimension;
		known.changes = changes();
		known.frame = frame;
		known.cached = &cached;
		known.texture = texture;
		known.fixed = cached.taken || streamed(info.address);
		return texture;
	};
	auto old = g_textures.find(info);
	if (old != g_textures.end() && old->second.taken) {
		if (guest_memory_taken(info.address, old->second.bytes)) {
			old->second.used = gpu_upload_frame();
			return result(old->second);
		}
		// Its block was freed, and something else is there now.
		g_retired.emplace_back(old->second.texture, gpu_upload_frame());
		g_textures.erase(old);
		old = g_textures.end();
		g_changes++;
	}
	if (info.address < X360_LOW_HEAPS_BASE && !guest_memory_has(info.address, base_bytes(info))) {
		// A place for buffers to draw to where none is, as nothing was drawn or there was no memory for it.
		static const float nothing[4] = {};
		XsdkTexture texture;
		return dimension == LATTE_TEXTURE_2D && solid(nothing, texture) ? texture : stand_in(dimension);
	}
	if (!guest_memory_give(info.address, base_bytes(info)) || (info.mip_address && !guest_memory_give(info.mip_address, 1))) {
		static uint32_t logged;
		if (logged++ < 30)
			LOG("[x360] texture %08X (mips %08X) has no memory: %ux%u, format %X, tiling %u", info.address, info.mip_address, info.width, info.height,
				info.format, info.tile_mode);
		return stand_in(dimension);
	}
	if (streamed(info.address)) {
		g_map_drawn = frame;
		g_map_loading = 0;
		g_map_seen = true;
		if ((old == g_textures.end() || (!old->second.made && old->second.retry && old->second.retry <= frame)) && make_later(info)) {
			g_took_later = true;
			return stand_in(dimension);
		}
	}
	const auto [found, fresh] = g_textures.try_emplace(info);
	Cached &cached = found->second;
	if (streamed(info.address) && (fresh || cached.ahead))
	{
		g_map_were_drawn.insert(info.address);
		streamed_texture_first(info.address);
	}
	g_ahead_drawn += !fresh && cached.ahead;
	cached.ahead = false;
	if (fresh) {
		cached = {};
		cached.address = info.address;
		cached.bytes = base_bytes(info);
		cached.contents = streamed(info.address) ? 0 : sample_contents(info.address, cached.bytes);
		cached.few = streamed(info.address) ? 0 : sample_contents(info.address, cached.bytes, FEW_WORDS);
		// Spread, so they aren't all compared in one frame.
		cached.all_compared = frame + (info.address >> 12) % FRAMES_PER_WHOLE;
		cached.made = make(info, cached);
	} else if (!streamed(info.address) && written(cached)) {
		const uint64_t contents = sample_contents(info.address, cached.bytes);
		cached.few = sample_contents(info.address, cached.bytes, FEW_WORDS);
		cached.few_compared = cached.all_compared = frame;
		g_compared++;
		g_compared_bytes += std::min(cached.bytes, SAMPLED_WORDS * 4);
		if (contents != cached.contents) {
			g_changed++;
			if (cached.made)
				g_retired.emplace_back(cached.texture, gpu_upload_frame());
			g_changes++;
			cached.contents = contents;
			cached.frames = 0;
			// So that making room for the new one doesn't free the old one twice.
			cached.made = false;
			cached.made = make(info, cached);
		}
	}
	if (!cached.made && cached.retry && cached.retry <= frame)
		cached.made = make(info, cached);
	mark_seen(cached);
	if (cached.used != gpu_upload_frame() && ++cached.frames > FRAMES_TO_TAKE)
		take_source(info, cached);
	cached.used = gpu_upload_frame();
	return result(cached);
}

namespace {

struct MapTexture {
	uint32_t place;
	bool castle;
};
std::mutex g_map_mutex;
// The castle's first.
std::vector<MapTexture> g_map_textures;
size_t g_map_next;
// Which are gone through now: those the last visit began with, those drawn before, the castle's, all.
enum MapPass { BEGINNING, WERE_DRAWN, CASTLES, ALL, PASSES } g_map_pass;

// The registers the game names a texture of a .bfres's with, as GX2SetPixelTexture makes them; false until it has them.
bool map_texture_info(uint32_t place, LatteTextureInfo &info)
{
	enum : uint32_t { FTEX = 0x46544558, IMAGE = 0x28, LEVELS = 0x30, TILE_MODE = 0x34, SWIZZLE = 0x38, REGISTERS = 0x8C, BYTES = 0xC0 };
	if (!guest_memory_has(place, BYTES) || ld32(place) != FTEX || !ld32(place + REGISTERS))
		return false;
	uint32_t image = ld32(place + IMAGE), levels = ld32(place + LEVELS);
	if (!levels)
		levels = image;
	const uint32_t swizzle = ld32(place + SWIZZLE), tiled_levels = swizzle >> 16 & 0xFF;
	constexpr uint32_t MACRO_TILED_FIRST = 4;
	if (ld32(place + TILE_MODE) >= MACRO_TILED_FIRST) {
		image ^= tiled_levels > 0 ? swizzle & 0xFFFF : 0;
		levels ^= tiled_levels > 1 ? swizzle & 0xFFFF : 0;
	}
	const uint32_t words[7] = { ld32(place + REGISTERS), ld32(place + REGISTERS + 4), image >> 8, levels >> 8,
		ld32(place + REGISTERS + 8), ld32(place + REGISTERS + 12), ld32(place + REGISTERS + 16) };
	// Only compressed ones have one entry for every order of their channels.
	if (!latte_texture_info(words, info) || !streamed(info.address) || !compressed(info))
		return false;
	for (uint32_t i = 0; i < 4; i++)
		info.selects[i] = i;
	return true;
}

}

void map_texture_found(uint32_t texture, bool first)
{
	const std::lock_guard<std::mutex> lock(g_map_mutex);
	std::erase_if(g_map_textures, [&](const MapTexture &item) { return item.place == texture; });
	const auto end = std::find_if(g_map_textures.begin(), g_map_textures.end(), [](const MapTexture &item) { return !item.castle; });
	g_map_textures.insert(first ? end : g_map_textures.end(), { texture, first });
	g_map_next = 0;
	g_map_pass = BEGINNING;
}

void map_textures_step()
{
	static uint32_t made_before, free_mb;
	static uint64_t looked;
	const uint64_t frame = gpu_upload_frame();
	const bool busy = g_made != made_before;
	made_before = g_made;
	const std::lock_guard<std::mutex> lock(g_map_mutex);
	if (g_map_asked.exchange(false)) {
		g_map_loading = std::max<uint64_t>(frame, 1);
		g_map_next = 0;
		g_map_pass = BEGINNING;
	}
	if (g_map_loading && g_map_loading + MAP_LOADING_FRAMES <= frame)
		g_map_loading = 0;
	if (!map_there()) {
		g_map_next = 0;
		g_map_pass = BEGINNING;
		return;
	}
	// A frame that made some of its own had enough to do.
	const bool loading = g_map_loading;
	if ((busy && !loading) || g_map_pass == PASSES)
		return;
	constexpr uint32_t FRAMES_PER_LOOK = 8;
	if (looked + FRAMES_PER_LOOK <= frame || looked > frame) {
		looked = frame;
		free_mb = guest_memory_free_mb();
		// Its archives come one after the other.
		if (loading && g_map_pass != BEGINNING) {
			g_map_next = 0;
			g_map_pass = BEGINNING;
		}
	}
	if (loading && g_map_pass != BEGINNING)
		return;
	const uint64_t making = g_making_frame == frame ? g_making_us : 0;
	// Those that are there already take no time.
	for (;;) {
		if (g_map_next >= g_map_textures.size()) {
			g_map_next = 0;
			g_map_pass = (MapPass)(g_map_pass + 1);
			if (g_map_pass == PASSES || loading)
				return;
		}
		const MapTexture item = g_map_textures[g_map_next];
		LatteTextureInfo info;
		if ((g_map_pass == CASTLES && !item.castle) || !map_texture_info(item.place, info) ||
			(g_map_pass == BEGINNING && !streamed_texture_was_first(info.address)) ||
			(g_map_pass == WERE_DRAWN && !g_map_were_drawn.contains(info.address)) || g_textures.contains(info)) {
			g_map_next++;
			continue;
		}
		if (free_mb < (g_map_pass <= WERE_DRAWN ? DRAWN_SPARE_MB : g_map_pass == CASTLES ? CASTLE_SPARE_MB : OTHERS_SPARE_MB))
			return;
		const FilePart part = file_part(info);
		if (!streamed_ready(part.address, part.bytes))
			return;
		g_map_next++;
		Cached cached = {};
		cached.address = info.address;
		cached.bytes = base_bytes(info);
		cached.used = frame;
		cached.made = cached.ahead = make(info, cached);
		if (cached.made) {
			g_ahead_made++;
			g_textures.emplace(info, cached);
		}
		made_before = g_made;
		if (!loading || (g_making_frame == frame ? g_making_us : 0) - making >= MAKING_AHEAD_US)
			return;
		free_mb = guest_memory_free_mb();
	}
}

bool texture_cache_took_later() { return std::exchange(g_took_later, false); }
bool texture_cache_map_drawn() { return std::exchange(g_map_seen, false); }
void map_prepare(void)
{
	streamed_prepare();
	g_map_asked = true;
}

void texture_cache_make_room()
{
	free_unused(GPU_UPLOAD_FRAMES + 1);
	take_sources(nullptr);
}

void texture_cache_trim(bool memory_short)
{
	static uint64_t swept;
	const uint64_t frame = gpu_upload_frame();
	free_retired();
	if (swept + (memory_short ? FRAMES_UNUSED_SHORT : FRAMES_PER_SWEEP) > frame)
		return;
	swept = frame;
	free_unused(memory_short ? FRAMES_UNUSED_SHORT : FRAMES_UNUSED);
}

void texture_cache_empty()
{
	for (std::pair<XsdkTexture, uint64_t> &item : g_retired)
		gpu_pool_free(item.first);
	g_retired.clear();
	for (auto it = g_textures.begin(); it != g_textures.end();) {
		Cached &cached = it->second;
		if (!cached.made || cached.taken || cached.used == gpu_upload_frame()) {
			++it;
			continue;
		}
		gpu_pool_free(cached.texture);
		it = g_textures.erase(it);
		g_changes++;
	}
}

void texture_cache_invalidate(uint32_t address, uint32_t bytes)
{
	const Written write = { address, (uint64_t)address + bytes };
	if (g_writes.size() >= WRITES_MOST) {
		g_writes.erase(g_writes.begin(), g_writes.begin() + WRITES_MOST / 2);
		g_writes_gone += WRITES_MOST / 2;
	}
	g_writes.push_back(write);
}

bool texture_cache_written(uint32_t address, uint32_t &seen)
{
	constexpr uint64_t RESOURCE_MOST = 32 << 20;
	const uint32_t first = std::max(seen, g_writes_gone);
	seen = g_writes_gone + (uint32_t)g_writes.size();
	for (uint32_t i = first; i < seen; i++) {
		const Written &write = g_writes[i - g_writes_gone];
		if (write.address <= address && address < write.end && write.end - write.address <= RESOURCE_MOST)
			return true;
	}
	return false;
}

uint64_t texture_cache_sample(uint32_t address, uint32_t bytes)
{
	return bytes && guest_memory_has(address, bytes) ? sample_contents(address, bytes) : 0;
}

bool texture_cache_load(const LatteTextureInfo &info, XsdkTexture &texture)
{
	const uint8_t *const guest = (const uint8_t *)mem::ptr(0);
	if (!guest_memory_has(info.address, base_bytes(info)))
		return false;
	NTSTATUS status = latte_texture_create(info, guest, texture);
	if (status == STATUS_NO_MEMORY) {
		free_unused(GPU_UPLOAD_FRAMES + 1);
		status = latte_texture_create(info, guest, texture);
	}
	if (!NT_SUCCESS(status))
		return false;
	g_retired.emplace_back(texture, gpu_upload_frame());
	return true;
}

uint64_t texture_cache_bytes()
{
	uint64_t bytes = 0;
	for (const auto &[info, cached] : g_textures)
		if (cached.made)
			bytes += cached.texture.size_bytes;
	return bytes;
}

void texture_cache_log_use()
{
	uint32_t gpu = 0, kinds[4] = {}, counts[4] = {};
	for (const auto &[info, cached] : g_textures) {
		if (!cached.made)
			continue;
		gpu += cached.texture.size_bytes;
		const uint32_t kind = cached.taken ? 0 : !compressed(info) || info.tile_mode < TILED_FIRST ? 1
			: cached.bytes < TAKEN_LEAST_BYTES												 ? 2
																							 : 3;
		kinds[kind] += cached.bytes;
		counts[kind]++;
	}
	LOG("[x360] textures: %u KB for the GPU; the game's own copies: %u let go (%u KB), %u not compressed (%u KB), %u small (%u KB), "
		"%u drawn too little (%u KB)", gpu >> 10, counts[0], kinds[0] >> 10, counts[1], kinds[1] >> 10, counts[2], kinds[2] >> 10,
		counts[3], kinds[3] >> 10);
	if (g_ahead_made || g_ahead_drawn)
		LOG("[x360] map textures: %u made ahead, %u of those made ahead drawn; %u of %u looked at", g_ahead_made, g_ahead_drawn,
			(unsigned)g_map_next, (unsigned)g_map_textures.size());
	g_ahead_made = g_ahead_drawn = 0;
	uint32_t whole = 0;
	for (const Written &write : g_writes)
		whole += write.end - write.address > 32u << 20;
	LOG("[x360] textures compared: %u times, %u KB of words, %u had changed; %u writes, %u of the last %u of all memory", g_compared,
		g_compared_bytes >> 10, g_changed, g_writes_gone + (uint32_t)g_writes.size(), whole, (uint32_t)g_writes.size());
	g_compared = g_compared_bytes = g_changed = 0;
	LOG("[x360] small textures share %u KB, of which they have %u KB", gpu_pool_bytes() >> 10, gpu_pool_used() >> 10);
}
