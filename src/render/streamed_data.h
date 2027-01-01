// Reads the data that has names for addresses (x360_streamed_data.h).
#ifndef X360_RENDER_STREAMED_DATA_H
#define X360_RENDER_STREAMED_DATA_H

#include <cstdint>

#include "x360_streamed_data.h"

inline bool streamed(uint32_t address)
{
	return address >= X360_STREAMED_BASE && address < X360_STREAMED_END;
}

// What is read at once by one draw or texture: its vertex buffers, one each, its indices, and a texture's two parts.
enum { STREAMED_INDICES = 16, STREAMED_TEXTURE = 17, STREAMED_SLOTS = 18 };

// Reads these bytes from the file and returns where they are, an address the guest's own can stand in for, or 0. They stay
// there until the next read into the same slot. What the file doesn't have is zero.
uint32_t streamed_read(uint32_t slot, uint32_t address, uint32_t bytes);
// Whether what needs these bytes is left for a later frame, as they aren't here: then the thread that reads gets them before
// anything else, and nothing has to stop the picture for them. In a map's first frames there is no picture yet: the very first
// leave what they need to streamed_gather, and after those the answer is no, and streamed_read waits. It is also no if there is
// no memory for them, until the frame took too long over such reads.
bool streamed_later(uint32_t address, uint32_t bytes);
// Whether that said yes since the last call.
bool streamed_took_later();
// At the end of a frame: if it was one of the first and left anything, waits for all of that, and the frame, which lacks it, is
// not to be shown. One by one, each of a view's hundreds of parts was a wait for the disk of its own, 2.7 s in all.
bool streamed_gather();
// In the map's first frames, when what is drawn is waited for.
bool streamed_opening();
// The map is about to be there anew: what its last visit started with is read now, on any thread.
void streamed_prepare();
// The map's first frames drew this texture of the file's; and whether those of its last visit did, for them to be made while
// the map is still loading.
void streamed_texture_first(uint32_t address);
bool streamed_texture_was_first(uint32_t address);
// Whether these bytes are here already; if not, the thread that reads ahead gets them before anything else. For what isn't
// needed yet. False for good if there is no memory for blocks.
bool streamed_ready(uint32_t address, uint32_t bytes);
// Nothing needs what was read any more: large slots give their memory back. Kept, all of them took 22 MB.
void streamed_done();
// Whether reads come from memory, as a rule: without that each is a wait for the disk.
bool streamed_quick();
// Once a frame, map_drawn if the map was in it: what was read goes back when nothing asks for any for a while, or memory is short.
void streamed_end_frame(bool memory_short, bool map_drawn);
// Gives back the blocks' memory, from any thread but the one that reads: the next read has them again if there is room.
void streamed_give_back();
// For the log: reads and bytes since the last call.
void streamed_log_use();

#endif
