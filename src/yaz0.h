// The unpacking of the game's archives (Yaz0), in place of the game's own: that one goes a byte at a time, each time
// through what it keeps in memory, and Xenon waits tens of cycles to read back what it just wrote.
#ifndef X360_YAZ0_H
#define X360_YAZ0_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// The game's, as it is in its memory: an archive comes in pieces, cut anywhere.
typedef struct {
	uint8_t *out;
	int32_t left;
	// More than is left isn't an error, only cut.
	uint32_t limited;
	// The flag of the next item in code, 0 for none left; and the first byte of an item.
	uint8_t mask, code, first;
	uint32_t step;
	uint16_t distance;
	uint8_t header_left;
} Yaz0;

// Unpacks a piece that comes after the header. Returns the bytes still to come, or below 0 for an error.
int32_t yaz0_unpack(Yaz0 *state, const uint8_t *in, uint32_t bytes);
// Waits till some of what is at in is there, and returns how much of it is. The title's; where there is none, all is there.
uint32_t yaz0_ready(const uint8_t *in, uint32_t bytes) __attribute__((weak));
// Unpacks a whole archive that is in memory, from its header. Returns the bytes it gives.
uint32_t yaz0_unpack_whole(uint8_t *out, const uint8_t *archive);

#ifdef __cplusplus
}
#endif
#endif
