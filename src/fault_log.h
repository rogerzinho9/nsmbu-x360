// What happens when an instruction can't be done: the log gets where and why. Floats at odd addresses and MEM2 the game
// reads before anything gave it memory are put right, and the game goes on; anything else ends it.
#ifndef X360_FAULT_LOG_H
#define X360_FAULT_LOG_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

void fault_log_open(void);
// How many were put right so far; the log has one line for each instruction they were at.
uint32_t fault_log_repaired(void);

#ifdef __cplusplus
}
#endif

#endif
