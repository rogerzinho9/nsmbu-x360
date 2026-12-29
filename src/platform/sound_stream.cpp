#include "sound_stream.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

#include "guest_memory.h"
#include "sound_stream_host.h"
#include "x360_prefetch.h"

namespace {

constexpr uint32_t kBlock = 16 * 1024, kBlocks = 192;
// What the game reads of a wave's file: its header, its information, at most 256 bytes, and the start of its data.
constexpr uint32_t kStart = 320;
// Pages with waves' starts that have memory at once. The game is done with one as soon as it has read it.
constexpr uint32_t kStartPages = 128, kStartPagesOf64K = 48;
constexpr uint32_t kNothing = ~0u;

struct Range {
	// The waves' whole pages, and the file's position minus the address there.
	uint32_t begin, end, to_file, page;
	std::vector<uint32_t> waves;
	std::vector<uint8_t> starts;
};

enum State : uint8_t { EMPTY, WANTED, READING, READY };
struct Slot {
	uint32_t block = kNothing, used = 0;
	State state = EMPTY;
};

std::mutex g_mutex;
std::condition_variable g_wanted;
std::string g_path;
// The archive's files the game has open.
std::vector<std::FILE *> g_files;
std::vector<Range> g_ranges;
std::array<uint32_t, kStartPages> g_start_pages;
uint32_t g_start_next;

uint8_t *g_cache;
std::array<Slot, kBlocks> g_slots;
std::vector<uint8_t> g_slot_of;
std::vector<uint32_t> g_queue;
uint32_t g_frame;
std::atomic<uint32_t> g_epoch{ 1 };
std::atomic<uint32_t> g_read{ 0 }, g_late{ 0 }, g_failed{ 0 };
constexpr uint8_t kNoSlot = 0xFF;
static_assert(kBlocks < kNoSlot);

uint8_t *at(uint32_t address) { return (uint8_t *)(uintptr_t)address; }
uint32_t big32(const uint8_t *from) { return (uint32_t)from[0] << 24 | from[1] << 16 | from[2] << 8 | from[3]; }
uint32_t big16(const uint8_t *from) { return (uint32_t)from[0] << 8 | from[1]; }

Range *range_of(uint32_t address)
{
	for (Range &range : g_ranges)
		if (address >= range.begin && address < range.end)
			return &range;
	return nullptr;
}

// Gives these bytes memory. What the game wrote on their first and last page stays: on the emulator that can be there
// before the memory is, which then clears it.
void commit(uint32_t address, uint32_t bytes)
{
	if (!bytes)
		return;
	const uint32_t page = guest_memory_page(address);
	const uint32_t first = address & ~(page - 1), last = (address + bytes - 1) & ~(page - 1);
	std::vector<uint8_t> kept_first, kept_last;
	if (!guest_memory_has(first, page))
		kept_first.assign(at(first), at(first) + page);
	if (last != first && !guest_memory_has(last, page))
		kept_last.assign(at(last), at(last) + page);
	guest_heap_commit(address, bytes);
	memcpy(at(first), kept_first.data(), kept_first.size());
	memcpy(at(last), kept_last.data(), kept_last.size());
}

// The reader's thread, the only one that uses its file.
void read_blocks()
{
	sound_stream_host_thread();
	std::FILE *file = nullptr;
	constexpr uint32_t kSlowMs = 300, kSlowLoggedMost = 40;
	uint32_t slow = 0;
	std::unique_lock<std::mutex> lock(g_mutex);
	for (;;) {
		g_wanted.wait(lock, [] { return !g_queue.empty(); });
		const uint32_t index = g_queue.front();
		g_queue.erase(g_queue.begin());
		Slot &slot = g_slots[index];
		if (slot.state != WANTED)
			continue;
		slot.state = READING;
		const uint32_t block = slot.block;
		const std::string path = g_path;
		lock.unlock();
		if (!file && (file = fopen(path.c_str(), "rb")))
			setvbuf(file, nullptr, _IONBF, 0);
		uint8_t *const to = g_cache + index * kBlock;
		const auto began = std::chrono::steady_clock::now();
		const size_t got = file && fseek(file, (long)(block * kBlock), SEEK_SET) == 0 ? fread(to, 1, kBlock, file) : 0;
		// Lines the CPU has from before aren't what the disk wrote.
		x360_flush_cache(to, kBlock);
		// The archive's last block is short. A failed read plays as silence.
		memset(to + got, 0, kBlock - got);
		if (!got)
			g_failed++;
		g_read++;
		const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - began).count();
		if (ms >= kSlowMs && slow++ < kSlowLoggedMost)
			sound_stream_host_log("[x360] slow disk: a block of sounds took %u ms", (unsigned)ms);
		lock.lock();
		slot.state = READY;
	}
}

