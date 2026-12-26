// Memory for small textures. The kernel gives 64 KB at least, which a texture of 32x32 would have for itself: here they
// share those pages, in blocks of the 4 KB a texture's address is a multiple of.
#ifndef X360_GPU_POOL_H
#define X360_GPU_POOL_H

#include <cstdint>

#include "xsdk/texture.h"

// Memory for a texture whose layout was worked out by xsdk_texture_init and the like. STATUS_NO_MEMORY without any.
NTSTATUS gpu_pool_attach(XsdkTexture &texture);
// Gives it back and empties the texture. Only once the GPU is done with it.
void gpu_pool_free(XsdkTexture &texture);
// What the pages take, and how much of them textures have.
uint32_t gpu_pool_bytes();
uint32_t gpu_pool_used();

#endif
