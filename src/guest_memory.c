#include "guest_memory.h"
#include "host_room.h"

#include <stddef.h>
#include <string.h>

#include "x360_memory_map.h"
#include "x360_prefetch.h"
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
	{ "MEM2 and the heaps below it", X360_LOW_HEAPS_BASE, X360_HEAPS_BYTES, MEM_RESERVE },
	{ "runtime", X360_RUNTIME_BASE, X360_RUNTIME_BYTES, MEM_RESERVE },
	{ "data imports", X360_DATA_IMPORTS_BASE, X360_DATA_IMPORTS_BYTES, MEM_RESERVE | MEM_COMMIT },
	{ "MEM1", X360_MEM1_BASE, X360_MEM1_BYTES, MEM_RESERVE },
	{ "foreground bucket", X360_FG_BUCKET_BASE, X360_FG_BUCKET_BYTES, MEM_RESERVE },
};

static bool ready;

// The pages of MEM2 and of the heaps below it.
// PAGE_TAKEN: in use, but its memory was taken as nothing will read it again.
enum { PAGE_HAS_MEMORY = 1, PAGE_USED = 2, PAGE_TAKEN = 4, PAGE_COUNT = X360_HEAPS_BYTES / KERNEL_PAGE_BYTES };
// What a heap's own code writes at the ends of a block it will use: the heap's object and its first free block.
enum { HEAP_END_BYTES = 0x100 };
// The game zeroes or never touches much of what it asks for: 25 MB in a course, in blocks of these sizes. Where a touch
// of a page without memory faults and gets it some, a block this large gets its memory so, this many pages at a time.
enum { DEMAND_LEAST_BYTES = 64 << 10, DEMAND_PAGES = 16 };
static bool on_demand;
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
	runtime_parts[X360_RUNTIME_BYTES / PART_BYTES], bucket_parts[X360_FG_BUCKET_BYTES / PART_BYTES],
	sound_parts[X360_SOUND_BYTES / PART_BYTES];
// Whether the kernel gave the sounds' range.
static bool sound_range;
static uint32_t parts_with_memory;

static bool in_sounds(uint32_t address)
{
	return sound_range && address >= X360_SOUND_BASE && address < X360_SOUND_BASE + X360_SOUND_BYTES;
}

uint32_t guest_memory_page(uint32_t address)
{
	return in_sounds(address) ? PART_BYTES : KERNEL_PAGE_BYTES;
}

static uint32_t page_of(uint32_t address)
{
	if (address < X360_LOW_HEAPS_BASE)
		return 0;
	const uint32_t page = (address - X360_LOW_HEAPS_BASE) / KERNEL_PAGE_BYTES;
	return page < PAGE_COUNT ? page : PAGE_COUNT;
}

static bool change_pages(uint32_t first, uint32_t count, bool commit)
{
	void *base = (void *)(X360_LOW_HEAPS_BASE + first * KERNEL_PAGE_BYTES);
	uint32_t bytes = count * KERNEL_PAGE_BYTES;
	if (!commit && on_demand)
		x360_flush_cache(base, bytes);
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

uint32_t guest_memory_free_mb(void) { return free_kb() >> 10; }

static uint32_t this_thread(void)
{
#ifdef X360_HOST_TEST
	return 1;
#else
	enum { PCR_THREAD = 0x100 };
	uint32_t thread;
	__asm__("lwz %0, %1(13)" : "=r"(thread) : "i"(PCR_THREAD));
	return thread;
#endif
}

static uint32_t now_ms(void)
{
	enum { SYSTEM_TIME_PER_MS = 10000 };
	uint64_t time;
	KeQuerySystemTime(&time);
	return (uint32_t)(time / SYSTEM_TIME_PER_MS);
}

// What the renderer keeps to draw faster it can let go of, at the end of a frame of its own.
enum { LOW_KB = 12 << 10, ROOM_KB = 4 << 10, WAIT_MS = 10, WAITS_MOST = 30, REST_MS = 2000, IDLE_LEAST = 256,
	// Without this much more than is asked for the game ends, so that is waited for far longer than for room to spare.
	MUST_KB = 512, MUST_WAITS = 500,
	// Idle pages go back well before memory is short, but not over and over: a course's end leaves 25 to 80 MB of them.
	// The picture stops after this many waits for what must be had, till the game took less than HOLD_PAGES for this long: a
	// course that has begun asks for a few now and then.
	HOLD_WAITS = 10, HOLD_MS = 1000, HOLD_PAGES = 256,
	EARLY_KB = 64 << 10, EARLY_LEAST = 1024, EARLY_MS = 1000 };
static volatile uint32_t room_asked, picture_held, last_given, given_since;
// The renderer's thread, which can't wait for itself.
static volatile uint32_t trimming_thread;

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
	trimming_thread = this_thread();
#ifdef X360_TEST_SHORT
	return true;
#else
	static uint32_t early;
	const uint32_t free = free_kb();
	if (free < LOW_KB) {
		reclaim_idle(IDLE_LEAST);
	} else if (free < EARLY_KB && pages_idle >= EARLY_LEAST && now_ms() - early >= EARLY_MS) {
		reclaim_idle(EARLY_LEAST);
		early = now_ms();
	}
	return room_asked || free_kb() < LOW_KB;
#endif
}

