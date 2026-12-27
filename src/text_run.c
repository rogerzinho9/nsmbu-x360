#include "text_run.h"

uint32_t text_run(const uint8_t *text, int32_t most)
{
	if (most <= 0)
		return 0;
	const uint8_t *const first = text + 1, *at = first;
	const uint32_t limit = (uint32_t)most;
	while ((uintptr_t)at & 3) {
		if (!*at || (uint32_t)(at - first) >= limit)
			return (uint32_t)(at - first);
		at++;
	}
	while ((uint32_t)(at - first) < limit) {
		const uint32_t word = *(const uint32_t *)(const void *)at;
		// Not 0 if a byte of it is.
		if ((word - 0x01010101u) & ~word & 0x80808080u)
			break;
		at += 4;
	}
	while ((uint32_t)(at - first) < limit && *at)
		at++;
	const uint32_t run = (uint32_t)(at - first);
	return run < limit ? run : limit;
}
