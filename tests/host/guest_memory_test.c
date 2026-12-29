// Runs src/guest_memory.c on the PC, where a touch of a page without memory faults as on the console: blocks come and go
// as the game's heaps', two threads use them, and what is written must stay. usage: cc -std=gnu11 -Iinclude -Isrc -idirafter XSDK/include
// tests/host/guest_memory_test.c -lpthread -o T && T [ROUNDS]
#define _GNU_SOURCE
#define X360_HOST_TEST
#define XSDK_KERNEL_H
#define XSDK_LOG_H
#define XSDK_THREAD_H
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

typedef int32_t NTSTATUS;
typedef pthread_mutex_t RTL_CRITICAL_SECTION;
typedef struct {
	uint32_t size;
	struct {
		uint32_t available_pages;
	} title;
} MM_QUERY_STATISTICS_RESULT;
enum { MEM_COMMIT = 0x1000, MEM_RESERVE = 0x2000, MEM_DECOMMIT = 0x4000, MEM_LARGE_PAGES = 0x20000000, PAGE_READWRITE = 4 };
enum { TITLE_PAGES = 480 * 256 };
static volatile int32_t given_pages;
// What the renderer and the map's cache have, in the test of memory running out; then a page more than there are fails.
static volatile int32_t held_pages, cache_pages;
static uint8_t given[1 << 20];

static bool NT_SUCCESS(NTSTATUS status) { return status >= 0; }
static void change(uintptr_t base, uint32_t bytes, uint8_t to)
{
	for (uintptr_t page = base >> 12; page < (base + bytes + 4095) >> 12; page++)
		if (__atomic_exchange_n(&given[page], to, __ATOMIC_RELAXED) != to)
			__atomic_fetch_add(&given_pages, to ? 1 : -1, __ATOMIC_RELAXED);
}
static NTSTATUS NtAllocateVirtualMemory(void **base, uint32_t *bytes, uint32_t type, uint32_t protect, uint32_t debug)
{
	(void)protect, (void)debug;
	if (type & MEM_RESERVE && mmap(*base, *bytes, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0) != *base)
		return -1;
	if (type & MEM_COMMIT) {
		if (given_pages + held_pages + cache_pages + (int32_t)(*bytes >> 12) > TITLE_PAGES || mprotect(*base, *bytes, PROT_READ | PROT_WRITE))
			return -1;
		change((uintptr_t)*base, *bytes, 1);
	}
	return 0;
}
static NTSTATUS NtFreeVirtualMemory(void **base, uint32_t *bytes, uint32_t type, uint32_t debug)
{
	(void)type, (void)debug;
	change((uintptr_t)*base, *bytes, 0);
	return madvise(*base, *bytes, MADV_DONTNEED) || mprotect(*base, *bytes, PROT_NONE) ? -1 : 0;
}
static NTSTATUS MmQueryStatistics(MM_QUERY_STATISTICS_RESULT *statistics)
{
	statistics->title.available_pages = (uint32_t)(TITLE_PAGES - given_pages - held_pages - cache_pages);
	return 0;
}
static void KeQuerySystemTime(uint64_t *time)
{
	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);
	*time = (uint64_t)now.tv_sec * 10000000 + (uint64_t)now.tv_nsec / 100;
}
static void RtlInitializeCriticalSection(RTL_CRITICAL_SECTION *section)
{
	pthread_mutexattr_t recursive;
	pthread_mutexattr_init(&recursive);
	pthread_mutexattr_settype(&recursive, PTHREAD_MUTEX_RECURSIVE);
	pthread_mutex_init(section, &recursive);
}
static void RtlEnterCriticalSection(RTL_CRITICAL_SECTION *section) { pthread_mutex_lock(section); }
static void RtlLeaveCriticalSection(RTL_CRITICAL_SECTION *section) { pthread_mutex_unlock(section); }
static void xsdk_thread_sleep(uint32_t ms) { usleep(ms * 1000); }
static void xsdk_log_write(const char *format, ...)
{
	va_list arguments;
	va_start(arguments, format);
	if (getenv("VERBOSE")) {
		vprintf(format, arguments);
		puts("");
	}
	va_end(arguments);
}

