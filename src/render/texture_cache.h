// The game's textures on the GPU, made from guest memory when a draw first reads them.
#ifndef X360_TEXTURE_CACHE_H
#define X360_TEXTURE_CACHE_H

#include <cstdint>

#include "latte_texture.h"
#include "xsdk/texture.h"

// What a draw's texture registers name, ready for xsdk_gpu_set_texture: one the game loaded, or a buffer it drew. A
// white one of the shader's dimension (LATTE_TEXTURE_*) stands in for what isn't done. It may leave eDRAM, so it goes
// before targets_begin.
XsdkTexture texture_cache_get(const uint32_t words[7], uint8_t dimension);
// The game wrote guest memory there.
void texture_cache_invalidate(uint32_t address, uint32_t bytes);

// Whether the game wrote at the place itself, in what is no more than one resource's memory, since the last call with this
// `seen`.
bool texture_cache_written(uint32_t address, uint32_t &seen);
// A few words of what the game's memory has there, as one number; 0 where there is no memory.
uint64_t texture_cache_sample(uint32_t address, uint32_t bytes);
// A texture of what the game's memory has there, for the draws of this frame.
bool texture_cache_load(const LatteTextureInfo &info, XsdkTexture &texture);

// Whether a texture of the world map's was left for a later frame since the last call: what is drawn with it waits too.
bool texture_cache_took_later();
// Whether any of the world map's was drawn since the last call.
bool texture_cache_map_drawn();

// Frees what no draw has read for a while, sooner if memory is short. Between frames, also in those that draw nothing.
void texture_cache_trim(bool memory_short);
// Frees all that this frame hasn't drawn and can be made again. Only once the GPU is done with what it was given.
void texture_cache_empty();
// At once, for memory something can't do without: textures that no frame the GPU may still be at has drawn.
void texture_cache_make_room();
// What the textures take of the GPU's memory.
uint64_t texture_cache_bytes();
// Logs what the textures take, and how much of the game's own copies was let go.
void texture_cache_log_use();

#endif
