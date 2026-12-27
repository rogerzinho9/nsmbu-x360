// src/yaz0.c against the game's own way, byte by byte (0x029BFF9C), on made-up archives cut anywhere:
//	cc -std=gnu2x -O1 -fsanitize=address,undefined -Isrc tests/host/yaz0_test.c src/yaz0.c && ./a.out
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "yaz0.h"

static int32_t games(Yaz0 *s, const uint8_t *in, uint32_t bytes)
{
	while (s->left > 0) {
		uint32_t count = 0;
		if (s->step == 2) {
			count = *in++ + 0x12u;
			bytes--;
		} else if (s->step == 1) {
			const uint32_t pair = (uint32_t)s->first << 8 | *in++;
			bytes--;
			s->distance = (uint16_t)((pair & 0xFFF) + 1);
			if (pair >> 12)
				count = (pair >> 12) + 2;
			else
				s->step = 2;
		} else {
			if (!s->mask) {
				s->code = *in++;
				s->mask = 0x80;
				if (!--bytes)
					break;
			}
			const uint8_t byte = *in++;
			bytes--;
			if (s->code & s->mask) {
				*s->out++ = byte;
				s->left--;
			} else {
				s->step = 1;
				s->first = byte;
			}
			s->mask >>= 1;
		}
		if (count) {
			if (count > (uint32_t)s->left) {
				if (!s->limited)
					return -2;
				count = (uint32_t)s->left;
			}
			s->left -= (int32_t)count;
			for (; count; count--, s->out++)
				*s->out = s->out[-s->distance];
			s->step = 0;
		}
		if (!bytes)
			break;
	}
	return !s->left && !s->limited && bytes > 0x20 ? -1 : s->left;
}

enum { IN = 60000, OUT = 200000, ROUNDS = 1500 };
static uint8_t in[IN + 8], one[OUT], other[OUT];

int main(void)
{
	uint32_t results[4] = { 0 };
	for (uint32_t round = 0; round < ROUNDS; round++) {
		srand(round);
		// Only distances to bytes there are.
		uint32_t size = 0, made = 0;
		const uint32_t most = 1 + (uint32_t)rand() % (IN - 64), literal = (uint32_t)rand() % 9;
		while (size < most && made < OUT - 8 * 300) {
			uint8_t *const code = &in[size++];
			*code = 0;
			for (uint32_t i = 0; i < 8; i++) {
				if (!made || (uint32_t)rand() % 9 < literal) {
					*code |= 0x80 >> i;
					in[size++] = (uint8_t)rand();
					made++;
					continue;
				}
				uint32_t far = 1 + (uint32_t)rand() % (rand() % 2 ? 9 : 4096);
				far = far > made ? made : far;
				const uint32_t nibble = (uint32_t)rand() % 3 ? 1 + (uint32_t)rand() % 15 : 0;
				in[size++] = (uint8_t)(nibble << 4 | (far - 1) >> 8);
				in[size++] = (uint8_t)(far - 1);
				if (!nibble)
					in[size++] = (uint8_t)rand();
				made += nibble ? nibble + 2 : in[size - 1] + 0x12u;
			}
		}
		// The size may also be less than there is, to be cut or an error, or more.
		const uint32_t kind = (uint32_t)rand() % 4;
		const uint32_t left = kind == 1 ? 1 + (uint32_t)rand() % made : kind == 2 ? made + 5 : made;
		Yaz0 a = { .out = one, .left = (int32_t)left, .limited = (uint32_t)rand() % 2 }, b = a;
		b.out = other;
		memset(one, 0xCC, OUT);
		memset(other, 0xCC, OUT);
		const uint32_t piece = 1 + (uint32_t)rand() % (rand() % 2 ? 40 : 0x4000);
		int32_t x = 0, y = 0;
		for (uint32_t at = 0; at < size; at += piece) {
			const uint32_t bytes = size - at < piece ? size - at : piece;
			// The sanitizer sees a read past the piece.
			uint8_t *const alone = malloc(bytes);
			memcpy(alone, in + at, bytes);
			x = games(&a, alone, bytes);
			y = yaz0_unpack(&b, alone, bytes);
			free(alone);
			if (x != y || a.out - one != b.out - other || a.left != b.left || a.step != b.step || a.mask != b.mask ||
				memcmp(one, other, OUT)) {
				printf("FAIL: round %u, at %u of %u: %d and %d, %d and %d left\n", round, at, size, x, y, a.left, b.left);
				return 1;
			}
			if (x <= 0)
				break;
		}
		results[x < 0 ? -x : x ? 3 : 0]++;
	}
	// Whole, its last item cut: "ab", then 5 of the 7 bytes 2 back.
	static const uint8_t archive[] = { 'Y', 'a', 'z', '0', 0, 0, 0, 7, 0, 0, 0, 0, 0, 0, 0, 0, 0xC0, 'a', 'b', 0x50, 0x01 };
	uint8_t text[8] = "-------";
	if (yaz0_unpack_whole(text, archive) != 7 || memcmp(text, "abababa", 8)) {
		printf("FAIL: a whole archive\n");
		return 1;
	}
	printf("PASS: yaz0, %d archives: %u whole, %u with too much, %u with no room, %u cut short\n", ROUNDS, results[0], results[1],
		results[2], results[3]);
	return 0;
}