// The slot with a block of the file, asking for it if there is none; kNoSlot if all are in use.
uint8_t want(uint32_t block)
{
	if (block >= g_slot_of.size())
		g_slot_of.resize(block + 1, kNoSlot);
	uint8_t &index = g_slot_of[block];
	if (index == kNoSlot) {
		uint32_t oldest = kNothing;
		for (uint32_t i = 0; i < kBlocks; i++) {
			const Slot &slot = g_slots[i];
			if (slot.state == EMPTY) {
				oldest = i;
				break;
			}
			if (slot.state == READY && g_frame - slot.used > 1 &&
				(oldest == kNothing || g_frame - slot.used > g_frame - g_slots[oldest].used))
				oldest = i;
		}
		if (oldest == kNothing)
			return kNoSlot;
		Slot &slot = g_slots[oldest];
		if (slot.state == READY) {
			g_slot_of[slot.block] = kNoSlot;
			g_epoch++;
		}
		slot = { block, g_frame, WANTED };
		index = (uint8_t)oldest;
		g_queue.push_back(oldest);
		g_wanted.notify_one();
	}
	g_slots[index].used = g_frame;
	return index;
}

// The files of a group that are archives of waves: where each is in the group. Then the waves in one.
struct Piece {
	uint32_t offset, bytes;
};

bool read_at(std::FILE *file, uint32_t position, void *to, size_t bytes)
{
	return fseek(file, (long)position, SEEK_SET) == 0 && fread(to, 1, bytes, file) == bytes;
}

// The blocks a sound file starts with a list of: where the one of this kind is.
Piece block_of(const uint8_t *header, uint32_t kind)
{
	for (uint32_t i = 0; i < big16(header + 0x10) && i < 3; i++)
		if (big16(header + 0x14 + 12 * i) == kind)
			return { big32(header + 0x18 + 12 * i), big32(header + 0x1C + 12 * i) };
	return { 0, 0 };
}

constexpr uint32_t kHeader = 0x40, kMostInfo = 256 * 1024;

std::vector<Piece> wave_archives(std::FILE *file, uint32_t group)
{
	uint8_t header[kHeader];
	std::vector<Piece> found;
	if (!read_at(file, group, header, kHeader) || memcmp(header, "FGRP", 4))
		return found;
	const Piece info = block_of(header, 0x7800), files = block_of(header, 0x7801);
	if (!info.bytes || info.bytes > kMostInfo || !files.bytes)
		return found;
	std::vector<uint8_t> list(info.bytes);
	if (!read_at(file, group + info.offset, list.data(), info.bytes))
		return found;
	const uint8_t *const entries = list.data() + 8;
	const uint32_t room = info.bytes - 8;
	for (uint32_t i = 0; i < big32(entries) && 12 + 8 * i <= room; i++) {
		const uint32_t entry = big32(entries + 8 + 8 * i);
		if (entry + 16 > room || big32(entries + entry + 8) == kNothing)
			continue;
		const Piece piece = { files.offset + 8 + big32(entries + entry + 8), big32(entries + entry + 12) };
		uint8_t magic[4];
		if (read_at(file, group + piece.offset, magic, 4) && !memcmp(magic, "FWAR", 4))
			found.push_back(piece);
	}
	return found;
}

