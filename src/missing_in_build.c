// Functions the runtime's hooks name that this build of the game (EU, version 0) doesn't have. recomp.py skips such a
// hook ("hook skipped, function not in this build" in build/gen/report.txt), so nothing calls these; one that is called
// after all stops the game and says which. A build that has one fails to link here: delete it then.
#include "ppc.h"

#include <stdlib.h>

#include "xsdk/log.h"

void f_0252F900_orig(Cpu *cpu)
{
	xsdk_log_write("FATAL: f_0252F900 isn't in this build of the game (called from 0x%08X)", (unsigned)cpu->lr);
	abort();
}
