// Where the guest's memory lives on the console, and what each part may take.
//
// Guest addresses are used as host addresses, so every region has to sit in the title's 4 KB-page virtual range,
// 0x00000000-0x3FFFFFFF, and below 0x30000000: from there up, X360 Mobile (Xenia) refuses NtAllocateVirtualMemory with
// STATUS_INVALID_PARAMETER. Whether the console does isn't known. MEM2 keeps its Wii U address, since the game's data is
// linked there. The others move: on the 360, 0xE0000000 and 0xF4000000 are views of physical memory.
#ifndef X360_MEMORY_MAP_H
#define X360_MEMORY_MAP_H

#include <stdint.h>

#define X360_MB(count) ((uint32_t)(count) << 20)

enum {
	// newlib's heap starts near 0x00070000 and must end before the guest's code (src/guest_memory.c caps it).
	X360_HOST_HEAP_BYTES = X360_MB(31),
	// Mallocs of 256 KB and more, which newlib maps apart: thread stacks, the dispatch table, file buffers. In a
	// course on X360 Mobile they were 13.5 MB.
	X360_HOST_MAPS_BYTES = X360_MB(24),

	// Where the game's PowerPC code sits. The recompiled code never reads it, only takes addresses in it, so it is
	// reserved and not committed: it costs nothing, and a read of it stops there and not in some other data.
	X360_GUEST_TEXT_BASE = 0x02000000,
	X360_GUEST_TEXT_BYTES = 0x00B80000,

	// The game's data, bss and default heap: 1 GB on the Wii U. These are addresses, only reserved. The game's heaps give
	// parts of it to others that use little of them, so a page gets memory when a heap hands it out
	// (src/guest_memory.c, called from what tools/memory_patches.py adds to the heaps' code).
	X360_MEM2_BASE = 0x10000000,
	// Not 512: the range may not reach 0x30000000 itself.
	X360_MEM2_BYTES = X360_MB(496),
	// The addresses right below MEM2, for heaps the game makes at boot and keeps: the world map's cache and the sounds
	// (tools/memory_patches.py). What a course is made in is what they leave of MEM2, 325 MB on the Wii U, and 1-1 takes
	// 199. Pages here get memory as MEM2's do, and count as MEM2's.
	X360_LOW_HEAPS_BYTES = X360_MB(142) + X360_MB(1) / 2,
	X360_LOW_HEAPS_BASE = X360_MEM2_BASE - X360_LOW_HEAPS_BYTES,
	X360_HEAPS_BYTES = X360_LOW_HEAPS_BYTES + X360_MEM2_BYTES,
	// The sounds' heap, as large as on the Wii U: the game loads the whole archive, 228 MB, and what doesn't fit isn't
	// heard. Only addresses, as the sounds stay in the file (src/platform/sound_stream.h). These are the title's 64 KB-page
	// virtual range, which starts here. If the kernel refuses it, that heap is one of the low ones, of
	// X360_SOUND_LOW_BYTES, enough for a course.
	X360_SOUND_BASE = 0x40000000,
	X360_SOUND_BYTES = 0x0F010000,
	X360_SOUND_LOW_BYTES = X360_MB(78) + 0x10000,
	// The game's data and bss, before its default heap; with New Super Luigi U, 4 MB more of bss.
	X360_MEM2_STATIC_BYTES = 0x00618000 + 0x1000,
	// Most of that is its film player's, two arrays one after the other: pages there get memory when something writes them.
	// On the first disc, whose default heap starts at 0x1022A000, this is heap, which gets its memory in the same way.
	X360_STATIC_IDLE_BEGIN = X360_MEM2_BASE + 0x00240000,
	X360_STATIC_IDLE_END = X360_MEM2_BASE + 0x005F0000,
#ifdef X360_MEASURE_MEMORY
	// More than the console has, for an emulator, to see how much the game asks for: cmake -DX360_MEASURE_MEMORY=ON.
	X360_MEM2_COMMIT_BYTES = X360_MEM2_BYTES,
#else
	// How much of it may have memory at once.
	X360_MEM2_COMMIT_BYTES = X360_MB(288),
#endif

