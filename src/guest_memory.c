#include "guest_memory.h"

#include <stddef.h>
#include <string.h>

#include "x360_memory_map.h"
#include "xsdk/kernel.h"
#include "xsdk/log.h"
#include "xsdk/thread.h"

enum { KERNEL_PAGE_BYTES = 4096 };

// xsdk's sbrk reads this: without it, newlib's heap reserves all free memory from 0x00070000 up, MEM2 included.
extern const uint32_t xsdk_sbrk_max_bytes;
const uint32_t xsdk_sbrk_max_bytes = X360_HOST_HEAP_BYTES;

typedef struct {
	const char *name;
	uint32_t base;
	uint32_t bytes;
	uint32_t type;
} Region;

static const Region regions[] = {
	{ "code", X360_GUEST_TEXT_BASE, X360_GUEST_TEXT_BYTES, MEM_RESERVE },
	{ "MEM2", X360_MEM2_BASE, X360_MEM2_BYTES, MEM_RESERVE },
	{ "runtime", X360_RUNTIME_BASE, X360_RUNTIME_BYTES, MEM_RESERVE },
	{ "data imports", X360_DATA_IMPORTS_BASE, X360_DATA_IMPORTS_BYTES, MEM_RESERVE | MEM_COMMIT },
	{ "MEM1", X360_MEM1_BASE, X360_MEM1_BYTES, MEM_RESERVE },
	{ "foreground bucket", X360_FG_BUCKET_BASE, X360_FG_BUCKET_BYTES, MEM_RESERVE },
};

static bool ready;

// MEM2's pages.
// PAGE_TAKEN: in use, but its memory was taken as nothing will read it again.
enum { PAGE_HAS_MEMORY = 1, PAGE_USED = 2, PAGE_TAKEN = 4, PAGE_COUNT = X360_MEM2_BYTES / KERNEL_PAGE_BYTES };
// What a heap's own code writes at the ends of a block it will use: the heap's object and its first free block.
enum { HEAP_END_BYTES = 0x100 };
static uint8_t pages[PAGE_COUNT];
static uint32_t pages_with_memory, pages_used, most_pages_used, pages_taken;
// Goes up when a page guest_memory_take took is given out again or loses its block.
static volatile uint32_t taken_returned;
// Unused pages that still have memory; without any, going through all pages is for nothing.
static uint32_t pages_idle;
static RTL_CRITICAL_SECTION page_lock;
static const void *volatile sparse_thread;

// The regions only reserved, other than MEM2: a part gets its memory when first touched, as the game uses little of them.
// The emulator lets a touch without memory pass; the console faults.
enum { PART_BYTES = 64 * 1024 };
static bool mem1_parts[X360_MEM1_BYTES / PART_BYTES], code_parts[X360_GUEST_TEXT_BYTES / PART_BYTES + 1],
	runtime_parts[X360_RUNTIME_BYTES / PART_BYTES], bucket_parts[X360_FG_BUCKET_BYTES / PART_BYTES];
static uint32_t parts_with_memory;

static uint32_t page_of(uint32_t address)
{
	if (address < X360_MEM2_BASE)
		return 0;
	const uint32_t page = (address - X360_MEM2_BASE) / KERNEL_PAGE_BYTES;
	return page < PAGE_COUNT ? page : PAGE_COUNT;
}

static bool change_pages(uint32_t first, uint32_t count, bool commit)
{
	void *base = (void *)(X360_MEM2_BASE + first * KERNEL_PAGE_BYTES);
	uint32_t bytes = count * KERNEL_PAGE_BYTES;
	return NT_SUCCESS(commit ? NtAllocateVirtualMemory(&base, &bytes, MEM_COMMIT, PAGE_READWRITE, 0)
							 : NtFreeVirtualMemory(&base, &bytes, MEM_DECOMMIT, 0));
}

