// The game's sound driver, one object made by whoever asks for it first. The game marks it as made before it is, so a
// thread that asked in between used lists not there yet and the game closed as it opened, about once in 25 times.
#pragma once

#include <stdint.h>

#include "ppc.h"

#ifdef __cplusplus
extern "C" {
#endif

// Is it made? If not, the caller makes it and then says so; the others wait for that. Whoever makes it may ask again.
uint32_t sound_driver_made(Cpu *cpu);
void sound_driver_done(void);

#ifdef __cplusplus
}
#endif