#include "../../src/guest_memory.c"

static volatile uint32_t faults;

static void fault(int signal_number, siginfo_t *info, void *context)
{
	(void)signal_number, (void)context;
	faults++;
	if (!guest_memory_touch((uint32_t)(uintptr_t)info->si_addr))
		_exit(3);
}

enum { BLOCKS = 48, HEADER = 0x10, SLOT = 4 << 20, WRITTEN = 24 };
typedef struct {
	uint32_t base, seed, rounds;
	bool good;
} Part;

static uint32_t next(uint32_t *seed) { return *seed = *seed * 1664525 + 1013904223, *seed >> 8; }
static volatile uint32_t *word(uint32_t address) { return (volatile uint32_t *)(uintptr_t)address; }

// Each block has a slot of addresses of its own; its words are written at random, and read again before it goes.
static void *play(void *argument)
{
	Part *const part = argument;
	static __thread struct {
		uint32_t bytes, at[WRITTEN], value[WRITTEN];
	} blocks[BLOCKS];
	part->good = true;
	for (uint32_t round = 0; round < part->rounds + BLOCKS; round++) {
		const uint32_t i = round < part->rounds ? next(&part->seed) % BLOCKS : round - part->rounds;
		const uint32_t address = part->base + i * SLOT + 0x20 * (i % 7), start = address + HEADER;
		if (blocks[i].bytes) {
			for (uint32_t j = 0; j < WRITTEN; j++) {
				bool later = false;
				for (uint32_t k = j + 1; k < WRITTEN; k++)
					later |= blocks[i].at[k] == blocks[i].at[j];
				part->good &= later || *word(start + blocks[i].at[j]) == blocks[i].value[j];
			}
			guest_heap_release(address + 0x100, blocks[i].bytes - 0x100);
			blocks[i].bytes = 0;
			continue;
		}
		if (round >= part->rounds)
			continue;
		const uint32_t bytes = (0x200 + next(&part->seed) % (next(&part->seed) % 2 ? 0x20000 : SLOT - 0x2000)) & ~3u;
		guest_heap_block(part, address, HEADER, bytes);
		blocks[i].bytes = bytes;
		*word(address) = 1;
		*word(start + bytes) = 2;
		if (next(&part->seed) % 4 == 0) {
			// As the renderer, a file's read or the game's own zeroing would.
			part->good &= guest_memory_give(start, bytes);
			guest_heap_zero(start, bytes);
			for (uint32_t at = 0; at < bytes; at += 1020)
				part->good &= !*word(start + (at & ~3u));
		}
		for (uint32_t j = 0; j < WRITTEN; j++) {
			blocks[i].at[j] = next(&part->seed) % (bytes / 4) * 4;
			*word(start + blocks[i].at[j]) = blocks[i].value[j] = next(&part->seed);
		}
	}
	return NULL;
}

static volatile bool held_all_along, held_for_spare;
// The renderer shows no frame for a while, and makes room only then. The picture must be held for as long as that takes,
// but not in the first 300 ms, when what is asked for is there and only room to spare is waited for.
static void *render_late(void *argument)
{
	(void)argument;
	enum { LATE_MS = 3300, SPARE_MS = 250, HELD_BY_MS = 700, STEP_MS = 10 };
	while (!guest_memory_asked())
		usleep(1000);
	held_all_along = true;
	for (uint32_t ms = 0; ms < LATE_MS; ms += STEP_MS) {
		usleep(STEP_MS * 1000);
		const bool held = guest_memory_picture_held();
		held_all_along &= held || ms < HELD_BY_MS;
		held_for_spare |= held && ms < SPARE_MS;
	}
	held_pages = 0;
	guest_memory_trimmed();
	return NULL;
}
static void give_cache_back(void) { cache_pages = 0; }