// Takes the memory of the pages no block uses. Not done as blocks are freed, as the game may ask for them again soon.
static void reclaim(void)
{
	uint32_t taken = 0;
	if (!pages_idle)
		return;
	for (uint32_t first = 0; first < PAGE_COUNT;) {
		uint32_t end = first;
		while (end < PAGE_COUNT && pages[end] == PAGE_HAS_MEMORY)
			end++;
		if (end == first) {
			first++;
			continue;
		}
		if (change_pages(first, end - first, false)) {
			for (uint32_t page = first; page < end; page++)
				pages[page] = 0;
			taken += end - first;
		}
		first = end;
	}
	pages_with_memory -= taken;
	pages_idle = 0;
	xsdk_log_write("memory: took back %u KB of MEM2, %u KB in use", (unsigned)taken * 4, (unsigned)pages_used * 4);
}

static uint32_t free_kb(void)
{
	MM_QUERY_STATISTICS_RESULT statistics = { .size = sizeof statistics };
	return NT_SUCCESS(MmQueryStatistics(&statistics)) ? statistics.title.available_pages * (KERNEL_PAGE_BYTES >> 10) : ~0u;
}

static uint32_t now_ms(void)
{
	enum { SYSTEM_TIME_PER_MS = 10000 };
	uint64_t time;
	KeQuerySystemTime(&time);
	return (uint32_t)(time / SYSTEM_TIME_PER_MS);
}

// What the renderer keeps to draw faster it can let go of, at the end of a frame of its own.
enum { LOW_KB = 8 << 10, ROOM_KB = 4 << 10, WAIT_MS = 10, WAITS_MOST = 30, REST_MS = 2000, IDLE_LEAST = 256 };
static volatile uint32_t room_asked;

// The memory of the pages no block uses, if they are at least this many.
static void reclaim_idle(uint32_t least)
{
	RtlEnterCriticalSection(&page_lock);
	if (pages_idle >= least)
		reclaim();
	RtlLeaveCriticalSection(&page_lock);
}

bool guest_memory_short(void)
{
#ifdef X360_TEST_SHORT
	return true;
#else
	if (free_kb() < LOW_KB)
		reclaim_idle(IDLE_LEAST);
	return room_asked || free_kb() < LOW_KB;
#endif
}

void guest_memory_trimmed(void) { room_asked = 0; }

// Has the renderer make room before these pages are given memory. Not under page_lock, which it takes.
static void ask_room(uint32_t first, uint32_t end)
{
	// Asking didn't help a moment ago: when that was.
	static volatile uint32_t rested_from, resting;
	uint32_t wanted = 0;
	for (uint32_t page = first; page < end && page < PAGE_COUNT; page++)
		wanted += !(pages[page] & PAGE_HAS_MEMORY);
	const uint32_t needed_kb = wanted * (KERNEL_PAGE_BYTES >> 10) + ROOM_KB;
	if (!wanted || free_kb() >= needed_kb)
		return;
	reclaim_idle(1);
	if (free_kb() >= needed_kb || (resting && now_ms() - rested_from < REST_MS))
		return;
	room_asked = 1;
	for (uint32_t i = 0; i < WAITS_MOST && room_asked; i++)
		xsdk_thread_sleep(WAIT_MS);
	rested_from = now_ms();
	resting = free_kb() < needed_kb;
}

static bool give_memory(uint32_t first, uint32_t count)
{
	enum { LOG_EVERY_PAGES = 256 };
	static uint32_t most_logged;
	if (pages_with_memory + count > X360_MEM2_COMMIT_BYTES / KERNEL_PAGE_BYTES)
		reclaim();
	if (pages_with_memory + count > X360_MEM2_COMMIT_BYTES / KERNEL_PAGE_BYTES || !change_pages(first, count, true)) {
		reclaim();
		if (!change_pages(first, count, true)) {
			static uint32_t logged;
			if (logged++ < 20)
				xsdk_log_write("FAIL: no memory for %u KB of MEM2 at 0x%08X; %u KB have it", (unsigned)count * 4,
					(unsigned)(X360_MEM2_BASE + first * KERNEL_PAGE_BYTES), (unsigned)pages_with_memory * 4);
			return false;
		}
		if (pages_with_memory + count > X360_MEM2_COMMIT_BYTES / KERNEL_PAGE_BYTES &&
			pages_with_memory + count > most_logged + LOG_EVERY_PAGES) {
			most_logged = pages_with_memory + count;
			xsdk_log_write("memory: MEM2 is over its %u MB: %u KB", (unsigned)(X360_MEM2_COMMIT_BYTES >> 20),
				(unsigned)most_logged * 4);
		}
	}
	pages_with_memory += count;
	return true;
}

