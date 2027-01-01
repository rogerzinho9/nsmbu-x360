// For an allocation of the program's own that failed: src/guest_memory.c.
#ifndef X360_HOST_ROOM_H
#define X360_HOST_ROOM_H

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

// Takes back what no block of the game uses, or else asks the renderer for room and waits some time for it. False once that
// didn't help either. Not in guest_memory.h, which all of the game's code has.
bool guest_memory_make_host_room(void);

#ifdef __cplusplus
}
#endif

#endif
