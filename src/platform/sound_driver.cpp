#include "sound_driver.h"

#include <atomic>
#include <chrono>
#include <thread>

#include "core/runtime.h"

namespace {

enum State { NOT_YET, BEING_MADE, MADE };
std::atomic<int> g_state;
std::atomic<Cpu *> g_maker;

}

uint32_t sound_driver_made(Cpu *cpu)
{
	int state = NOT_YET;
	if (g_state.compare_exchange_strong(state, BEING_MADE)) {
		g_maker = cpu;
		return 0;
	}
	if (state == BEING_MADE && g_maker != cpu) {
		LOG("[sound] a thread waits for the driver");
		BlockingScope block;
		while (g_state != MADE)
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}
	return 1;
}

void sound_driver_done(void)
{
	g_state = MADE;
}
