// Runs src/render/texture_cache.cpp on the PC with a renderer that only counts: the map's textures must be made ahead, the
// castle's first, be the ones the draws then find, stay while the map is drawn, and go when it isn't or memory is short.
// usage: c++ -std=c++20 -fms-extensions -Itests/host/stubs -Iinclude -Isrc -Isrc/render -idirafter
// ../../tools/xsdk/include tests/host/map_textures_test.cpp -o T && T
#include <sys/mman.h>

#include <cstdio>
#include <set>

// The console's clock.
#define __builtin_ppc_get_timebase() 0
#include "x360_memory_map.h"

#include "../../src/render/texture_cache.cpp"

static uint64_t g_frame = 1;
static uint32_t g_free_mb = 60, g_creates, g_freed;
static bool g_ready = true;
static std::vector<uint32_t> g_order;
uint64_t g_debug_reads;

uint64_t gpu_upload_frame() { return g_frame; }
extern "C" {
bool guest_memory_has(uint32_t, uint32_t) { return true; }
bool guest_memory_give(uint32_t, uint32_t) { return true; }
void guest_memory_take(uint32_t, uint32_t) {}
bool guest_memory_taken(uint32_t, uint32_t) { return false; }
uint32_t guest_memory_returned(void) { return 0; }
uint32_t guest_memory_free_mb(void) { return g_free_mb; }
void xsdk_gpu_invalidate(uint32_t, uint32_t) {}
void xsdk_texture_swizzle(XsdkTexture *, const uint32_t *) {}
NTSTATUS xsdk_texture_init(XsdkTexture *, uint32_t, uint32_t, uint32_t, uint32_t, bool) { return 0; }
NTSTATUS xsdk_texture_init_3d(XsdkTexture *, uint32_t, uint32_t, uint32_t, uint32_t) { return 0; }
NTSTATUS xsdk_texture_init_cube(XsdkTexture *, uint32_t, uint32_t, uint32_t) { return 0; }
}
NTSTATUS gpu_pool_attach(XsdkTexture &) { return 0; }
void gpu_pool_free(XsdkTexture &) { g_freed++; }
uint32_t gpu_pool_bytes() { return 0; }
uint32_t gpu_pool_used() { return 0; }
uint32_t targets_made() { return 0; }
RenderSurface *targets_find(uint32_t) { return nullptr; }
void targets_copy_read(RenderSurface *) {}
void targets_store(RenderSurface *) {}
uint32_t streamed_read(uint32_t, uint32_t, uint32_t) { return 0x1000; }
bool streamed_ready(uint32_t, uint32_t) { return g_ready; }
void streamed_done() {}
// The map has been there for a while, and what draws need comes once this is set.
bool g_come = true;
bool streamed_opening() { return false; }
bool streamed_later(uint32_t, uint32_t) { return !g_come; }
void streamed_prepare() {}
static std::set<uint32_t> g_first;
void streamed_texture_first(uint32_t address) { g_first.insert(address); }
bool streamed_texture_was_first(uint32_t address) { return g_first.count(address); }
// Just enough of the registers: this test's words 0 and 1 are the sizes.
bool latte_texture_info(const uint32_t words[7], LatteTextureInfo &info)
{
	info = {};
	info.address = words[2] << 8;
	info.mip_address = words[3] << 8;
	info.width = info.height = words[0];
	info.slices = 1;
	info.pitch = info.width / 4;
	info.levels = 4;
	info.format = 0x33;
	info.dimension = LATTE_DIMENSION_2D;
	info.tile_mode = 4;
	for (uint32_t i = 0; i < 4; i++)
		info.selects[i] = words[4] >> (4 * i) & 7;
	return info.address;
}
bool latte_texture_format(uint32_t, LatteTextureFormat &format)
{
	format = { 0, 16, 2, true, false, 0, false };
	return true;
}
NTSTATUS latte_texture_create(const LatteTextureInfo &info, const uint8_t *, XsdkTexture &texture, uint32_t)
{
	g_creates++;
	g_order.push_back(info.address);
	texture.size_bytes = 1;
	return 0;
}

static uint32_t swapped(uint32_t value) { return __builtin_bswap32(value); }

