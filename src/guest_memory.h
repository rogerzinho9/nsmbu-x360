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
// get memory. The same goes for a block that is most of a heap below MEM2.
void guest_heap_block(const void *thread, uint32_t address, uint32_t header, uint32_t bytes);
void guest_heap_sparse(const void *thread, bool sparse);
// From now on a fault in a page without memory calls guest_memory_touch: large blocks get their memory so, as they are
// touched. The kernel's own calls fail in such pages instead: guest_heap_commit goes before them.
void guest_memory_on_demand(void);
// Whether that was said: the console, not X360 Mobile, whose kernel has no hook for faults.
bool guest_memory_is_on_demand(void);
// Gives memory to these bytes alone, in whichever region they are.
void guest_heap_commit(uint32_t address, uint32_t bytes);
// These bytes become 0, without giving memory to the pages that have none: they are 0 once they get it.
void guest_heap_zero(uint32_t address, uint32_t bytes);
// The next heap this thread makes takes no block of its parent: guest_heap_low gives it addresses below MEM2, or 0. A heap
// starts with its object, so guest_heap_low_of gives the one an address there is in; for others, its second argument. That
// is once it is made: its constructor looks for the heap it is itself in.
void guest_heap_low_next(const void *thread);
uint32_t guest_heap_low(const void *thread, uint32_t bytes);
void guest_heap_low_made(void);
uint32_t guest_heap_low_of(uint32_t address, uint32_t otherwise);
// What a part of the sounds' heap that takes these bytes on the Wii U takes here.
uint32_t guest_sound_heap(uint32_t bytes);
// How much memory at a time a page there is: 64 KB in the sounds' own range, else 4 KB.
uint32_t guest_memory_page(uint32_t address);
// A heap had no room for a block this large, and its user gets none: logged with the heap's name and size.
void guest_heap_failed(uint32_t heap, uint32_t bytes);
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
// The same, once those of its pages that are in use and weren't touched yet have some too.
bool guest_memory_give(uint32_t address, uint32_t bytes);
// The console's memory nobody has.
uint32_t guest_memory_free_mb(void);
// Memory is short, or a thread of the game waits for some: the renderer frees what it can make again, then says so.
bool guest_memory_short(void);
void guest_memory_trimmed(void);
// Whether a thread waits for the renderer to make room, which it then does even between frames.
bool guest_memory_asked(void);
// What a thread short of memory has given back at once, whatever the renderer is doing. Not called on the renderer's own.
void guest_memory_on_short(void (*give_back)(void));
// Once room didn't come in time, the renderer keeps the last picture on the screen and has next to nothing in memory: a course
// is unpacked while the map is still drawn, and each frame of it would take the room again. True until the next scene is
// made, or till the game has asked for nothing for a while.
bool guest_memory_picture_held(void);
void guest_memory_new_scene(void);
// At once, for memory that couldn't be had: takes back what no block uses. False if there was none.
bool guest_memory_make_room(void);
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