	// Upstream's kRuntimeStart: guest-visible memory the runtime itself allocates.
	X360_RUNTIME_BASE = 0x04000000,
	X360_RUNTIME_BYTES = X360_MB(8),

	// The variables the game imports from system libraries, a page each. recomp.py puts them at 0xC1000000, a view of
	// physical memory here; tools/decompile.py reads this line and has it use this address.
	X360_DATA_IMPORTS_BASE = 0x04800000,
	X360_DATA_IMPORTS_BYTES = 256 << 10,

	// Each game thread's host stack, from the host heap. A guess: too small shows as a crash deep in game code.
	X360_GUEST_THREAD_STACK_BYTES = 512 << 10,

	// Upstream's kMem1 (0xF4000000 on the Wii U). The game keeps the buffers it draws to here, and the 360's are its
	// own textures (src/render/render_targets.cpp), so the addresses are mostly names: it is only
	// reserved, and what the game does write, as its heap's header, gets memory as it is touched (guest_memory_touch).
	X360_MEM1_BASE = 0x05000000,
	X360_MEM1_BYTES = X360_MB(32),
	// Upstream's kFgBucket (0xE0000000).
	X360_FG_BUCKET_BASE = X360_DATA_IMPORTS_BASE + X360_DATA_IMPORTS_BYTES,
	// 40 MB on the Wii U; the game takes whatever there is, and gets what is left before MEM1.
	X360_FG_BUCKET_BYTES = X360_MEM1_BASE - X360_FG_BUCKET_BASE,

	// Not reserved by this project's code; counted so the total stays honest.
	X360_IMAGE_BUDGET_BYTES = X360_MB(48),
	X360_GPU_BUDGET_BYTES = X360_MB(56),

	// What the kernel leaves a title, its image included (xsdk:docs/HARDWARE.md, "What the kernel leaves a title").
	X360_TITLE_BYTES = X360_MB(480),
	X360_VIRTUAL_END = 0x30000000,
};

#ifdef __cplusplus
#define X360_ASSERT static_assert
#else
#define X360_ASSERT _Static_assert
#endif

#ifndef X360_MEASURE_MEMORY
X360_ASSERT(X360_HOST_HEAP_BYTES + X360_HOST_MAPS_BYTES + X360_MEM2_COMMIT_BYTES + X360_RUNTIME_BYTES +
		X360_DATA_IMPORTS_BYTES + X360_FG_BUCKET_BYTES + X360_IMAGE_BUDGET_BYTES + X360_GPU_BUDGET_BYTES <= X360_TITLE_BYTES,
	"the memory budget is over what a title gets");
#endif
X360_ASSERT(X360_MB(1) + X360_HOST_HEAP_BYTES <= X360_GUEST_TEXT_BASE, "the host heap runs into the guest's code");
X360_ASSERT(X360_GUEST_TEXT_BASE + X360_GUEST_TEXT_BYTES <= X360_RUNTIME_BASE, "the guest's code runs into the runtime region");
X360_ASSERT(X360_RUNTIME_BASE + X360_RUNTIME_BYTES <= X360_DATA_IMPORTS_BASE,
	"the runtime region runs into the data imports");
X360_ASSERT(X360_FG_BUCKET_BASE + X360_FG_BUCKET_BYTES <= X360_MEM1_BASE, "the foreground bucket runs into MEM1");
X360_ASSERT(X360_MEM1_BASE + X360_MEM1_BYTES <= X360_LOW_HEAPS_BASE, "MEM1 runs into the low heaps");
// The kernel puts them where nothing is reserved: after the guest's code, after MEM1, and after MEM2.
X360_ASSERT(X360_RUNTIME_BASE - X360_GUEST_TEXT_BASE - X360_GUEST_TEXT_BYTES + X360_LOW_HEAPS_BASE - X360_MEM1_BASE -
		X360_MEM1_BYTES + X360_VIRTUAL_END - X360_MEM2_BASE - X360_MEM2_BYTES >= X360_HOST_MAPS_BYTES,
	"no room for the host's mappings");
X360_ASSERT(X360_MEM2_BASE + X360_MEM2_BYTES <= X360_VIRTUAL_END, "MEM2 leaves the usable range");

#endif
