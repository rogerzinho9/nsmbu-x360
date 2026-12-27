// The game measures a text a byte at a time, in some 650 places, and what reads its tables measures the whole table again
// for each letter of it: most of a second of the map's loading. These go through the bytes a word at a time.
#ifndef X360_TEXT_RUN_H
#define X360_TEXT_RUN_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// How many of the bytes after the one at text follow each other without a 0, and most of them at most (none for a most
// below 0). Reads no page the bytes up to the 0 aren't in.
uint32_t text_run(const uint8_t *text, int32_t most);

#ifdef __cplusplus
}
#endif

#endif
