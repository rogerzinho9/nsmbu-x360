// Replaces nsmbu-recomp/runtime/include/ppc.h for the Xbox 360. tools/stage.py puts it in that place, with upstream
// as ppc_upstream.h, so generated game code and the runtime get this version.
//
// Upstream targets little-endian 64-bit hosts. Xenon is big-endian PowerPC with 32-bit pointers, so:
//   - guest and host byte order match: the byte swaps go away and a guest load is one lwz;
//   - guest addresses are host addresses (base 0), as x360_memory_map.h lays out;
//   - mfcr's bit packing assumed a little-endian load and is replaced.
#ifndef X360_PPC_H
#define X360_PPC_H

#if !defined(__BYTE_ORDER__) || __BYTE_ORDER__ != __ORDER_BIG_ENDIAN__ || __SIZEOF_POINTER__ != 4
#error "nsmbu-x360/include/ppc.h is only for the Xbox 360 toolchain"
#endif

// The headers upstream includes come first, so the macros below only touch upstream's own code.
#include <math.h>
#include <stdint.h>
#include <string.h>

#define __builtin_bswap16(value) (value)
#define __builtin_bswap32(value) (value)
#define __builtin_bswap64(value) (value)
#define ppc_mfcr ppc_mfcr_little_endian

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wint-to-pointer-cast"
#include "ppc_upstream.h"
#ifndef __cplusplus
// Upstream's base, 0x200000000000, keeps only its low word in a 32-bit pointer. That word must stay 0.
_Static_assert((uint32_t)(uintptr_t)PPC_MEM_BASE == 0, "upstream's guest base no longer truncates to 0");
#endif
#pragma GCC diagnostic pop

#undef ppc_mfcr
#undef __builtin_bswap16
#undef __builtin_bswap32
#undef __builtin_bswap64
#undef PPC_MEM_BASE
#define PPC_MEM_BASE ((uint8_t *)0)

// CR bit 0 is the most significant. Each of c->cr's bytes holds 0 or 1.
static inline uint32_t ppc_mfcr(const Cpu *c)
{
	uint32_t value = 0;
	for (int i = 0; i < 32; i++)
		value = value << 1 | (c->cr[i] & 1u);
	return value;
}

// Upstream's also asks whether calls are traced. tools/lean_calls.py leaves it only where it's needed, and adds
// PPC_LOOP_CHECK and ppc_dispatch_to.
#undef PPC_ENTER
#define PPC_ENTER(address) \
	do { \
		if (__builtin_expect(g_core_preempt[c->core], 0)) \
			ppc_preempt(c); \
	} while (0)
#define PPC_LOOP_CHECK(c) \
	do { \
		PPC_LOOP(); \
		if (__builtin_expect(g_core_preempt[(c)->core], 0)) \
			ppc_preempt(c); \
	} while (0)

#ifdef __cplusplus
extern "C"
#endif
// ppc_dispatch for c->pc, which is `address` (src/dispatch_recent.cpp).
void ppc_dispatch_to(Cpu *c, uint32_t address);

#endif
