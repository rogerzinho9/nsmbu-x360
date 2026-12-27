#include "fault_log.h"

#include <stdbool.h>
#include <stdint.h>

#include "fault_repair.h"
#include "guest_memory.h"
#include "xsdk/kernel.h"
#include "xsdk/log.h"
#include "xsdk/thread.h"

// xsdk's docs/HARDWARE.md, "How the kernel hands a title its faults", measured the call, the record and the context.
enum {
	ORDINAL_SET_HANDLER = 0x36D,
	CONTINUE_EXECUTION = -1,
	CONTINUE_SEARCH = 0,
	PCR_STACK_BASE = 0x70,
	PCR_STACK_END = 0x74,
	FRAMES_MOST = 24,
	PLACES_MOST = 48,
	// The same page asked for this often in a row isn't short of memory.
	SAME_MOST = 8,
};
static const uint32_t ACCESS_VIOLATION = 0xC0000005, MISALIGNED = 0x80000002, ILLEGAL = 0xC000001D, PRIVILEGED = 0xC0000096;

typedef struct {
	uint32_t code, flags, nested, address, count, parameters[2];
} Record;

typedef struct {
	uint32_t flags, msr, iar, lr;
	uint64_t ctr, gpr[32];
	uint32_t cr, xer;
	uint64_t fpscr, fpr[32];
} Context;
_Static_assert(__builtin_offsetof(Context, gpr) == 0x18 && __builtin_offsetof(Context, fpr) == 0x128, "the context's places");

typedef uint32_t (*SetHandler)(uint32_t first, uint32_t handler);

static uint32_t repaired, dying;

static uint32_t read_word(uint32_t address) { return *(volatile const uint32_t *)(uintptr_t)address; }

static bool on_stack(uint32_t address, uint32_t bytes)
{
	uint32_t pcr;
	__asm__("mr %0, 13" : "=r"(pcr));
	const uint32_t high = read_word(pcr + PCR_STACK_BASE), low = read_word(pcr + PCR_STACK_END);
	return !(address & 3) && address >= low && address < high && bytes <= high - address;
}

static void log_callers(uint32_t frame)
{
	for (uint32_t i = 0; i < FRAMES_MOST && on_stack(frame, 4); i++) {
		const uint32_t next = read_word(frame);
		if (next <= frame || !on_stack(next, 8))
			break;
		xsdk_log_write("fault:   called from 0x%08X", (unsigned)read_word(next + 4));
		frame = next;
	}
}

static void log_fault(const char *what, const Record *record, const Context *context)
{
	xsdk_log_write("fault: %s: code 0x%08X at 0x%08X, %s 0x%08X, LR 0x%08X, hardware thread %u", what, (unsigned)record->code,
		(unsigned)record->address, record->code == ACCESS_VIOLATION ? (record->parameters[0] ? "writing" : "reading") : "for",
		(unsigned)record->parameters[record->code == ACCESS_VIOLATION], (unsigned)context->lr,
		(unsigned)xsdk_thread_hardware_thread());
}

static bool repair(const Record *record, Context *context)
{
	if (record->code == MISALIGNED) {
		if (!fault_repair_float(read_word(context->iar), context->gpr, context->fpr, (uint8_t *)0))
			return false;
		context->iar += 4;
		return true;
	}
	static uint32_t last, same;
	const uint32_t address = record->parameters[1];
	same = last == address ? same + 1 : 0;
	last = address;
	return record->code == ACCESS_VIOLATION && same < SAME_MOST && guest_memory_touch(address);
}

// Whether no fault at this instruction was put right before.
static bool new_place(uint32_t address)
{
	static uint32_t places[PLACES_MOST], count;
	const uint32_t known = __atomic_load_n(&count, __ATOMIC_ACQUIRE);
	for (uint32_t i = 0; i < known && i < PLACES_MOST; i++)
		if (places[i] == address)
			return false;
	if (known >= PLACES_MOST)
		return false;
	// Two threads at once lose one of the two, no more.
	places[known] = address;
	__atomic_store_n(&count, known + 1, __ATOMIC_RELEASE);
	return true;
}

uint32_t fault_log_repaired(void) { return repaired; }

static int32_t handler(uint32_t pointers)
{
	if (!on_stack(pointers, 8))
		return CONTINUE_SEARCH;
	const Record *const record = (const Record *)(uintptr_t)read_word(pointers);
	Context *const context = (Context *)(uintptr_t)read_word(pointers + 4);
	if (record->code != ACCESS_VIOLATION && record->code != MISALIGNED && record->code != ILLEGAL && record->code != PRIVILEGED)
		return CONTINUE_SEARCH;
	if (repair(record, context)) {
		__atomic_fetch_add(&repaired, 1, __ATOMIC_RELAXED);
		if (new_place(record->address))
			log_fault("put right", record, context);
		return CONTINUE_EXECUTION;
	}
	// One of this handler's own, or a second thread's, while the first is told of.
	if (__atomic_exchange_n(&dying, 1, __ATOMIC_ACQUIRE))
		return CONTINUE_SEARCH;
	// Nothing writes the lines that wait once the title ends.
	(void)xsdk_log_set_async(false);
	log_fault("FAIL, the game ends", record, context);
	for (uint32_t i = 0; i < 32; i += 8)
		xsdk_log_write("fault:   r%-2u %08X %08X %08X %08X %08X %08X %08X %08X", (unsigned)i, (unsigned)context->gpr[i],
			(unsigned)context->gpr[i + 1], (unsigned)context->gpr[i + 2], (unsigned)context->gpr[i + 3],
			(unsigned)context->gpr[i + 4], (unsigned)context->gpr[i + 5], (unsigned)context->gpr[i + 6],
			(unsigned)context->gpr[i + 7]);
	log_callers((uint32_t)context->gpr[1]);
	xsdk_log_write("fault: %u put right before it", (unsigned)repaired);
	// A controller would go on shaking.
	const INPUT_VIBRATION still = { 0, 0 };
	for (uint32_t player = 0; player < 4; player++)
		(void)XamInputSetState(player, 0, &still);
	XamLoaderTerminateTitle();
	return CONTINUE_SEARCH;
}

void fault_log_open(void)
{
	HANDLE kernel = 0;
	SetHandler set = NULL;
	if (XexGetModuleHandle("xboxkrnl.exe", &kernel) != 0 || XexGetProcedureAddress(kernel, ORDINAL_SET_HANDLER, (void **)&set) < 0 ||
		!set) {
		xsdk_log_write("fault: the kernel has no hook for faults, so they aren't logged");
		return;
	}
	const uint32_t address = (uint32_t)(uintptr_t)handler;
	xsdk_log_write("fault: faults are logged from here on, 0x%08X", (unsigned)set(address, address));
	guest_memory_on_demand();
}
