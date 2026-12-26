// Which of the console's hardware threads each thread runs on. The kernel keeps a new thread on its creator's, so without
// this the whole game would share one of the six. 0 and 1 are the first core's, 2 and 3 the second's, 4 and 5 the third's.
#ifndef X360_THREADS_H
#define X360_THREADS_H

#include <cstdint>

#include "xsdk/thread.h"

enum : uint32_t {
	X360_HARDWARE_AUDIO = 1,
	X360_HARDWARE_CLOCK = 3,
	X360_HARDWARE_RENDER = 4,
};

inline void x360_place_thread(uint32_t hardware_thread)
{
	(void)xsdk_thread_move(hardware_thread);
}

// The Wii U's three cores: sound and helpers on 0, the game on 1, more helpers on 2. The game gets a core nearly to
// itself, and the last core's helpers share theirs with the renderer.
inline void x360_place_guest_thread(uint32_t core)
{
	static const uint8_t places[3] = { 0, 2, 5 };
	x360_place_thread(places[core % 3]);
}

#endif
