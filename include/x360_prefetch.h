#ifndef X360_PREFETCH_H
#define X360_PREFETCH_H

#include <stdint.h>

// The console's CPU stands still for some 500 cycles at each line of memory that isn't in its cache, and never fetches one
// ahead by itself. Asked for early, lines come while it does something else, several at once.
#define X360_CACHE_LINE 128u
// How far ahead of a run through memory.
#define X360_AHEAD_BYTES 512u

static inline void x360_prefetch(const volatile void *place) { __builtin_prefetch((const void *)place); }

static inline void x360_prefetch_range(const volatile void *from, uint32_t bytes, uint32_t lines_most)
{
	const uintptr_t first = (uintptr_t)from & ~(uintptr_t)(X360_CACHE_LINE - 1), end = (uintptr_t)from + bytes;
	uint32_t lines = 0;
	for (uintptr_t line = first; line < end && lines < lines_most; line += X360_CACHE_LINE, lines++)
		__builtin_prefetch((const void *)line);
}

// Writes back what the CPU's cache still holds of memory that is about to be given back. The same pages may come again as
// the GPU's, which are written past the cache: an old line leaving it later would land on top.
static inline void x360_flush_cache(const volatile void *from, uint32_t bytes)
{
#ifdef __powerpc__
	const uintptr_t first = (uintptr_t)from & ~(uintptr_t)(X360_CACHE_LINE - 1), end = (uintptr_t)from + bytes;
	for (uintptr_t line = first; line < end; line += X360_CACHE_LINE)
		__asm__ volatile("dcbf 0, %0" : : "r"(line) : "memory");
	__asm__ volatile("sync" : : : "memory");
#else
	(void)from;
	(void)bytes;
#endif
}

#endif