// The range for an archive of waves whose file is at this position and address, reading how each starts.
bool make_range(std::FILE *file, uint32_t position, uint32_t address, uint32_t bytes, Range *range)
{
	uint8_t header[kHeader];
	if (!read_at(file, position, header, kHeader))
		return false;
	const Piece info = block_of(header, 0x6800), files = block_of(header, 0x6801);
	if (info.bytes < 12 || info.bytes > kMostInfo || !files.bytes)
		return false;
	std::vector<uint8_t> list(info.bytes);
	if (!read_at(file, position + info.offset, list.data(), info.bytes))
		return false;
	const uint32_t count = std::min(big32(list.data() + 8), (info.bytes - 12) / 12);
	uint32_t end = 0;
	for (uint32_t i = 0; i < count; i++) {
		const uint32_t offset = files.offset + 8 + big32(list.data() + 16 + 12 * i), size = big32(list.data() + 20 + 12 * i);
		if (offset > bytes || size > bytes - offset)
			return false;
		range->waves.push_back(address + offset);
		end = std::max(end, address + offset + size);
	}
	if (!count)
		return false;
	std::sort(range->waves.begin(), range->waves.end());
	range->page = guest_memory_page(address);
	range->begin = (range->waves.front() + range->page - 1) & ~(range->page - 1);
	range->end = end & ~(range->page - 1);
	range->to_file = position - address;
	if (range->begin >= range->end)
		return false;

	range->starts.assign(count * kStart, 0);
	// Going through it all is faster than going to each wave when they are small.
	constexpr uint32_t kChunk = 128 * 1024;
	if (bytes / count >= kChunk) {
		for (uint32_t i = 0; i < count; i++)
			if (!read_at(file, range->waves[i] + range->to_file, &range->starts[i * kStart], kStart))
				return false;
		return true;
	}
	std::vector<uint8_t> chunk(kChunk);
	uint32_t from = range->waves.front(), next = 0;
	if (fseek(file, (long)(from + range->to_file), SEEK_SET) != 0)
		return false;
	while (from < end) {
		const uint32_t got = std::min(kChunk, end - from);
		if (fread(chunk.data(), 1, got, file) != got)
			return false;
		for (uint32_t i = next; i < count && range->waves[i] < from + got; i++) {
			const uint32_t start = std::max(range->waves[i], from), stop = std::min(range->waves[i] + kStart, from + got);
			if (start < stop)
				memcpy(&range->starts[i * kStart + start - range->waves[i]], &chunk[start - from], stop - start);
			if (range->waves[i] + kStart <= from + got)
				next = i + 1;
		}
		from += got;
	}
	return true;
}

// Reads this part of the file to its place, as the game asked.
bool read_whole(std::FILE *file, uint32_t position, uint32_t to, uint32_t bytes)
{
	commit(to, bytes);
	return !bytes || read_at(file, position, at(to), bytes);
}

void forget(uint32_t begin, uint32_t end)
{
	std::erase_if(g_ranges, [=](const Range &range) { return range.begin < end && begin < range.end; });
	for (uint32_t &page : g_start_pages)
		if (page && page < end && begin < page + guest_memory_page(page))
			page = 0;
	g_epoch++;
}

}

void sound_stream_opened(const std::string &path, std::FILE *file)
{
	const std::string kind = ".bfsar";
	const std::lock_guard<std::mutex> lock(g_mutex);
	// A file closed since can have had the same name here.
	std::erase(g_files, file);
	if (!file || path.size() < kind.size() || path.compare(path.size() - kind.size(), kind.size(), kind))
		return;
	g_files.push_back(file);
	g_path = path;
	if (!g_cache) {
		g_cache = (uint8_t *)sound_stream_host_memory(kBlock * kBlocks);
		if (g_cache)
			std::thread(read_blocks).detach();
	}
}

bool sound_stream_read(std::FILE *file, uint32_t to, size_t bytes, size_t *read)
{
	const uint32_t size = (uint32_t)bytes;
	{
		const std::lock_guard<std::mutex> lock(g_mutex);
		if (std::find(g_files.begin(), g_files.end(), file) == g_files.end())
			return false;
		forget(to, to + size);
	}
	const uint32_t position = (uint32_t)ftell(file);
	constexpr uint32_t kLeastGroup = 256 * 1024;
	std::vector<Range> made;
	if (size >= kLeastGroup && g_cache)
		for (const Piece &piece : wave_archives(file, position)) {
			Range range;
			if (piece.offset < size && piece.bytes <= size - piece.offset &&
				make_range(file, position + piece.offset, to + piece.offset, piece.bytes, &range))
				made.push_back(std::move(range));
		}
	if (made.empty()) {
		commit(to, size);
		(void)fseek(file, (long)position, SEEK_SET);
		*read = fread(at(to), 1, bytes, file);
		return true;
	}
	std::sort(made.begin(), made.end(), [](const Range &a, const Range &b) { return a.begin < b.begin; });
	uint32_t from = to;
	bool good = true;
	for (const Range &range : made) {
		good = good && read_whole(file, position + (from - to), from, range.begin - from);
		// What was there before keeps no memory.
		guest_memory_take(range.begin, range.end - range.begin);
		from = range.end;
	}
	good = good && read_whole(file, position + (from - to), from, to + size - from);
	(void)fseek(file, (long)(position + size), SEEK_SET);
	uint32_t streamed = 0, waves = 0;
	{
		const std::lock_guard<std::mutex> lock(g_mutex);
		for (Range &range : made) {
			streamed += range.end - range.begin;
			waves += (uint32_t)range.waves.size();
			g_ranges.push_back(std::move(range));
		}
		g_epoch++;
	}
	sound_stream_host_log("sound: a group of %u KB at 0x%08X, %u KB of it, %u waves, left in the file%s", size >> 10, to,
		streamed >> 10, waves, good ? "" : "; FAIL: not all of the rest was read");
	*read = good ? bytes : 0;
	return true;
}

