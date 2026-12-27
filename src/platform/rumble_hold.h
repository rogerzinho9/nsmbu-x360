// When the motors of one controller turn, from what the game asks of the Wii Remote's (input_x360.cpp).
// As in the Xbox 360 port of New Super Mario Bros. Wii: the game switches the motor every frame or two, which the Wii
// Remote's small one smooths over, but the 360's heavy ones don't start in 16 ms. Each "on" keeps them going for a while.
#ifndef X360_RUMBLE_HOLD_H
#define X360_RUMBLE_HOLD_H

#include <cstdint>

class RumbleHold {
public:
	static constexpr uint32_t HOLD_MS = 150, AGAIN_MS = 250;
	enum Order { NOTHING, START, STOP };

	// What to tell the controller. While they turn it is told again now and then, in case it missed it.
	Order step(bool asked, uint32_t now)
	{
		if (asked)
			m_asked = now;
		if (!m_on && !asked)
			return NOTHING;
		if (m_on && !asked && now - m_asked > HOLD_MS) {
			m_on = false;
			return STOP;
		}
		if (m_on && now - m_told <= AGAIN_MS)
			return NOTHING;
		m_on = true;
		m_told = now;
		return START;
	}

private:
	bool m_on = false;
	uint32_t m_asked = 0, m_told = 0;
};

#endif
