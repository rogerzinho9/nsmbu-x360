#ifndef X360_GUEST_MEMORY_H
#define X360_GUEST_MEMORY_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Reserves every guest region at its fixed address and commits what isn't only addresses, zeroed. Call it first in main, before large mallocs
// can land in those ranges. Logs each region; false if any didn't get its address.
bool guest_memory_init(void);
// Whether guest_memory_init placed them all.
bool guest_memory_ready(void);
// The game's heaps call these, from the code tools/memory_patches.py adds. thread is the caller's Cpu, used only as a
// name.
// A heap handed out bytes at address + header, and wrote its own header at address: gives the pages memory. Between two
// guest_heap_sparse calls of a thread it is a block whose user will ask in turn, as another heap does, so only its ends
// get memory.
void guest_heap_block(const void *thread, uint32_t address, uint32_t header, uint32_t bytes);
void guest_heap_sparse(const void *thread, bool sparse);
// Gives memory to these bytes alone, in whichever region they are.
void guest_heap_commit(uint32_t address, uint32_t bytes);
// These bytes become 0, without giving memory to the pages that have none: they are 0 once they get it.
void guest_heap_zero(uint32_t address, uint32_t bytes);
// Nothing in these bytes is in use: their whole pages can lose their memory when something else needs it.
void guest_heap_release(uint32_t address, uint32_t bytes);
// Takes the memory of the whole pages in these bytes, though their block stays in use: nothing will read them again. A
// heap that hands them out anew gives them memory again.
void guest_memory_take(uint32_t address, uint32_t bytes);
// Whether these bytes' whole pages are still as guest_memory_take left them.
bool guest_memory_taken(uint32_t address, uint32_t bytes);
// While this number stays, what was still taken is.
uint32_t guest_memory_returned(void);
// For a fault at an address: true if it is a region only reserved, without memory there, which now has
// some, all 0, or if it had some already.
bool guest_memory_touch(uint32_t address);
// Whether all of MEM2's or MEM1's part of a range has memory, so that it can be read.
bool guest_memory_has(uint32_t address, uint32_t bytes);
// Memory is short, or a thread of the game waits for some: the renderer frees what it can make again, then says so.
bool guest_memory_short(void);
void guest_memory_trimmed(void);
typedef struct {
	// MEM2 in use, the most it had, and the title's free memory.
	uint32_t used_kb, most_kb, free_mb;
} GuestMemoryUse;
GuestMemoryUse guest_memory_use(void);
// Logs how much of MEM2 has memory, and the most it had in use.
void guest_memory_log_use(void);
// Logs the title's free memory, with a label saying when.
void guest_memory_log_free(const char *when);

#ifdef __cplusplus
}
#endif

#endif