void sound_stream_wave(uint32_t wave)
{
	const std::lock_guard<std::mutex> lock(g_mutex);
	const Range *const range = range_of(wave) ? range_of(wave) : range_of(wave + kStart - 1);
	if (!range)
		return;
	const uint32_t bytes = range->page;
	for (uint32_t page = wave & ~(bytes - 1); page < wave + kStart; page += bytes) {
		if (page < range->begin || page >= range->end ||
			std::find(g_start_pages.begin(), g_start_pages.end(), page) != g_start_pages.end())
			continue;
		uint32_t &place = g_start_pages[g_start_next++ % (bytes == 4096 ? kStartPages : kStartPagesOf64K)];
		if (place)
			guest_memory_take(place, guest_memory_page(place));
		place = page;
		guest_heap_commit(page, bytes);
		// Out of memory: an older one gives up its own.
		for (uint32_t i = 0; i < kStartPages && !guest_memory_has(page, bytes); i++) {
			uint32_t &other = g_start_pages[(g_start_next + i) % kStartPages];
			if (!other || other == page)
				continue;
			guest_memory_take(other, guest_memory_page(other));
			other = 0;
			guest_heap_commit(page, bytes);
		}
		if (!guest_memory_has(page, bytes)) {
			place = 0;
			g_failed++;
			continue;
		}
		size_t i = std::upper_bound(range->waves.begin(), range->waves.end(), page) - range->waves.begin();
		for (i -= i ? 1 : 0; i < range->waves.size() && range->waves[i] < page + bytes; i++) {
			const uint32_t start = range->waves[i], from = std::max(start, page), to = std::min(start + kStart, page + bytes);
			if (from < to)
				memcpy(at(from), &range->starts[i * kStart + from - start], to - from);
		}
	}
}

void sound_stream_frame()
{
	const std::lock_guard<std::mutex> lock(g_mutex);
	g_frame++;
}

bool sound_stream_ready(uint32_t address, uint32_t bytes)
{
	const std::lock_guard<std::mutex> lock(g_mutex);
	const Range *const range = range_of(address) ? range_of(address) : range_of(address + bytes - 1);
	if (!range || !bytes)
		return true;
	const uint32_t first = std::max(address, range->begin) + range->to_file;
	const uint32_t last = std::min(address + bytes, range->end) - 1 + range->to_file;
	bool ready = true;
	for (uint32_t block = first / kBlock; block <= last / kBlock; block++) {
		const uint8_t index = want(block);
		ready = ready && index != kNoSlot && g_slots[index].state == READY;
	}
	if (!ready)
		g_late++;
	return ready;
}

void sound_stream_prefetch(uint32_t address)
{
	const std::lock_guard<std::mutex> lock(g_mutex);
	if (const Range *const range = range_of(address))
		(void)want((address + range->to_file) / kBlock);
}

void sound_stream_window(uint32_t address, SoundWindow *window)
{
	static const uint8_t silence[kBlock] = {};
	const std::lock_guard<std::mutex> lock(g_mutex);
	const Range *const range = range_of(address);
	window->epoch = g_epoch;
	if (!range) {
		window->begin = address & ~4095u;
		window->count = 4096;
		window->bytes = at(window->begin);
		return;
	}
	const uint32_t position = address + range->to_file, block = position / kBlock;
	const uint32_t start = block * kBlock - range->to_file;
	// The block may hold the ends of the range, where the memory has the bytes as well.
	const uint8_t index = want(block);
	window->begin = std::max(start, range->begin);
	window->count = std::min(start + kBlock, range->end) - window->begin;
	if (index == kNoSlot || g_slots[index].state != READY) {
		// Not asked about before: silence, for this byte alone.
		window->begin = address;
		window->count = 1;
		window->epoch = 0;
		window->bytes = silence;
		return;
	}
	window->bytes = g_cache + index * kBlock + (window->begin - start);
}

uint32_t sound_stream_epoch() { return g_epoch.load(std::memory_order_relaxed); }

SoundStreamCounts sound_stream_counts() { return { g_read, g_late, g_failed }; }
