#include "gpu_pool.h"

#include <algorithm>
#include <bit>
#include <vector>

#include "guest_memory.h"
#include "xsdk/gpu.h"

namespace {

constexpr uint32_t PAGE_BYTES = 64 << 10, BLOCK_BYTES = 4 << 10, BLOCKS = PAGE_BYTES / BLOCK_BYTES;
// Larger ones leave too little of a page for others.
constexpr uint32_t LARGEST_BYTES = 48 << 10;

struct Page {
	volatile uint32_t *words;
	// A bit for each block that is taken.
	uint32_t taken;
};
std::vector<Page> g_pages;

uint32_t blocks(uint32_t bytes) { return (bytes + BLOCK_BYTES - 1) / BLOCK_BYTES; }

// The first run of this many free blocks, or BLOCKS.
uint32_t find_run(uint32_t taken, uint32_t count)
{
	const uint32_t run = (1u << count) - 1;
	for (uint32_t first = 0; first + count <= BLOCKS; first++)
		if (!(taken & run << first))
			return first;
	return BLOCKS;
}

volatile uint32_t *allocate(uint32_t bytes)
{
	volatile uint32_t *const words = xsdk_gpu_alloc(bytes);
	return words || !guest_memory_make_room() ? words : xsdk_gpu_alloc(bytes);
}

volatile uint32_t *take(uint32_t bytes)
{
	const uint32_t count = blocks(bytes), run = (1u << count) - 1;
	for (Page &page : g_pages) {
		const uint32_t first = find_run(page.taken, count);
		if (first == BLOCKS)
			continue;
		page.taken |= run << first;
		return page.words + first * BLOCK_BYTES / 4;
	}
	volatile uint32_t *const words = allocate(PAGE_BYTES);
	if (words)
		g_pages.push_back({ words, run });
	return words;
}

}

NTSTATUS gpu_pool_attach(XsdkTexture &texture)
{
	volatile uint32_t *const texels =
		texture.size_bytes <= LARGEST_BYTES ? take(texture.size_bytes) : allocate(texture.size_bytes);
	if (!texels)
		return STATUS_NO_MEMORY;
	xsdk_texture_attach(&texture, texels);
	return STATUS_SUCCESS;
}

void gpu_pool_free(XsdkTexture &texture)
{
	if (texture.texels && texture.size_bytes <= LARGEST_BYTES) {
		const uint32_t place = (uint32_t)(uintptr_t)texture.texels;
		const auto page = std::find_if(g_pages.begin(), g_pages.end(),
			[&](const Page &item) { return place - (uint32_t)(uintptr_t)item.words < PAGE_BYTES; });
		if (page != g_pages.end()) {
			page->taken &= ~(((1u << blocks(texture.size_bytes)) - 1) << (place - (uint32_t)(uintptr_t)page->words) / BLOCK_BYTES);
			if (!page->taken) {
				xsdk_gpu_free(page->words);
				g_pages.erase(page);
			}
		}
		texture = {};
		return;
	}
	xsdk_texture_free(&texture);
}

uint32_t gpu_pool_bytes() { return (uint32_t)g_pages.size() * PAGE_BYTES; }

uint32_t gpu_pool_used()
{
	uint32_t used = 0;
	for (const Page &page : g_pages)
		used += (uint32_t)std::popcount(page.taken) * BLOCK_BYTES;
	return used;
}
