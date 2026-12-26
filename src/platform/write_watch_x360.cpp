// Replaces nsmbu-recomp/runtime/src/core/write_watch.cpp. That one write-protects pages and catches the fault; xsdk
// has no fault handler yet (xsdk:SCOPE.md, milestone 40). With tracking inactive the runtime samples textures for
// changes instead, which its author measured finding some changes many frames late.
#include "core/write_watch.h"

namespace wwatch {

bool init(uint8_t *, uint64_t) { return false; }
bool active() { return false; }
uint64_t arm(uint32_t, uint32_t) { return 0; }
bool written_since(uint32_t, uint32_t, uint64_t) { return true; }
uint32_t collect_written_pages(uint32_t, uint32_t, uint64_t, uint32_t *, uint32_t) { return 0; }
bool page_span(uint32_t, uint32_t, uint32_t &, uint32_t &, uint32_t &) { return false; }
bool readable(uint32_t address, uint32_t size) { return address >= 0x10000 && size <= UINT32_MAX - address; }
bool changed_since(uint32_t, uint32_t, uint64_t) { return true; }
uint64_t write_seq() { return 0; }
void enable_hints() {}
void hint(uint32_t, uint32_t) {}
void host_write_begin(uint32_t, uint32_t) {}
void host_write_end(uint32_t, uint32_t) {}
void take_stats(uint64_t &faults, uint64_t &protected_pages) { faults = protected_pages = 0; }
void take_hint_stats(uint64_t &calls, uint64_t &bytes) { calls = bytes = 0; }
uint64_t protect_failures() { return 0; }

}
