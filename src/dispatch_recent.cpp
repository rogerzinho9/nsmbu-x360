// Calls by address, some thousands a frame. The runtime's table of all functions takes 2 MB, twice the console's cache, so
// nearly each look into it waited for memory. The ones called of late are here, in 8 KB.
#include "core/runtime.h"

enum : uint32_t {
	RECENT = 1024,
};

// A function's address in the game, and here: written and read as one, so no lock.
static volatile uint64_t g_recent[RECENT] __attribute__((aligned(128)));

extern "C" void ppc_dispatch_to(Cpu *c, uint32_t address)
{
	volatile uint64_t &recent = g_recent[(address >> 2 ^ address >> 12) % RECENT];
	const uint64_t known = recent;
	if (__builtin_expect((uint32_t)(known >> 32) == address, 1))
		return ((PpcFunc)(uintptr_t)(uint32_t)known)(c);
	// Only a function that is there is kept. A place set again later would be missed: the runtime sets them all at its start.
	const PpcFunc function = dispatch::lookup(address);
	if (!function)
		return ppc_dispatch(c);
	recent = (uint64_t)address << 32 | (uint32_t)(uintptr_t)function;
	function(c);
}
