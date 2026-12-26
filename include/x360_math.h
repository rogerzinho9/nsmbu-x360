#ifndef X360_MATH_H
#define X360_MATH_H

#include <stdint.h>

// value * numerator / denominator, rounded down, without 128-bit integers, which this target lacks. Exact while
// numerator * denominator and the result fit 64 bits.
static inline uint64_t x360_mul_div(uint64_t value, uint64_t numerator, uint64_t denominator)
{
	return value / denominator * numerator + value % denominator * numerator / denominator;
}

#endif
