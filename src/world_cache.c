// For memmem.
#define _GNU_SOURCE 1
#include "world_cache.h"

#include <string.h>

#include "funcs.h"
#include "guest_memory.h"
#include "render/map_textures.h"
#include "x360_streamed_data.h"
#include "xsdk/log.h"

// CourseSelectCacheMgr's instance, and what is where in it.
enum { CACHE_POINTER = 0x101AC2F8, CACHE_COUNT = 0x10, CACHE_ENTRIES = 0x18, CACHE_AT = 0x6A4, CACHE_STOLEN = 0x6A8 };
enum { ENTRY_NAME = 4, STACK_BYTES = 0x100, WORLD_DIGIT = 4 };

static bool loading;

static const char *text(uint32_t string)
{
	const uint32_t at = ld32(string);
	return at ? (const char *)(uintptr_t)at : "";
}

static bool is_world(const char *name)
{
	return !strncmp(name, "CS_W", WORLD_DIGIT) && name[WORLD_DIGIT] >= '1' && name[WORLD_DIGIT] <= '9';
}

bool world_cache_skips(uint32_t entry)
{
	// "pack" is every ship and castle of the map in one archive, 33 MB; without it the game loads the ones it shows.
	const char *const name = text(entry + ENTRY_NAME);
	return !loading && (is_world(name) || !strcmp(name, "pack"));
}

static bool loaded(Cpu *c, uint32_t loader, uint32_t name)
{
	c->r[3] = loader;
	c->r[4] = name;
	f_029D29E4(c);
	return c->r[3] & 0xFF;
}

void world_cache_want(Cpu *c, uint32_t loader, uint32_t name)
{
	const uint32_t cache = ld32(CACHE_POINTER);
	if (loading || !cache || !is_world(text(name)))
		return;
	const Cpu before = *c;
	c->r[1] -= STACK_BYTES;
	if (!loaded(c, loader, name)) {
		const uint32_t count = ld32(cache + CACHE_COUNT), entries = ld32(cache + CACHE_ENTRIES);
		uint32_t found = count;
		for (uint32_t i = 0; i < count; i++) {
			const uint32_t entry = ld32(entries + i * 4), other = entry + ENTRY_NAME;
			if (!strcmp(text(other), text(name)))
				found = i;
		}
		if (found < count) {
			const uint32_t at = ld32(cache + CACHE_AT);
			const uint8_t stolen = ld8(cache + CACHE_STOLEN);
			loading = true;
			st32(cache + CACHE_AT, found);
			st8(cache + CACHE_STOLEN, 0);
			c->r[3] = cache;
			f_021B58A8(c);
			st32(cache + CACHE_AT, at);
			st8(cache + CACHE_STOLEN, stolen);
			loading = false;
			xsdk_log_write("%s: world map: %s loaded", loaded(c, loader, name) ? "PASS" : "FAIL", text(name));
			guest_memory_log_use();
		}
	}
	*c = before;
}

void world_cache_unpacked(uint32_t data, uint32_t bytes)
{
	enum { SARC = 0x53415243, SARC_BYTES = 8, SARC_LEAST = 0x20 };
	if (bytes < SARC_LEAST || ld32(data) != SARC)
		return;
	const uint32_t end = data + ld32(data + SARC_BYTES);
	if (end > data + bytes || ld32(end - 4) != X360_STREAMED_MARK)
		return;
	// The archive's list of names is at its start: the castle's are CS_W8a's and CS_W8b's.
	enum { NAMES_BYTES = 0x200, FTEX = 0x46544558, IMAGE_PLACE = 0xB0 };
	const bool castle = memmem((const void *)(uintptr_t)data, bytes < NAMES_BYTES ? bytes : NAMES_BYTES, "CS_W8", 5);
	const uint32_t count = ld32(end - 8);
	for (uint32_t i = 0; i < count; i++) {
		const uint32_t place = data + ld32(end - 8 - (count - i) * 4);
		st32(place, ld32(place) - place);
		if (place - data >= IMAGE_PLACE && ld32(place - IMAGE_PLACE) == FTEX)
			map_texture_found(place - IMAGE_PLACE, castle);
	}
}
