// The Wii Remote's buttons for each of the pad's, in play and in menus. usage: c++ -std=c++20 -Isrc/platform
// -I../nsmbu-recomp/runtime/src tests/host/remote_buttons_test.cpp -o T && T
#define REMOTE_BUTTONS_TEST
#include "remote_buttons.h"

#include <cstdio>

int main()
{
	const struct {
		uint32_t pad, play, menu;
	} cases[] = {
		{ input::kA, 0x100, 0x100 }, { input::kB, 0x800, 0x200 }, { input::kX, 0x200, 0x200 }, { input::kY, 0x200, 0x800 },
		{ input::kPlus, 0x10, 0x10 }, { input::kMinus, 0x1000, 0x1000 }, { input::kLeft, 8, 8 }, { input::kRight, 4, 4 },
		{ input::kUp, 2, 2 }, { input::kDown, 1, 1 }, { input::kL, 0, 0 }, { input::kZR, 0, 0 },
		{ input::kA | input::kX | input::kRight, 0x304, 0x304 },
	};
	bool good = remote_spin_button(input::kL) && remote_spin_button(input::kR) && !remote_spin_button(input::kZL | input::kZR);
	for (const auto &item : cases)
		good &= remote_buttons_of(item.pad, false) == item.play && remote_buttons_of(item.pad, true) == item.menu;
	puts(good ? "PASS" : "FAIL");
	return !good;
}
