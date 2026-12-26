// Checks src/fault_repair.c on the PC. usage: cc -Isrc tests/host/fault_repair_test.c src/fault_repair.c && ./a.out
#include <stdio.h>
#include <string.h>

#include "fault_repair.h"

static int failed;

static void check(const char *name, bool passed)
{
	printf("%s: %s\n", passed ? "PASS" : "FAIL", name);
	failed += !passed;
}

static uint64_t bits(double value)
{
	uint64_t result;
	memcpy(&result, &value, 8);
	return result;
}

int main(void)
{
	uint8_t memory[64];
	uint64_t gpr[32], fpr[32];
	const uint8_t one_and_half[4] = { 0x3F, 0xC0, 0, 0 }, minus_two[8] = { 0xC0, 0, 0, 0, 0, 0, 0, 0 };
	const struct {
		const char *name;
		uint32_t instruction;
		bool store, whole, update;
	} cases[] = {
		// target f3, base r4 (16), offset 5 or index r5 (5): address 21.
		{ "lfs", 0xC0640005, 0, 0, 0 }, { "lfsu", 0xC4640005, 0, 0, 1 }, { "lfd", 0xC8640005, 0, 1, 0 },
		{ "lfdu", 0xCC640005, 0, 1, 1 }, { "stfs", 0xD0640005, 1, 0, 0 }, { "stfsu", 0xD4640005, 1, 0, 1 },
		{ "stfd", 0xD8640005, 1, 1, 0 }, { "stfdu", 0xDC640005, 1, 1, 1 }, { "lfsx", 0x7C642C2E, 0, 0, 0 },
		{ "lfsux", 0x7C642C6E, 0, 0, 1 }, { "lfdx", 0x7C642CAE, 0, 1, 0 }, { "lfdux", 0x7C642CEE, 0, 1, 1 },
		{ "stfsx", 0x7C642D2E, 1, 0, 0 }, { "stfsux", 0x7C642D6E, 1, 0, 1 }, { "stfdx", 0x7C642DAE, 1, 1, 0 },
		{ "stfdux", 0x7C642DEE, 1, 1, 1 },
	};
	for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
		memset(memory, 0xEE, sizeof memory);
		memset(gpr, 0, sizeof gpr);
		memset(fpr, 0, sizeof fpr);
		gpr[4] = 16;
		gpr[5] = 5;
		const double value = cases[i].whole ? -2.0 : 1.5;
		const uint8_t *const bytes = cases[i].whole ? minus_two : one_and_half;
		const size_t size = cases[i].whole ? 8 : 4;
		if (cases[i].store)
			fpr[3] = bits(value);
		else
			memcpy(memory + 21, bytes, size);
		const bool done = fault_repair_float(cases[i].instruction, gpr, fpr, memory);
		check(cases[i].name, done && !memcmp(memory + 21, bytes, size) && memory[20] == 0xEE && memory[21 + size] == 0xEE &&
			fpr[3] == bits(value) && gpr[4] == (cases[i].update ? 21u : 16u));
	}
	gpr[4] = 32;
	memcpy(memory + 29, one_and_half, 4);
	check("a negative offset", fault_repair_float(0xC064FFFD, gpr, fpr, memory) && fpr[3] == bits(1.5));
	check("lwz is left alone", !fault_repair_float(0x80640005, gpr, fpr, memory));
	check("lwarx is left alone", !fault_repair_float(0x7C642828, gpr, fpr, memory));
	return failed != 0;
}
