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
	// The triggers as one, -1 for all of the left to 1 for all of the right: they tilt in a course.
	float tilt;
} PadMapState;

void pad_map(const INPUT_GAMEPAD *pad, PadMapState *state);

#ifdef __cplusplus
}
#endif

#endif
