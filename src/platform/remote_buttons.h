// Replaces nsmbu-recomp/runtime/src/hle/remote_hold.h: what an Xbox 360 controller presses on a Wii Remote held sideways.
// As in the Xbox 360 port of New Super Mario Bros. Wii, a button's meaning depends on where the game is:
//   in play          A jumps (2), X and Y run (1), B is the bubble (A), LB and RB shake; the triggers tilt (input_x360.cpp)
//   map and menus    A accepts (2), B and X go back or open the items (1), Y looks around (A), LB and RB shake
#pragma once

#include <cstdint>

#include "input/input.h"

inline uint32_t remote_buttons_of(uint32_t v, bool menu)
{
	enum : uint32_t { LEFT = 8, RIGHT = 4, DOWN = 1, UP = 2, PLUS = 0x10, TWO = 0x100, ONE = 0x200, A = 0x800, MINUS = 0x1000, HOME = 0x8000 };
	const struct {
		uint32_t pad, remote;
	} buttons[] = {
		{ input::kUp, UP }, { input::kDown, DOWN }, { input::kLeft, LEFT }, { input::kRight, RIGHT }, { input::kPlus, PLUS },
		{ input::kMinus, MINUS }, { input::kHome, HOME }, { input::kA, TWO }, { input::kX, ONE },
		{ input::kB, menu ? ONE : A }, { input::kY, menu ? A : ONE },
	};
	uint32_t out = 0;
	for (const auto &button : buttons)
		if (v & button.pad)
			out |= button.remote;
	return out;
}

#ifndef REMOTE_BUTTONS_TEST
#include "course_menu.h"

inline uint32_t remote_buttons(uint32_t buttons, float x, float y, bool menu = false)
{
	if (y >= 0.5f) buttons |= input::kUp;
	if (y <= -0.5f) buttons |= input::kDown;
	if (x <= -0.5f) buttons |= input::kLeft;
	if (x >= 0.5f) buttons |= input::kRight;
	return remote_buttons_of(buttons, menu || course_menu_open());
}
#endif

inline constexpr uint32_t kRemoteShake = 0x8;

inline bool remote_spin_button(uint32_t buttons) { return (buttons & (input::kL | input::kR)) != 0; }
inline uint32_t remote_with_shake(uint32_t hold, bool spin) { return spin ? hold | kRemoteShake : hold; }

inline bool *remote_spin_down()
{
	static bool down[4] = {};
	return down;
}
inline void remote_set_spin(uint32_t chan, bool on)
{
	if (chan < 4)
		remote_spin_down()[chan] = on;
}
inline bool remote_spin_held(uint32_t chan) { return chan < 4 && remote_spin_down()[chan]; }