void guest_heap_commit(uint32_t address, uint32_t bytes)
{
	if (!bytes)
		return;
	if (address < X360_MEM2_BASE) {
		for (uint32_t at = address & ~(PART_BYTES - 1u); at < address + bytes; at += PART_BYTES)
			guest_memory_touch(at);
		return;
	}
	const uint32_t first = page_of(address), end = page_of(address + bytes - 1) + 1;
	// Pages in use only change when their user frees them.
	if (end - first <= 2 && end <= PAGE_COUNT && pages[first] == (PAGE_HAS_MEMORY | PAGE_USED) &&
		pages[end - 1] == (PAGE_HAS_MEMORY | PAGE_USED))
		return;
	ask_room(first, end);
	RtlEnterCriticalSection(&page_lock);
	for (uint32_t page = first; page < end && page < PAGE_COUNT;) {
		if (!(pages[page] & PAGE_USED)) {
			if (pages[page] & PAGE_HAS_MEMORY)
				pages_idle--;
			pages[page] |= PAGE_USED;
			pages_used++;
		}
		if (pages[page] & PAGE_HAS_MEMORY) {
			page++;
			continue;
		}
		uint32_t last = page;
		for (; last < end && last < PAGE_COUNT && !(pages[last] & PAGE_HAS_MEMORY); last++)
			if (!(pages[last] & PAGE_USED)) {
				pages[last] |= PAGE_USED;
				pages_used++;
			}
		// Without it, a touch of them faults, and that asks once more.
		const bool given = give_memory(page, last - page);
		for (; page < last; page++) {
			if (pages[page] & PAGE_TAKEN) {
				pages_taken--;
				taken_returned++;
			}
			pages[page] = given ? PAGE_HAS_MEMORY | PAGE_USED : PAGE_USED;
		}
	}
	if (pages_used > most_pages_used)
		most_pages_used = pages_used;
	RtlLeaveCriticalSection(&page_lock);
}

void guest_heap_release(uint32_t address, uint32_t bytes)
{
	const uint32_t first = page_of(address + KERNEL_PAGE_BYTES - 1), end = page_of(address + bytes);
	if (bytes < KERNEL_PAGE_BYTES || bytes > X360_MEM2_BYTES || first >= end)
		return;
	RtlEnterCriticalSection(&page_lock);
	for (uint32_t page = first; page < end; page++) {
		if (pages[page] & PAGE_TAKEN) {
			pages[page] = 0;
			pages_taken--;
			taken_returned++;
		} else if (pages[page] & PAGE_USED) {
			pages[page] &= ~PAGE_USED;
			pages_used--;
			pages_idle += pages[page] & PAGE_HAS_MEMORY;
		}
	}
	RtlLeaveCriticalSection(&page_lock);
}

void guest_heap_zero(uint32_t address, uint32_t bytes)
{
	const uint32_t end = address + bytes;
	RtlEnterCriticalSection(&page_lock);
	for (uint32_t at = address; at < end;) {
		const uint32_t next = (at | (KERNEL_PAGE_BYTES - 1)) + 1, stop = next < end ? next : end, page = page_of(at);
		if (page < PAGE_COUNT && pages[page] & PAGE_HAS_MEMORY)
			memset((void *)at, 0, stop - at);
		at = stop;
	}
	RtlLeaveCriticalSection(&page_lock);
}

