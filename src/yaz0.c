#include "yaz0.h"

#include <stdbool.h>
#include <stddef.h>
#include <string.h>

#if __SIZEOF_POINTER__ == 4
_Static_assert(offsetof(Yaz0, mask) == 0xC && offsetof(Yaz0, step) == 0x10 && offsetof(Yaz0, header_left) == 0x16, "the game's");
#endif

enum { STEP_ITEM, STEP_SECOND, STEP_THIRD };
enum { LONG_LEAST = 0x12, SHORT_LEAST = 2, LONGEST = 0xFF + LONG_LEAST, ERROR_DATA = -1, ERROR_ROOM = -2, PADDING_MOST = 0x20 };
// What the eight items of a code take and give at most.
enum { GROUP_IN = 1 + 8 * 3, GROUP_OUT = 8 * LONGEST };

static inline uint8_t *copy(uint8_t *out, uint32_t distance, uint32_t count)
{
	const uint8_t *from = out - distance;
	if (distance == 1) {
		const uint8_t value = *from;
		while (count--)
			*out++ = value;
		return out;
	}
	if (distance >= 4)
		for (; count >= 4; count -= 4, from += 4, out += 4) {
			uint32_t word;
			memcpy(&word, from, 4);
			memcpy(out, &word, 4);
		}
	while (count--)
		*out++ = *from++;
	return out;
}

// Whole codes with their items, while there is no way for the piece or the room to end in one.
static uint32_t unpack_groups(Yaz0 *state, const uint8_t *in, uint32_t bytes)
{
	const uint8_t *at = in;
	uint8_t *out = state->out;
	uint32_t left = (uint32_t)state->left;
	while (bytes - (uint32_t)(at - in) >= GROUP_IN && left >= GROUP_OUT) {
		uint8_t *const before = out;
		uint32_t code = *at++;
		for (uint32_t i = 0; i < 8; i++, code <<= 1) {
			if (code & 0x80) {
				*out++ = *at++;
				continue;
			}
			const uint32_t pair = (uint32_t)at[0] << 8 | at[1];
			at += 2;
			const uint32_t count = pair >> 12 ? (pair >> 12) + SHORT_LEAST : *at++ + (uint32_t)LONG_LEAST;
			out = copy(out, (pair & 0xFFF) + 1, count);
		}
		left -= (uint32_t)(out - before);
	}
	state->out = out;
	state->left = (int32_t)left;
	return (uint32_t)(at - in);
}

static bool repeat(Yaz0 *state, uint32_t count)
{
	if (count > (uint32_t)state->left) {
		if (!state->limited)
			return false;
		count = (uint32_t)state->left;
	}
	state->out = copy(state->out, state->distance, count);
	state->left -= (int32_t)count;
	state->step = STEP_ITEM;
	return true;
}

// Returns what is left of the bytes, all of which are there, or below 0 for an error.
static int32_t unpack_ready(Yaz0 *state, const uint8_t *in, uint32_t bytes)
{
	while (bytes && state->left > 0) {
		if (state->step == STEP_ITEM && !state->mask) {
			const uint32_t done = unpack_groups(state, in, bytes);
			in += done;
			bytes -= done;
			if (!bytes || state->left <= 0)
				break;
			state->code = *in++;
			state->mask = 0x80;
			bytes--;
			continue;
		}
		const uint8_t byte = *in++;
		bytes--;
		if (state->step == STEP_THIRD) {
			if (!repeat(state, byte + (uint32_t)LONG_LEAST))
				return ERROR_ROOM;
		} else if (state->step == STEP_SECOND) {
			const uint32_t pair = (uint32_t)state->first << 8 | byte;
			state->distance = (uint16_t)((pair & 0xFFF) + 1);
			if (!(pair >> 12))
				state->step = STEP_THIRD;
			else if (!repeat(state, (pair >> 12) + SHORT_LEAST))
				return ERROR_ROOM;
		} else {
			if (state->code & state->mask) {
				*state->out++ = byte;
				state->left--;
			} else {
				state->first = byte;
				state->step = STEP_SECOND;
			}
			state->mask >>= 1;
		}
	}
	return (int32_t)bytes;
}

int32_t yaz0_unpack(Yaz0 *state, const uint8_t *in, uint32_t bytes)
{
	while (bytes && state->left > 0) {
		const uint32_t ready = yaz0_ready ? yaz0_ready(in, bytes) : bytes;
		const int32_t left = unpack_ready(state, in, ready);
		if (left < 0)
			return left;
		in += ready - (uint32_t)left;
		bytes -= ready - (uint32_t)left;
	}
	return !state->left && !state->limited && bytes > PADDING_MOST ? ERROR_DATA : state->left;
}

uint32_t yaz0_unpack_whole(uint8_t *out, const uint8_t *archive)
{
	enum { HEADER_SIZE = 4, HEADER_BYTES = 16 };
	const uint8_t *const size = archive + HEADER_SIZE;
	const uint32_t bytes = (uint32_t)size[0] << 24 | (uint32_t)size[1] << 16 | (uint32_t)size[2] << 8 | size[3];
	Yaz0 state = { .out = out, .left = (int32_t)bytes, .limited = 1 };
	// How long it is isn't said: it ends with what it gives.
	yaz0_unpack(&state, archive + HEADER_BYTES, INT32_MAX);
	return bytes;
}
