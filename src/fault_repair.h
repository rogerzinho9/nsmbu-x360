// The Wii U's CPU loads and stores floats at any address; the 360's stops with an exception at one that isn't aligned.
// This does such an instruction's work instead.
#ifndef X360_FAULT_REPAIR_H
#define X360_FAULT_REPAIR_H

#include <stdbool.h>
#include <stdint.h>

// memory: where address 0 is, NULL on the console. gpr and fpr are the 32 registers' 64 bits each. False if the
// instruction isn't a float's load or store; then nothing changed.
bool fault_repair_float(uint32_t instruction, uint64_t *gpr, uint64_t *fpr, uint8_t *memory);

#endif
