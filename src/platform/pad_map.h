// An Xbox 360 controller as the runtime's input::PadState numbers buttons (nsmbu-recomp/runtime/src/input/input.h).
#ifndef X360_PAD_MAP_H
#define X360_PAD_MAP_H

#include <stdint.h>

#include "xsdk/kernel.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
	uint32_t buttons;
	// -1 to 1, up and right positive.
	float left_x, left_y, right_x, right_y;
} PadMapState;

void pad_map(const INPUT_GAMEPAD *pad, PadMapState *state);

#ifdef __cplusplus
}
#endif

#endif
