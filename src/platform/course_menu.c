#include "course_menu.h"

#include <stdint.h>

#include "xsdk/kernel.h"

// Longer than a slow step of the game.
enum { SEEN_FOR_MS = 200 };

static uint32_t now_ms(void)
{
	enum { SYSTEM_TIME_PER_MS = 10000 };
	uint64_t time;
	KeQuerySystemTime(&time);
	return (uint32_t)(time / SYSTEM_TIME_PER_MS);
}

static volatile uint32_t seen;
static volatile bool ever;

void course_menu_waits(void)
{
	seen = now_ms();
	ever = true;
}

bool course_menu_open(void) { return ever && now_ms() - seen < SEEN_FOR_MS; }