// The course has begun: it asks for a page now and then, which must not keep its picture off the screen.
static bool goes_on(void)
{
	enum { BASE = 0x24000000, BYTES = 8 << 20, FOR_MS = 1500, STEP_MS = 10 };
	guest_heap_block(&faults, BASE, HEADER, BYTES);
	for (uint32_t ms = 0; ms < FOR_MS && guest_memory_picture_held(); ms += STEP_MS) {
		guest_memory_give(BASE + 0x1000 + ms / STEP_MS * 4096, 4096);
		usleep(STEP_MS * 1000);
	}
	const bool on = !guest_memory_picture_held();
	guest_heap_release(BASE, BYTES + 0x2000);
	return on;
}

// A course of 24 MB comes in with 8 MB free: 8 more are the map's cache's, and the rest the renderer's.
static bool runs_short(void)
{
	enum { BASE = 0x20000000, BYTES = 24 << 20, FREE = 8 << 8, CACHE = 8 << 8 };
	guest_memory_on_short(give_cache_back);
	guest_heap_block(&faults, BASE, HEADER, BYTES);
	cache_pages = CACHE;
	held_pages = TITLE_PAGES - given_pages - FREE - CACHE;
	pthread_t renderer;
	pthread_create(&renderer, NULL, render_late, NULL);
	for (uint32_t at = 0; at < BYTES; at += 4096)
		*word(BASE + HEADER + at) = at;
	pthread_join(renderer, NULL);
	bool good = !cache_pages && !held_pages && held_all_along && !held_for_spare && guest_memory_picture_held() && goes_on();
	// A new scene ends it at once.
	picture_held = 1;
	last_given = now_ms();
	guest_memory_new_scene();
	good &= !guest_memory_picture_held();
	for (uint32_t at = 0; at < BYTES; at += 4096)
		good &= *word(BASE + HEADER + at) == at;
	guest_heap_release(BASE, BYTES + 0x2000);
	return good;
}

int main(int count, char **arguments)
{
	const uint32_t rounds = count > 1 ? (uint32_t)atoi(arguments[1]) : 20000;
	struct sigaction action = { .sa_sigaction = fault, .sa_flags = SA_SIGINFO | SA_NODEFER };
	sigaction(SIGSEGV, &action, NULL);
	guest_memory_on_demand();
	if (!guest_memory_init())
		return 2;
	const uint32_t used = pages_used;
	guest_heap_block(&faults, 0x2B000000, HEADER, 8 << 20);
	const int32_t before = given_pages;
	*word(0x2B400004) = 5;
	bool good = given_pages - before == DEMAND_PAGES && guest_memory_has(0x2B400000, 64 << 10) && !guest_memory_has(0x2B000000, 8 << 20) &&
		guest_memory_give(0x2B000000, 8 << 20) && *word(0x2B400004) == 5 && !guest_memory_give(0x2C000000, 4096);
	guest_heap_release(0x2B000000, (8 << 20) + 0x2000);
	const bool short_good = runs_short();
	good &= short_good;
	Part parts[2] = { { 0x11000000, 1, rounds, false }, { 0x1E000000, 2, rounds, false } };
	pthread_t threads[2];
	for (uint32_t i = 0; i < 2; i++)
		pthread_create(&threads[i], NULL, play, &parts[i]);
	for (uint32_t i = 0; i < 2; i++) {
		pthread_join(threads[i], NULL);
		good &= parts[i].good;
	}
	uint32_t has = 0, in_use = 0, idle = 0;
	for (uint32_t page = 0; page < PAGE_COUNT; page++) {
		has += pages[page] & PAGE_HAS_MEMORY;
		in_use += (pages[page] & PAGE_USED) != 0;
		idle += pages[page] == PAGE_HAS_MEMORY;
		good &= given[(X360_LOW_HEAPS_BASE >> 12) + page] == (pages[page] & PAGE_HAS_MEMORY);
	}
	good &= has == pages_with_memory && in_use == pages_used && idle == pages_idle;
	printf("%s: %u rounds, %u faults put right, %u pages in use where it began with %u\n", good ? "PASS" : "FAIL", rounds, faults,
		pages_used, used);
	return !good;
}
