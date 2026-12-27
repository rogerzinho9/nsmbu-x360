// The game's loop that measures a text, with and without src/text_run.c: the same length, limit and place where it ends.
// usage: c++ -std=c++20 -Isrc tests/host/text_run_test.cpp -x c++ src/text_run.c -o T && T
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include <sys/mman.h>

#include "text_run.h"

struct End {
	uint32_t length, at;
};

static End measure(const uint8_t *text, uint32_t start, int32_t limit, bool run)
{
	int32_t length = 0;
	uint32_t at = start;
	if (!text[at])
		return { 0, at };
	do {
		if (run && text[at + 1]) {
			const uint32_t skipped = text_run(text + at, limit - length);
			length += (int32_t)skipped;
			at += skipped;
		}
		length++;
		at++;
		if (length > limit)
			return { 0, at };
	} while (text[at]);
	return { (uint32_t)length, at };
}

int main()
{
	// The text ends with the page, and the one after can't be read.
	constexpr uint32_t PAGE = 4096;
	uint8_t *const page = (uint8_t *)mmap(nullptr, 2 * PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	mprotect(page + PAGE, PAGE, PROT_NONE);
	srand(1);
	for (int round = 0; round < 300000; round++) {
		const uint32_t length = rand() % (round % 10 ? 40 : 1500), start = rand() % 3 ? PAGE - 1 - length : rand() % (PAGE - 1 - length);
		for (uint32_t i = 0; i < length; i++)
			page[start + i] = (uint8_t)(1 + (rand() & 1 ? rand() % 255 : 0x7F));
		page[start + length] = 0;
		const int32_t limit = rand() % 4 ? 0x40000 : rand() % 60;
		const End plain = measure(page, start, limit, false), fast = measure(page, start, limit, true);
		if (plain.length != fast.length || plain.at != fast.at) {
			printf("FAIL: %u at %u, limit %d: %u and %u\n", length, start, limit, plain.length, fast.length);
			return 1;
		}
	}
	puts("PASS");
}
