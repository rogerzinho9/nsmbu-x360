// The world map's archives. The Wii U loads all twelve at boot, 134 MB, and the map only looks them up; here what only the
// GPU reads of them stays in a file (x360_streamed_data.h), and each is loaded when the map first asks for it.
// The archive of all the map's ships and castles is left out too, as the game then loads those it shows.
// tools/memory_patches.py puts these calls in the game's code.
#ifndef X360_WORLD_CACHE_H
#define X360_WORLD_CACHE_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct Cpu;

// The boot's loading of the cache is at this entry: whether to leave it out.
bool world_cache_skips(uint32_t entry);
// Something looks up an archive by name, a guest string object: loads it if it is a world's and isn't there.
void world_cache_want(struct Cpu *c, uint32_t loader, uint32_t name, uint32_t cache_pointer);

// An archive was read and unpacked there: makes the places that name data left in the file what the game expects.
void world_cache_unpacked(uint32_t data, uint32_t bytes);

#ifdef __cplusplus
}
#endif

#endif