int main()
{
	constexpr uint32_t PLACE = 0x20000000, COUNT = 40, CASTLE = 10;
	auto *const memory = (uint32_t *)mmap((void *)(uintptr_t)PLACE, 1 << 16, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
	const auto image = [](uint32_t i) { return X360_STREAMED_BASE + 0x40000 * (i + 1); };
	for (uint32_t i = 0; i < COUNT; i++) {
		uint32_t *const texture = memory + i * 0x40;
		texture[0] = swapped(0x46544558);
		texture[0x28 / 4] = swapped(image(i));
		texture[0x30 / 4] = swapped(image(i) + 0x20000);
		texture[0x34 / 4] = swapped(4);
		// Every third has a swizzle in its addresses.
		texture[0x38 / 4] = swapped(i % 3 ? 0x20000 : 0x20300);
		texture[0x8C / 4] = swapped(256);
		texture[0x94 / 4] = swapped(0x3210);
		map_texture_found(PLACE + i * 0x100, i >= COUNT - CASTLE);
	}
	const auto draw = [&](uint32_t i) {
		const uint32_t bits = i % 3 ? 0 : 0x300;
		const uint32_t words[7] = { 256, 0, (image(i) ^ bits) >> 8, (image(i) + 0x20000 ^ bits) >> 8, 0x2103 };
		texture_cache_get(words, LATTE_TEXTURE_2D);
	};
	const auto frames = [&](uint32_t count, bool map, bool memory_short) {
		for (uint32_t i = 0; i < count; i++) {
			if (map)
				draw(0);
			if (!memory_short)
				map_textures_step();
			texture_cache_trim(memory_short);
			g_frame++;
		}
	};
	bool good = true;
	const auto check = [&](const char *what, bool is) {
		if (!is)
			printf("wrong: %s (%u made, %u freed)\n", what, g_creates, g_freed);
		good &= is;
	};
	frames(50, false, false);
	check("nothing before the map", !g_creates);
	g_free_mb = 20;
	frames(20, true, false);
	check("only what is drawn while memory is little", g_creates == 1);
	g_free_mb = 30;
	g_ready = false;
	frames(20, true, false);
	check("nothing while it is read", g_creates == 1);
	g_ready = true;
	frames(30, true, false);
	check("the castle's", g_creates == 1 + CASTLE);
	for (uint32_t i = 1; i < g_order.size(); i++)
		check("the castle's first", g_order[i] >= image(COUNT - CASTLE));
	g_free_mb = 60;
	frames(60, true, false);
	check("all", g_creates == COUNT && std::set(g_order.begin(), g_order.end()).size() == COUNT);
	frames(2000, true, false);
	check("they stay", !g_freed);
	for (uint32_t i = 0; i < COUNT; i++)
		draw(i);
	check("the draws find them", g_creates == COUNT && g_ahead_drawn == COUNT - 1);
	g_frame++;
	frames(100, true, true);
	check("they go if memory is short", g_freed == COUNT - 1);
	frames(100, true, false);
	check("and don't come back while it goes on", g_creates == COUNT);
	frames(MAP_GONE_FRAMES + 2 * FRAMES_PER_SWEEP, false, false);
	check("the map is gone", g_freed == COUNT && g_textures.empty());
	frames(60, true, false);
	check("the next visit has them again", g_creates == 2 * COUNT);
	// One whose part of the file isn't here is left for later, and made once it is.
	frames(MAP_GONE_FRAMES + 2 * FRAMES_PER_SWEEP, false, false);
	g_free_mb = 20;
	const uint32_t before = g_creates;
	texture_cache_took_later();
	g_come = false;
	draw(1);
	check("it isn't made", g_creates == before && texture_cache_took_later() && !texture_cache_took_later());
	check("the map is drawn", texture_cache_map_drawn());
	g_frame++;
	g_come = true;
	draw(1);
	check("it is made", g_creates == before + 1 && !texture_cache_took_later());
	// A frame that made them for long enough leaves the rest.
	g_making_us = MAKING_MOST_US;
	draw(2);
	check("the next frame's", g_creates == before + 1 && texture_cache_took_later());
	g_frame++;
	draw(2);
	check("made then", g_creates == before + 2);
	// The next visit makes those drawn before at once, though there is little memory for others: all, by now.
	frames(MAP_GONE_FRAMES + 2 * FRAMES_PER_SWEEP, false, false);
	g_map_were_drawn = { g_order[0], g_order[1] };
	g_first.clear();
	g_making_us = 0;
	g_free_mb = DRAWN_SPARE_MB;
	const uint32_t visit = g_creates;
	frames(60, true, false);
	check("only what was drawn before", g_creates - visit >= 2 && g_creates - visit <= 3);
	// While the map loads, all it began with the last time is made, and nothing else, though none is drawn yet.
	frames(MAP_GONE_FRAMES + 2 * FRAMES_PER_SWEEP, false, false);
	g_free_mb = 60;
	g_first = { image(3) ^ 0x300, image(4), image(35) };
	const uint32_t loading = g_creates;
	map_prepare();
	frames(20, false, false);
	check("what it begins with is made while it loads", g_creates == loading + 3);
	frames(500, false, false);
	check("and stays till it is drawn", g_creates == loading + 3 && g_textures.size() == 3);
	draw(3);
	check("which finds it", g_creates == loading + 3);
	frames(3, true, false);
	check("then come the others", g_creates > loading + 3);
	map_prepare();
	frames(MAP_LOADING_FRAMES + MAP_GONE_FRAMES + 2 * FRAMES_PER_SWEEP, false, false);
	check("a map that never comes keeps nothing", g_textures.empty());
	puts(good ? "PASS" : "FAIL");
	return !good;
}