void guest_memory_take(uint32_t address, uint32_t bytes)
{
	const uint32_t first = page_of(address + KERNEL_PAGE_BYTES - 1), end = page_of(address + bytes);
	if (address < X360_MEM2_BASE || bytes < KERNEL_PAGE_BYTES || first >= end)
		return;
	RtlEnterCriticalSection(&page_lock);
	bool all = true;
	for (uint32_t page = first; page < end; page++)
		all &= pages[page] == (PAGE_HAS_MEMORY | PAGE_USED);
	if (all && change_pages(first, end - first, false)) {
		for (uint32_t page = first; page < end; page++)
			pages[page] = PAGE_TAKEN;
		pages_with_memory -= end - first;
		pages_used -= end - first;
		pages_taken += end - first;
	}
	RtlLeaveCriticalSection(&page_lock);
}

bool guest_memory_taken(uint32_t address, uint32_t bytes)
{
	const uint32_t first = page_of(address + KERNEL_PAGE_BYTES - 1), end = page_of(address + bytes);
	if (address < X360_MEM2_BASE || bytes < KERNEL_PAGE_BYTES || first >= end)
		return false;
	for (uint32_t page = first; page < end; page++)
		if (pages[page] != PAGE_TAKEN)
			return false;
	return true;
}

uint32_t guest_memory_returned(void)
{
	return taken_returned;
}

void guest_heap_sparse(const void *thread, bool sparse)
{
	sparse_thread = sparse ? thread : NULL;
}

void guest_heap_block(const void *thread, uint32_t address, uint32_t header, uint32_t bytes)
{
	// The heap also writes the header of what is left, right after the block.
	const uint32_t next = 0x20;
	if (sparse_thread != thread || bytes <= HEAP_END_BYTES * 2) {
		guest_heap_commit(address, header + bytes + next);
		return;
	}
	guest_heap_commit(address, header + HEAP_END_BYTES);
	guest_heap_commit(address + header + bytes - HEAP_END_BYTES, HEAP_END_BYTES + next);
}

bool guest_memory_has(uint32_t address, uint32_t bytes)
{
	if (address >= X360_MEM1_BASE && address < X360_MEM1_BASE + X360_MEM1_BYTES && bytes) {
		const uint32_t most = X360_MEM1_BASE + X360_MEM1_BYTES - address, last = address + (bytes < most ? bytes : most) - 1;
		for (uint32_t part = (address - X360_MEM1_BASE) / PART_BYTES; part <= (last - X360_MEM1_BASE) / PART_BYTES; part++)
			if (!mem1_parts[part])
				return false;
		return true;
	}
	if (address < X360_MEM2_BASE || address >= X360_MEM2_BASE + X360_MEM2_BYTES || !bytes)
		return true;
	const uint32_t end = page_of(address + bytes - 1);
	for (uint32_t page = page_of(address); page <= end; page++)
		if (page >= PAGE_COUNT || !(pages[page] & PAGE_HAS_MEMORY))
			return false;
	return true;
}

static bool touch_part(bool *parts, uint32_t region, uint32_t region_bytes, uint32_t address)
{
	const uint32_t part = (address - region) / PART_BYTES;
	RtlEnterCriticalSection(&page_lock);
	if (!parts[part]) {
		void *base = (void *)(region + part * PART_BYTES);
		const uint32_t left = region_bytes - part * PART_BYTES;
		uint32_t bytes = left < PART_BYTES ? left : PART_BYTES;
		parts[part] = NT_SUCCESS(NtAllocateVirtualMemory(&base, &bytes, MEM_COMMIT, PAGE_READWRITE, 0));
		parts_with_memory += parts[part];
	}
	const bool has = parts[part];
	RtlLeaveCriticalSection(&page_lock);
	return has;
}

