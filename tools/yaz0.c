// Yaz0, the packing of the game's .szs files, both ways; tools/shrink_assets.py builds and loads it.
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

enum { HEADER = 16, WINDOW = 4096, LEAST = 3, MOST = 0x111, HASH_BITS = 15, TRIES = 48 };

// The unpacked size, or 0 for bad data.
uint32_t yaz0_unpack(const uint8_t *in, uint32_t in_size, uint8_t *out, uint32_t out_size)
{
	uint32_t from = HEADER, to = 0;
	while (to < out_size) {
		if (from >= in_size)
			return 0;
		const uint8_t flags = in[from++];
		for (int bit = 7; bit >= 0 && to < out_size; bit--) {
			if (flags >> bit & 1) {
				if (from >= in_size)
					return 0;
				out[to++] = in[from++];
				continue;
			}
			if (from + 2 > in_size)
				return 0;
			const uint32_t back = ((in[from] & 15u) << 8 | in[from + 1]) + 1;
			uint32_t length = in[from] >> 4;
			from += 2;
			if (length)
				length += 2;
			else if (from < in_size)
				length = in[from++] + 0x12u;
			if (back > to || !length || to + length > out_size)
				return 0;
			for (; length; length--, to++)
				out[to] = out[to - back];
		}
	}
	return to;
}

static uint32_t hash(const uint8_t *at)
{
	return ((uint32_t)at[0] << 16 | at[1] << 8 | at[2]) * 2654435761u >> (32 - HASH_BITS);
}

// The packed size; out has room for size + size / 8 + 32. alignment is the header's third word.
uint32_t yaz0_pack(const uint8_t *in, uint32_t size, uint32_t alignment, uint8_t *out)
{
	int32_t *const head = malloc(sizeof(int32_t) << HASH_BITS), *const before = malloc(sizeof(int32_t) * WINDOW);
	memset(head, 0xFF, sizeof(int32_t) << HASH_BITS);
	memset(out, 0, HEADER);
	memcpy(out, "Yaz0", 4);
	for (int i = 0; i < 4; i++) {
		out[4 + i] = (uint8_t)(size >> (24 - 8 * i));
		out[8 + i] = (uint8_t)(alignment >> (24 - 8 * i));
	}
	uint32_t to = HEADER, flags_at = 0;
	int bit = -1;
	for (uint32_t from = 0; from < size;) {
		if (bit < 0) {
			flags_at = to++;
			out[flags_at] = 0;
			bit = 7;
		}
		uint32_t best = 0, back = 0;
		const uint32_t most = size - from < MOST ? size - from : MOST;
		if (most >= LEAST) {
			int32_t at = head[hash(in + from)];
			for (int i = 0; i < TRIES && at >= 0 && from - (uint32_t)at <= WINDOW - 1 && best < most; i++) {
				if (in[at + best] == in[from + best]) {
					uint32_t length = 0;
					while (length < most && in[at + length] == in[from + length])
						length++;
					if (length > best) {
						best = length;
						back = from - (uint32_t)at;
					}
				}
				at = before[at % WINDOW];
			}
		}
		if (best < LEAST) {
			best = 1;
			out[flags_at] |= (uint8_t)(1 << bit);
			out[to++] = in[from];
		} else if (best < 0x12) {
			out[to++] = (uint8_t)((best - 2) << 4 | (back - 1) >> 8);
			out[to++] = (uint8_t)(back - 1);
		} else {
			out[to++] = (uint8_t)((back - 1) >> 8);
			out[to++] = (uint8_t)(back - 1);
			out[to++] = (uint8_t)(best - 0x12);
		}
		bit--;
		for (; best; best--, from++)
			if (from + LEAST <= size) {
				const uint32_t slot = hash(in + from);
				before[from % WINDOW] = head[slot];
				head[slot] = (int32_t)from;
			}
	}
	free(head);
	free(before);
	return to;
}
