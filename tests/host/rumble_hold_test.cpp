// The motors follow what the game asks. usage: c++ -std=c++20 -Isrc/platform tests/host/rumble_hold_test.cpp -o T && T
#include "rumble_hold.h"

#include <cstdio>
#include <initializer_list>

int main()
{
	bool good = true;
	// Also across the clock's end.
	for (const uint32_t start : { 0u, 0xFFFFFF00u }) {
		RumbleHold hold;
		int starts = 0, stops = 0;
		uint32_t stopped = 0;
		// On for 16 ms of every 48, for 480 ms; then nothing.
		for (uint32_t t = 0; t < 2000; t += 8) {
			const RumbleHold::Order order = hold.step(t < 480 && t % 48 < 16, start + t);
			starts += order == RumbleHold::START;
			stops += order == RumbleHold::STOP;
			if (order == RumbleHold::STOP)
				stopped = t;
			good &= t || order == RumbleHold::START;
		}
		// Told at 0 and at 256 and 512; the last "on" was at 440.
		good &= starts == 3 && stops == 1 && stopped > 440 + RumbleHold::HOLD_MS && stopped <= 440 + RumbleHold::HOLD_MS + 8;
		good &= hold.step(false, start + 5000) == RumbleHold::NOTHING;
	}
	puts(good ? "PASS" : "FAIL");
	return !good;
}