bool guest_memory_touch(uint32_t address)
{
	if (address >= X360_MEM1_BASE && address < X360_MEM1_BASE + X360_MEM1_BYTES)
		return touch_part(mem1_parts, X360_MEM1_BASE, X360_MEM1_BYTES, address);
	if (address >= X360_GUEST_TEXT_BASE && address < X360_GUEST_TEXT_BASE + X360_GUEST_TEXT_BYTES)
		return touch_part(code_parts, X360_GUEST_TEXT_BASE, X360_GUEST_TEXT_BYTES, address);
	if (address >= X360_RUNTIME_BASE && address < X360_RUNTIME_BASE + X360_RUNTIME_BYTES)
		return touch_part(runtime_parts, X360_RUNTIME_BASE, X360_RUNTIME_BYTES, address);
	if (address >= X360_FG_BUCKET_BASE && address < X360_FG_BUCKET_BASE + X360_FG_BUCKET_BYTES)
		return touch_part(bucket_parts, X360_FG_BUCKET_BASE, X360_FG_BUCKET_BYTES, address);
	if (address < X360_MEM2_BASE || address >= X360_MEM2_BASE + X360_MEM2_BYTES)
		return false;
	guest_heap_commit(address, 1);
	return pages[page_of(address)] & PAGE_HAS_MEMORY;
}

void guest_memory_log_use(void)
{
	guest_memory_log_free("now");
	xsdk_log_write("memory: MEM2 has %u KB in use, %u KB at most, %u KB with memory, %u KB taken", (unsigned)pages_used * 4,
		(unsigned)most_pages_used * 4, (unsigned)pages_with_memory * 4, (unsigned)pages_taken * 4);
	xsdk_log_write("memory: MEM1, code, runtime and foreground bucket have %u KB with memory", (unsigned)(parts_with_memory * (PART_BYTES >> 10)));
}

static bool allocate(const Region *region)
{
	void *base = (void *)region->base;
	uint32_t bytes = region->bytes;
	const NTSTATUS status = NtAllocateVirtualMemory(&base, &bytes, region->type, PAGE_READWRITE, 0);
	const bool placed = NT_SUCCESS(status) && (uint32_t)base == region->base && bytes >= region->bytes;
	xsdk_log_write("%s: guest %s, %u KB at 0x%08X (asked 0x%08X, status 0x%08X)", placed ? "PASS" : "FAIL",
		region->name, (unsigned)(region->bytes >> 10), (unsigned)(uint32_t)base, (unsigned)region->base,
		(unsigned)status);
	return placed;
}

bool guest_memory_init(void)
{
	bool all_placed = true;
	for (size_t i = 0; i < sizeof regions / sizeof regions[0]; i++)
		all_placed &= allocate(&regions[i]);
	if (all_placed) {
		RtlInitializeCriticalSection(&page_lock);
		guest_heap_commit(X360_MEM2_BASE, X360_MEM2_STATIC_BYTES);
		// The game's MEM1 heap puts its header here as it starts.
		const bool header = guest_memory_touch(X360_MEM1_BASE);
		xsdk_log_write("%s: memory for the start of MEM1", header ? "PASS" : "FAIL");
		all_placed &= header;
	}
	ready = all_placed;
	return all_placed;
}

bool guest_memory_ready(void)
{
	return ready;
}

GuestMemoryUse guest_memory_use(void)
{
	MM_QUERY_STATISTICS_RESULT statistics = { .size = sizeof statistics };
	const bool known = NT_SUCCESS(MmQueryStatistics(&statistics));
	return (GuestMemoryUse){ .used_kb = pages_used * 4,
		.most_kb = most_pages_used * 4,
		.free_mb = known ? statistics.title.available_pages / (1024 * 1024 / KERNEL_PAGE_BYTES) : 0 };
}

void guest_memory_log_free(const char *when)
{
	MM_QUERY_STATISTICS_RESULT statistics = { .size = sizeof statistics };
	const NTSTATUS status = MmQueryStatistics(&statistics);
	if (!NT_SUCCESS(status)) {
		xsdk_log_write("memory: MmQueryStatistics failed: 0x%08X", (unsigned)status);
		return;
	}
	xsdk_log_write("memory: %u MB free %s", (unsigned)(statistics.title.available_pages / (1024 * 1024 / KERNEL_PAGE_BYTES)),
		when);
}