bool guest_memory_make_room(void)
{
	const uint32_t before = pages_with_memory;
	reclaim_idle(1);
	return pages_with_memory < before;
}

bool guest_memory_picture_held(void)
{
	if (picture_held && now_ms() - last_given >= HOLD_MS) {
		picture_held = 0;
		xsdk_log_write("memory: the picture goes on, %u KB free", (unsigned)free_kb());
	}
	return picture_held;
}

void guest_memory_new_scene(void)
{
	if (!picture_held)
		return;
	reclaim_idle(1);
	picture_held = 0;
	xsdk_log_write("memory: the picture goes on with a new scene, %u KB free", (unsigned)free_kb());
}

void guest_memory_trimmed(void) { room_asked = 0; }
bool guest_memory_asked(void) { return room_asked; }

static void (*volatile give_back_now)(void);
void guest_memory_on_short(void (*give_back)(void)) { give_back_now = give_back; }

// Has the renderer make room before these pages are given memory. Not under page_lock, which it takes.
static void ask_room(uint32_t first, uint32_t end)
{
	// Asking didn't help a moment ago: when that was.
	static volatile uint32_t rested_from, resting, hopeless;
	uint32_t wanted = 0;
	for (uint32_t page = first; page < end && page < PAGE_COUNT; page++)
		wanted += !(pages[page] & PAGE_HAS_MEMORY);
	const uint32_t wanted_kb = wanted * (KERNEL_PAGE_BYTES >> 10), needed_kb = wanted_kb + ROOM_KB, must_kb = wanted_kb + MUST_KB;
	if (!wanted || free_kb() >= needed_kb)
		return;
	reclaim_idle(1);
	if (free_kb() >= needed_kb || trimming_thread == this_thread())
		return;
	if (give_back_now)
		give_back_now();
	uint32_t free = free_kb();
	if (free >= needed_kb || (resting && now_ms() - rested_from < REST_MS && (free >= must_kb || hopeless)))
		return;
	uint32_t waits = 0;
	for (; free < needed_kb && waits < (free < must_kb ? MUST_WAITS : WAITS_MOST); waits++) {
		if (picture_held)
			last_given = now_ms();
		if (waits >= HOLD_WAITS && free < must_kb && !picture_held) {
			last_given = now_ms();
			given_since = 0;
			picture_held = 1;
			xsdk_log_write("memory: the picture is held, %u KB free", (unsigned)free);
		}
		room_asked = 1;
		xsdk_thread_sleep(WAIT_MS);
		reclaim_idle(1);
		free = free_kb();
	}
	rested_from = now_ms();
	resting = free < needed_kb;
	hopeless = free < must_kb;
	static uint32_t logged;
	if (logged++ < 40)
		xsdk_log_write("memory: waited %u ms for room for %u KB: %u KB free", (unsigned)waits * WAIT_MS, (unsigned)wanted_kb, (unsigned)free);
}

bool guest_memory_make_host_room(void)
{
	// Each call is an allocation that failed: those of one that keeps failing follow each other. give_back_now isn't for here, as
	// this thread may be allocating under the lock that takes.
	enum { TRIES_MOST = 50, RENDERER_TRIES_MOST = 5, AGAIN_MS = 500 };
	static volatile uint32_t last, tries;
	if (guest_memory_make_room())
		return true;
	const uint32_t now = now_ms();
	if (now - last >= AGAIN_MS)
		tries = 0;
	last = now;
	if (++tries > (trimming_thread == this_thread() ? RENDERER_TRIES_MOST : TRIES_MOST)) {
		tries = 0;
		return false;
	}
	room_asked = 1;
	xsdk_thread_sleep(WAIT_MS);
	return true;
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
					(unsigned)(X360_LOW_HEAPS_BASE + first * KERNEL_PAGE_BYTES), (unsigned)pages_with_memory * 4);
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
	if (picture_held && (given_since += count) >= HOLD_PAGES) {
		given_since = 0;
		last_given = now_ms();
	}
	return true;
}

