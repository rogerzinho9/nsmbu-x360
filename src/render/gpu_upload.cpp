#include "gpu_upload.h"

#include "core/runtime.h"
#include "debug_panel.h"
#include "xsdk/gpu.h"

namespace {

constexpr uint32_t BLOCK_BYTES = 4 << 20;
constexpr uint32_t TIMEOUT_MS = 2000;
// The vertex cache's line, so a block's parts share none.
constexpr uint32_t ALIGNMENT = 32;
// Commands go to the GPU several times a frame. X360 Mobile keeps the pages the GPU has read and loses some of what is
// written to them right after (the end of a frame didn't show), so what follows such a time starts on a page of its own.
constexpr uint32_t PAGE_BYTES = 65536;

struct Block {
	volatile uint32_t *words;
	uint32_t address, fence;
	bool fenced;
};

Block g_blocks[GPU_UPLOAD_FRAMES];
uint32_t g_used, g_kicks, g_most;
uint64_t g_frame, g_round = 1;

void wait(uint32_t fence)
{
	const DebugTimer timer(g_debug_gpu_waits);
	if (!NT_SUCCESS(xsdk_gpu_wait(fence, TIMEOUT_MS)))
		LOG("[x360] the GPU didn't finish in %u ms", (unsigned)TIMEOUT_MS);
}

}

bool gpu_upload_open()
{
	for (Block &block : g_blocks) {
		block.words = xsdk_gpu_alloc(BLOCK_BYTES);
		if (!block.words)
			return false;
		block.address = xsdk_gpu_address(block.words);
	}
	return true;
}

GpuUpload gpu_upload_take(uint32_t bytes)
{
	const uint32_t size = (bytes + ALIGNMENT - 1) & ~(ALIGNMENT - 1);
	if (size > BLOCK_BYTES)
		return {};
	Block &block = g_blocks[g_frame % GPU_UPLOAD_FRAMES];
	XsdkGpuStats stats;
	xsdk_gpu_stats(&stats);
	if (stats.kicks != g_kicks) {
		g_kicks = stats.kicks;
		// Not in a frame of many draws, which would run out of room.
		if (g_used < BLOCK_BYTES / 2)
			g_used = (g_used + PAGE_BYTES - 1) & ~(PAGE_BYTES - 1);
	}
	if (g_used + size > BLOCK_BYTES) {
		wait(xsdk_gpu_fence());
		g_used = 0;
		g_round++;
	}
	const GpuUpload taken = { block.words + g_used / 4, block.address + g_used };
	g_used += size;
	g_most = g_used > g_most ? g_used : g_most;
	return taken;
}

void gpu_upload_end_frame()
{
	Block &ended = g_blocks[g_frame % GPU_UPLOAD_FRAMES];
	ended.fence = xsdk_gpu_fence();
	ended.fenced = true;
	Block &next = g_blocks[++g_frame % GPU_UPLOAD_FRAMES];
	if (next.fenced)
		wait(next.fence);
	g_used = 0;
	g_round++;
}

uint32_t gpu_upload_most() { return g_most; }

uint64_t gpu_upload_frame() { return g_frame; }

uint64_t gpu_upload_round() { return g_round; }
