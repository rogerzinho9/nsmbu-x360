// Functions the runtime's hooks name that not every build of the game has: neither this disc's EU, version 0, nor the one
// with New Super Luigi U too has all of them. recomp.py skips such a hook ("hook skipped, function not in this build" in
// build/gen/report.txt), so nothing calls these; one that is called after all stops the game and says which. Weak, so
// that a build's own is used where there is one.
#include "ppc.h"

#include <stdlib.h>

#include "xsdk/log.h"

#define MISSING(name)                                                                                             \
	__attribute__((weak)) void name##_orig(Cpu *cpu)                                                              \
	{                                                                                                             \
		xsdk_log_write("FATAL: " #name " isn't in this build of the game (called from 0x%08X)", (unsigned)cpu->lr); \
		abort();                                                                                                  \
	}

MISSING(f_0252F900)
MISSING(f_0252D9C0)
