// Memory for what one frame's draws read: vertices, indices. Each frame has a block, used again once the GPU is done.
#ifndef X360_GPU_UPLOAD_H
#define X360_GPU_UPLOAD_H

#include <cstdint>

struct GpuUpload {
	// NULL if there is no room. Written with 32-bit stores only, in the GPU's order, which is the CPU's.
	volatile uint32_t *words;
	uint32_t address;
};

bool gpu_upload_open();
// Good until gpu_upload_end_frame. A frame that needs more than its block waits for the GPU to finish what it has.
GpuUpload gpu_upload_take(uint32_t bytes);
void gpu_upload_end_frame();
// The most a frame took, of the block it has.
uint32_t gpu_upload_most();
// Frames ended so far; what a draw read FRAMES ago, the GPU is done with.
enum { GPU_UPLOAD_FRAMES = 3 };
uint64_t gpu_upload_frame();
// What was taken stays as it was written while this is the same.
uint64_t gpu_upload_round();

#endif
