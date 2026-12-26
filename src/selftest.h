#ifndef X360_SELFTEST_H
#define X360_SELFTEST_H

#include <stdint.h>

// Checks the guest CPU's semantics and the renderer, controller and audio translations, using 64 bytes of guest memory at scratch. Returns a mask
// with a bit set for each failed check, 0 if all passed; selftest_name gives a bit's name. Makes no system calls, so
// tools/run_selftest.py can run it on the PC.
uint32_t selftest_run(uint32_t scratch);
const char *selftest_name(uint32_t bit);
enum { SELFTEST_COUNT = 17 };

#endif