void guest_heap_commit(uint32_t address, uint32_t bytes)
{
	if (!bytes)
		return;
	if (address < X360_LOW_HEAPS_BASE || in_sounds(address)) {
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

// A heap's name: the first word of its object that points to letters.
static const char *heap_name(uint32_t heap)
{
	enum { WORDS = 0x24, LEAST = 4, STATIC_DATA = X360_MEM2_BASE + X360_MEM2_STATIC_BYTES };
	for (uint32_t i = 0; i < WORDS; i++) {
		const uint32_t text = ((const uint32_t *)heap)[i];
		if (text < X360_MEM2_BASE || text >= STATIC_DATA)
			continue;
		const char *const letters = (const char *)text;
		uint32_t count = 0;
		while (count < LEAST && letters[count] > ' ' && letters[count] < 0x7F)
			count++;
		if (count == LEAST)
			return letters;
	}
	return "?";
}

void guest_heap_failed(uint32_t heap, uint32_t bytes)
{
	enum { START = 0x18 / 4, SIZE = 0x1C / 4, LOGGED_MOST = 60 };
	static uint32_t logged;
	if (logged++ >= LOGGED_MOST)
		return;
	const uint32_t *const words = (const uint32_t *)heap;
	xsdk_log_write("heap: \"%.40s\" at 0x%08X (0x%08X, %u KB) has no %u bytes", heap_name(heap), (unsigned)heap,
		(unsigned)words[START], (unsigned)words[SIZE] >> 10, (unsigned)bytes);
}

// The heaps outside MEM2: below it one after the other, and the sounds'.
enum { LOW_HEAPS_MOST = 4 };
static struct {
	uint32_t base, end;
} low_heaps[LOW_HEAPS_MOST];
static uint32_t low_heap_count, low_heaps_made;
// Where the next one below goes. Without the sounds there, their addresses are the kernel's, for the host's mappings.
static uint32_t low_end = X360_LOW_HEAPS_BASE;
static const void *volatile low_thread;

uint32_t guest_sound_heap(uint32_t bytes)
{
	return sound_range ? bytes : bytes - (X360_SOUND_BYTES - X360_SOUND_LOW_BYTES);
}

void guest_heap_low_next(const void *thread)
{
	low_thread = thread;
}

uint32_t guest_heap_low(const void *thread, uint32_t bytes)
{
	if (low_thread != thread)
		return 0;
	low_thread = NULL;
	const bool sounds = sound_range && bytes > X360_LOW_HEAPS_BYTES;
	const uint32_t base = sounds ? X360_SOUND_BASE : low_end, limit = sounds ? X360_SOUND_BASE + X360_SOUND_BYTES : X360_MEM2_BASE;
	const uint32_t end = (base + bytes + KERNEL_PAGE_BYTES - 1) & ~(KERNEL_PAGE_BYTES - 1u);
	const bool fits = low_heap_count < LOW_HEAPS_MOST && bytes <= limit - base && end <= limit;
	xsdk_log_write("heap: %u KB %s outside MEM2, at 0x%08X", (unsigned)bytes >> 10, fits ? "goes" : "doesn't fit",
		(unsigned)base);
	if (!fits)
		return 0;
	low_heaps[low_heap_count].base = base;
	low_heaps[low_heap_count].end = end;
	if (!sounds)
		low_end = end;
	low_heap_count++;
	return base;
}

void guest_heap_low_made(void)
{
	low_thread = NULL;
	low_heaps_made = low_heap_count;
}

uint32_t guest_heap_low_of(uint32_t address, uint32_t otherwise)
{
	for (uint32_t i = 0; i < low_heaps_made; i++)
		if (address >= low_heaps[i].base && address < low_heaps[i].end)
			return low_heaps[i].base;
	return otherwise;
}

// Whether a block is most of a heap outside MEM2: the archive player's, whose pages get memory as sounds are read.
static bool low_heap_filled(uint32_t address, uint32_t bytes)
{
	const uint32_t heap = guest_heap_low_of(address, 0);
	for (uint32_t i = 0; heap && i < low_heaps_made; i++)
		if (low_heaps[i].base == heap)
			return bytes > (low_heaps[i].end - heap) / 2;
	return false;
}

// Takes the memory of the parts of the sounds' range that are whole in these bytes.
static void take_sound_parts(uint32_t address, uint32_t bytes)
{
	uint32_t part = (address - X360_SOUND_BASE + PART_BYTES - 1) / PART_BYTES;
	const uint32_t end = (address + bytes - X360_SOUND_BASE) / PART_BYTES;
	RtlEnterCriticalSection(&page_lock);
	for (; part < end && part < X360_SOUND_BYTES / PART_BYTES; part++) {
		if (!sound_parts[part])
			continue;
		void *base = (void *)(X360_SOUND_BASE + part * PART_BYTES);
		uint32_t size = PART_BYTES;
		if (on_demand)
			x360_flush_cache(base, size);
		if (NT_SUCCESS(NtFreeVirtualMemory(&base, &size, MEM_DECOMMIT, 0))) {
			sound_parts[part] = false;
			parts_with_memory--;
		}
	}
	RtlLeaveCriticalSection(&page_lock);
}

void guest_heap_release(uint32_t address, uint32_t bytes)
{
	if (in_sounds(address)) {
		take_sound_parts(address, bytes);
		return;
	}
	const uint32_t first = page_of(address + KERNEL_PAGE_BYTES - 1), end = page_of(address + bytes);
	if (bytes < KERNEL_PAGE_BYTES || bytes > X360_HEAPS_BYTES || first >= end)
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
	if (in_sounds(address)) {
		take_sound_parts(address, bytes);
		return;
	}
	const uint32_t first = page_of(address + KERNEL_PAGE_BYTES - 1), end = page_of(address + bytes);
	if (address < X360_LOW_HEAPS_BASE || bytes < KERNEL_PAGE_BYTES || first >= end)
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
	if (address < X360_LOW_HEAPS_BASE || bytes < KERNEL_PAGE_BYTES || first >= end)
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

void guest_memory_on_demand(void) { on_demand = true; }
bool guest_memory_is_on_demand(void) { return on_demand; }

// These pages are in use from now on, and get memory once touched.
static void use_pages(uint32_t first, uint32_t end)
{
	RtlEnterCriticalSection(&page_lock);
	for (uint32_t page = first; page < end && page < PAGE_COUNT; page++) {
		if (pages[page] & PAGE_USED)
			continue;
		if (pages[page] & PAGE_HAS_MEMORY)
			pages_idle--;
		if (pages[page] & PAGE_TAKEN) {
			pages_taken--;
			taken_returned++;
		}
		pages[page] = (pages[page] & PAGE_HAS_MEMORY) | PAGE_USED;
		pages_used++;
	}
	if (pages_used > most_pages_used)
		most_pages_used = pages_used;
	RtlLeaveCriticalSection(&page_lock);
}

// For a touch of a page in use without memory: gives it to those around it that are like it, too.
static bool give_demanded(uint32_t page)
{
	const uint32_t least = page - page % DEMAND_PAGES;
	uint32_t first = page, end = page + 1;
	RtlEnterCriticalSection(&page_lock);
	const bool demanded = pages[page] == PAGE_USED;
	while (demanded && first > least && pages[first - 1] == PAGE_USED)
		first--;
	while (demanded && end < least + DEMAND_PAGES && end < PAGE_COUNT && pages[end] == PAGE_USED)
		end++;
	RtlLeaveCriticalSection(&page_lock);
	if (end - first > 1)
		guest_heap_commit(X360_LOW_HEAPS_BASE + first * KERNEL_PAGE_BYTES, (end - first) * KERNEL_PAGE_BYTES);
	return pages[page] & PAGE_HAS_MEMORY;
}

void guest_heap_block(const void *thread, uint32_t address, uint32_t header, uint32_t bytes)
{
	// The heap also writes the header of what is left, right after the block.
	const uint32_t next = 0x20;
	if (on_demand && bytes >= DEMAND_LEAST_BYTES && address >= X360_LOW_HEAPS_BASE && !in_sounds(address) &&
		sparse_thread != thread && !low_heap_filled(address, bytes))
		use_pages(page_of(address), page_of(address + header + bytes + next - 1) + 1);
	else if ((sparse_thread != thread && !low_heap_filled(address, bytes)) || bytes <= HEAP_END_BYTES * 2) {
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
	if (in_sounds(address) && bytes) {
		for (uint32_t part = (address - X360_SOUND_BASE) / PART_BYTES; part <= (address + bytes - 1 - X360_SOUND_BASE) / PART_BYTES; part++)
			if (part >= X360_SOUND_BYTES / PART_BYTES || !sound_parts[part])
				return false;
		return true;
	}
	if (address < X360_LOW_HEAPS_BASE || address >= X360_LOW_HEAPS_BASE + X360_HEAPS_BYTES || !bytes)
		return true;
	const uint32_t end = page_of(address + bytes - 1);
	for (uint32_t page = page_of(address); page <= end; page++)
		if (page >= PAGE_COUNT || !(pages[page] & PAGE_HAS_MEMORY))
			return false;
	return true;
}

bool guest_memory_give(uint32_t address, uint32_t bytes)
{
	if (guest_memory_has(address, bytes))
		return true;
	if (!on_demand || address < X360_LOW_HEAPS_BASE || address >= X360_LOW_HEAPS_BASE + X360_HEAPS_BYTES || !bytes)
		return false;
	const uint32_t end = page_of(address + bytes - 1);
	for (uint32_t page = page_of(address); page <= end; page++)
		if (page >= PAGE_COUNT || !(pages[page] & PAGE_USED))
			return false;
	guest_heap_commit(address, bytes);
	return guest_memory_has(address, bytes);
}

static bool touch_part(bool *parts, uint32_t region, uint32_t region_bytes, uint32_t address)
{
	const uint32_t part = (address - region) / PART_BYTES;
	RtlEnterCriticalSection(&page_lock);
	if (!parts[part]) {
		void *base = (void *)(region + part * PART_BYTES);
		const uint32_t left = region_bytes - part * PART_BYTES;
		uint32_t bytes = left < PART_BYTES ? left : PART_BYTES;
		parts[part] = NT_SUCCESS(NtAllocateVirtualMemory(&base, &bytes,
			region == X360_SOUND_BASE ? MEM_COMMIT | MEM_LARGE_PAGES : MEM_COMMIT, PAGE_READWRITE, 0));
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
	if (in_sounds(address))
		return touch_part(sound_parts, X360_SOUND_BASE, X360_SOUND_BYTES, address);
	if (address < X360_LOW_HEAPS_BASE || address >= X360_LOW_HEAPS_BASE + X360_HEAPS_BYTES)
		return false;
	if (on_demand && give_demanded(page_of(address)))
		return true;
	guest_heap_commit(address, 1);
	return pages[page_of(address)] & PAGE_HAS_MEMORY;
}

void guest_memory_log_use(void)
{
	guest_memory_log_free("now");
	xsdk_log_write("memory: MEM2 has %u KB in use, %u KB at most, %u KB with memory, %u KB taken", (unsigned)pages_used * 4,
		(unsigned)most_pages_used * 4, (unsigned)pages_with_memory * 4, (unsigned)pages_taken * 4);
	xsdk_log_write("memory: MEM1, code, runtime, foreground bucket and sounds have %u KB with memory", (unsigned)(parts_with_memory * (PART_BYTES >> 10)));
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

// Reserves the sounds' range and tries a part of it: the game goes on without it.
static void place_sounds(void)
{
	static const Region region = { "sounds", X360_SOUND_BASE, X360_SOUND_BYTES, MEM_RESERVE | MEM_LARGE_PAGES };
	const uint32_t last = X360_SOUND_BASE + X360_SOUND_BYTES - PART_BYTES;
	sound_range = allocate(&region);
	if (sound_range && !guest_memory_touch(last)) {
		xsdk_log_write("FAIL: the sounds' range takes no memory");
		sound_range = false;
	}
	if (sound_range) {
		guest_memory_take(last, PART_BYTES);
		low_end += X360_SOUND_LOW_BYTES;
	} else
		xsdk_log_write("sound: only %u MB of addresses, so some music isn't heard", (unsigned)X360_SOUND_LOW_BYTES >> 20);
}

bool guest_memory_init(void)
{
	bool all_placed = true;
	RtlInitializeCriticalSection(&page_lock);
	place_sounds();
	for (size_t i = 0; i < sizeof regions / sizeof regions[0]; i++) {
		Region region = regions[i];
		if (region.base == X360_LOW_HEAPS_BASE) {
			region.bytes -= low_end - region.base;
			region.base = low_end;
		}
		all_placed &= allocate(&region);
	}
	if (all_placed) {
		guest_heap_commit(X360_MEM2_BASE, X360_STATIC_IDLE_BEGIN - X360_MEM2_BASE);
		guest_heap_commit(X360_STATIC_IDLE_END, X360_MEM2_BASE + X360_MEM2_STATIC_BYTES - X360_STATIC_IDLE_END);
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
