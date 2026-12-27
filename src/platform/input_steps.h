// Presses shorter than a step of the game (input_x360.cpp).
#ifndef X360_INPUT_STEPS_H
#define X360_INPUT_STEPS_H

#include <atomic>
#include <cstdint>

// The buttons of one controller. One thread says what it sees, any may ask what to add to what is pressed now.
class PressLatch {
public:
	void seen(uint16_t buttons) { m_pending.fetch_or(buttons, std::memory_order_relaxed); }
	// What was pressed at some time since the step before the one that goes on: the same however often it is asked.
	uint16_t held() const { return m_held.load(std::memory_order_relaxed); }
	void step() { m_held.store(m_pending.exchange(0, std::memory_order_relaxed), std::memory_order_relaxed); }

private:
	std::atomic<uint16_t> m_pending{ 0 }, m_held{ 0 };
};

namespace input {
// The game's step is over: the next one gets what was pressed during it.
void step_done();
}

#endif
