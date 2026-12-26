#include "fault_repair.h"

#include <string.h>

enum { FORM_X = 31, LFS = 48, STORES = 4, DOUBLE = 2, UPDATE = 1 };

static uint64_t get(const uint8_t *at, uint32_t bytes)
{
	uint64_t value = 0;
	for (uint32_t i = 0; i < bytes; i++)
		value = value << 8 | *(const volatile uint8_t *)&at[i];
	return value;
}

static void put(uint8_t *at, uint32_t bytes, uint64_t value)
{
	for (uint32_t i = 0; i < bytes; i++)
		*(volatile uint8_t *)&at[i] = (uint8_t)(value >> (8 * (bytes - 1 - i)));
}

static uint64_t widen(uint32_t bits)
{
	float single;
	memcpy(&single, &bits, 4);
	const double whole = single;
	uint64_t result;
	memcpy(&result, &whole, 8);
	return result;
}

static uint32_t narrow(uint64_t bits)
{
	double whole;
	memcpy(&whole, &bits, 8);
	const float single = (float)whole;
	uint32_t result;
	memcpy(&result, &single, 4);
	return result;
}

bool fault_repair_float(uint32_t instruction, uint64_t *gpr, uint64_t *fpr, uint8_t *memory)
{
	const uint32_t primary = instruction >> 26, target = instruction >> 21 & 31, base = instruction >> 16 & 31;
	const uint32_t extended = instruction >> 1 & 0x3FF;
	// lfs, lfsu, lfd, lfdu, stfs, stfsu, stfd, stfdu: 48 to 55, or 535 to 759, 32 apart, with an index register.
	uint32_t kind, offset;
	if (primary >= LFS && primary < LFS + 8) {
		kind = primary - LFS;
		offset = (uint32_t)(int32_t)(int16_t)instruction;
	} else if (primary == FORM_X && extended >= 535 && extended <= 759 && (extended - 535) % 32 == 0) {
		kind = (extended - 535) / 32;
		offset = (uint32_t)gpr[instruction >> 11 & 31];
	} else {
		return false;
	}
	const uint32_t address = (base ? (uint32_t)gpr[base] : 0) + offset, bytes = kind & DOUBLE ? 8 : 4;
	uint8_t *const at = memory + address;
	if (kind & STORES)
		put(at, bytes, kind & DOUBLE ? fpr[target] : narrow(fpr[target]));
	else
		fpr[target] = kind & DOUBLE ? get(at, 8) : widen((uint32_t)get(at, 4));
	if (kind & UPDATE)
		gpr[base] = address;
	return true;
}
