#include "pad_map.h"

#include <math.h>
#include <stddef.h>

enum {
	WII_A = 0x8000,
	WII_B = 0x4000,
	WII_X = 0x2000,
	WII_Y = 0x1000,
	WII_LEFT = 0x0800,
	WII_RIGHT = 0x0400,
	WII_UP = 0x0200,
	WII_DOWN = 0x0100,
	WII_ZL = 0x0080,
	WII_ZR = 0x0040,
	WII_L = 0x0020,
	WII_R = 0x0010,
	WII_PLUS = 0x0008,
	WII_MINUS = 0x0004,
	WII_STICK_R = 0x00020000,
	WII_STICK_L = 0x00040000,
	TRIGGER_PRESSED = 64,
};

// Radial, about a quarter of the stick's range, as worn 360 sticks rest well off centre.
static const float dead_zone = 0.24f;

// Buttons go by their place on nsmbu-recomp's default mapping, whose names are by action: its A, jump, is the south
// button and its B, back, the east one, as both are on this pad.
static const struct {
	uint16_t xbox;
	uint32_t wii;
} buttons[] = {
	{ INPUT_GAMEPAD_A, WII_A },
	{ INPUT_GAMEPAD_B, WII_B },
	{ INPUT_GAMEPAD_X, WII_X },
	{ INPUT_GAMEPAD_Y, WII_Y },
	{ INPUT_GAMEPAD_DPAD_UP, WII_UP },
	{ INPUT_GAMEPAD_DPAD_DOWN, WII_DOWN },
	{ INPUT_GAMEPAD_DPAD_LEFT, WII_LEFT },
	{ INPUT_GAMEPAD_DPAD_RIGHT, WII_RIGHT },
	{ INPUT_GAMEPAD_LEFT_SHOULDER, WII_L },
	{ INPUT_GAMEPAD_RIGHT_SHOULDER, WII_R },
	{ INPUT_GAMEPAD_START, WII_PLUS },
	{ INPUT_GAMEPAD_BACK, WII_MINUS },
	{ INPUT_GAMEPAD_LEFT_THUMB, WII_STICK_L },
	{ INPUT_GAMEPAD_RIGHT_THUMB, WII_STICK_R },
};

static void map_stick(int16_t raw_x, int16_t raw_y, float *x, float *y)
{
	const float across = raw_x / 32767.0f;
	const float up = raw_y / 32767.0f;
	const float length = sqrtf(across * across + up * up);
	*x = *y = 0.0f;
	if (length <= dead_zone)
		return;
	const float reach = length < 1.0f ? length : 1.0f;
	const float scale = (reach - dead_zone) / (1.0f - dead_zone) / length;
	*x = across * scale;
	*y = up * scale;
}

void pad_map(const INPUT_GAMEPAD *pad, PadMapState *state)
{
	state->buttons = 0;
	for (size_t i = 0; i < sizeof buttons / sizeof buttons[0]; i++)
		if (pad->buttons & buttons[i].xbox)
			state->buttons |= buttons[i].wii;
	if (pad->left_trigger >= TRIGGER_PRESSED)
		state->buttons |= WII_ZL;
	if (pad->right_trigger >= TRIGGER_PRESSED)
		state->buttons |= WII_ZR;
	state->tilt = (float)((int)pad->right_trigger - (int)pad->left_trigger) / 255.0f;
	map_stick(pad->thumb_lx, pad->thumb_ly, &state->left_x, &state->left_y);
	map_stick(pad->thumb_rx, pad->thumb_ry, &state->right_x, &state->right_y);
}
