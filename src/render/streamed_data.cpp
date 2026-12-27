#include "streamed_data.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

#include "streamed_data_host.h"

namespace {

// The file comes in blocks of this size, which stay for the next draws: read one by one, a draw's few kilobytes cost a
// trip of the disk each, and a step of the map asks for hundreds. While nothing waits, a thread reads what is around the
// last block asked for: a world's data is together in the file and all of it fits, so walking finds it here.
constexpr uint32_t BLOCK_BYTES = 64 << 10, BLOCKS_MOST = 256, BLOCKS_LEAST = 32;
// In frames: a block nothing read for this long gives its place to one read ahead; and after this long without a read
// the map isn't there any more, and all of it goes back.
constexpr uint32_t OLD_FRAMES = 600, GONE_FRAMES = 300;
constexpr uint32_t PAUSE_MS = 2;

enum State : uint8_t { EMPTY, LOADING, READY };
struct Block {
	uint32_t number, used;
	State state;
};

// Words, so that they are aligned as the guest's are.
std::vector<uint64_t> g_slots[STREAMED_SLOTS];
FILE *g_file, *g_ahead_file;
bool g_opened;
std::atomic<uint32_t> g_reads, g_bytes, g_asked, g_ahead;
uint32_t g_file_blocks;

std::mutex g_mutex;
std::condition_variable g_changed;
uint8_t *g_memory;
uint32_t g_block_count, g_frame, g_last_read, g_center, g_waiting;
bool g_center_known, g_loading_ahead;
// Blocks asked for ahead of their use, first and past the last.
uint32_t g_wanted, g_wanted_end;
Block g_blocks[BLOCKS_MOST];

Block *find(uint32_t number)
{
	for (uint32_t i = 0; i < g_block_count; i++)
		if (g_blocks[i].state != EMPTY && g_blocks[i].number == number)
			return &g_blocks[i];
	return nullptr;
}

// The place for another block: an empty one, or that of the one used longest ago.
Block *place()
{
	Block *best = nullptr;
	for (uint32_t i = 0; i < g_block_count; i++) {
		Block &block = g_blocks[i];
		if (block.state == EMPTY)
			return &block;
		if (block.state == READY && (!best || (int32_t)(block.used - best->used) < 0))
			best = &block;
	}
	return best;
}

uint8_t *bytes_of(const Block &block) { return g_memory + (&block - g_blocks) * BLOCK_BYTES; }

// Reads a block into its place, with the lock let go of meanwhile. What the file doesn't have is zero.
bool load(std::unique_lock<std::mutex> &lock, FILE *file, Block &block, uint32_t number)
{
	block = { number, g_frame, LOADING };
	uint8_t *const to = bytes_of(block);
	lock.unlock();
	const bool found = !fseek(file, (long)(number * BLOCK_BYTES), SEEK_SET);
	const size_t read = found ? fread(to, 1, BLOCK_BYTES, file) : 0;
	const bool good = found && (read == BLOCK_BYTES || !ferror(file));
	clearerr(file);
	if (good)
		memset(to + read, 0, BLOCK_BYTES - read);
	g_reads++;
	g_bytes += (uint32_t)read;
	lock.lock();
	block.state = good ? READY : EMPTY;
	g_changed.notify_all();
	return good;
}

// The nearest block to the last one asked for that isn't here and has a place, or none.
bool next_ahead(uint32_t &number, Block *&to)
{
	if (!g_memory || g_waiting)
		return false;
	to = place();
	if (!to)
		return false;
	for (; g_wanted < g_wanted_end; g_wanted++)
		if (!find(g_wanted)) {
			number = g_wanted;
			return true;
		}
	if (!g_center_known || (to->state == READY && g_frame - to->used < OLD_FRAMES))
		return false;
	for (uint32_t away = 1; away < g_block_count; away++)
		for (const uint32_t candidate : { g_center + away, g_center - away })
			if (candidate < g_file_blocks && !find(candidate)) {
				number = candidate;
				return true;
			}
	return false;
}

void read_ahead()
{
	streamed_host_thread();
	std::unique_lock<std::mutex> lock(g_mutex);
	for (;;) {
		uint32_t number;
		Block *to;
		if (!next_ahead(number, to)) {
			g_changed.wait(lock);
			continue;
		}
		g_loading_ahead = true;
		const bool good = load(lock, g_ahead_file, *to, number);
		g_loading_ahead = false;
		g_changed.notify_all();
		g_ahead += good;
		if (!good) {
			g_center_known = false;
			g_wanted = g_wanted_end = 0;
		}
		// The sounds are read from the same disk.
		lock.unlock();
		streamed_host_sleep(PAUSE_MS);
		lock.lock();
	}
}

// Once nobody reads into them or from them.
void free_blocks(std::unique_lock<std::mutex> &lock)
{
	if (!g_memory)
		return;
	g_center_known = false;
	g_wanted = g_wanted_end = 0;
	g_changed.wait(lock, [] { return !g_loading_ahead && !g_waiting; });
	if (!g_memory)
		return;
	streamed_host_free(g_memory);
	g_memory = nullptr;
	g_block_count = 0;
	std::fill_n(g_blocks, BLOCKS_MOST, Block{});
}

bool open()
{
	if (g_opened)
		return g_file;
	g_opened = true;
	g_file = fopen(streamed_host_file(), "rb");
	if (!g_file) {
		streamed_host_log("FAIL: [x360] the world map's file isn't there: it has no picture");
		return false;
	}
	fseek(g_file, 0, SEEK_END);
	g_file_blocks = ((uint32_t)ftell(g_file) + BLOCK_BYTES - 1) / BLOCK_BYTES;
	g_ahead_file = fopen(streamed_host_file(), "rb");
	setvbuf(g_file, nullptr, _IONBF, 0);
	if (g_ahead_file) {
		setvbuf(g_ahead_file, nullptr, _IONBF, 0);
		std::thread(read_ahead).detach();
	}
	return true;
}

void find_memory()
{
	for (uint32_t count = BLOCKS_MOST; !g_memory && count >= BLOCKS_LEAST; count /= 2) {
		g_memory = (uint8_t *)streamed_host_memory(count * BLOCK_BYTES);
		g_block_count = g_memory ? count : 0;
	}
}

bool copy_block(std::unique_lock<std::mutex> &lock, uint32_t number, uint32_t from, uint32_t bytes, uint8_t *to)
{
	Block *block = find(number);
	while (block && block->state == LOADING) {
		g_changed.wait(lock);
		block = find(number);
	}
	if (!block) {
		block = place();
		// All of them being read is one, at most.
		if (!block || !load(lock, g_file, *block, number))
			return false;
	}
	block->used = g_frame;
	memcpy(to, bytes_of(*block) + from, bytes);
	return true;
}

}

uint32_t streamed_read(uint32_t slot, uint32_t address, uint32_t bytes)
{
	if (!open() || !bytes || address < X360_STREAMED_BASE)
		return 0;
	std::vector<uint64_t> &words = g_slots[slot];
	// One more, as some reads take whole words around the end.
	words.assign(bytes / 8 + 2, 0);
	uint8_t *const to = (uint8_t *)words.data();
	const uint32_t offset = address - X360_STREAMED_BASE;
	g_asked++;
	std::unique_lock<std::mutex> lock(g_mutex);
	g_last_read = g_frame;
	find_memory();
	if (!g_memory) {
		lock.unlock();
		if (fseek(g_file, (long)offset, SEEK_SET))
			return 0;
		g_reads++;
		g_bytes += (uint32_t)fread(to, 1, bytes, g_file);
		clearerr(g_file);
		return (uint32_t)(uintptr_t)to;
	}
	g_waiting++;
	bool good = true;
	for (uint32_t done = 0; good && done < bytes;) {
		const uint32_t number = (offset + done) / BLOCK_BYTES, from = (offset + done) % BLOCK_BYTES;
		const uint32_t part = std::min(BLOCK_BYTES - from, bytes - done);
		good = number >= g_file_blocks || copy_block(lock, number, from, part, to + done);
		done += part;
		g_center = number;
	}
	g_center_known = true;
	g_waiting--;
	g_changed.notify_all();
	return good ? (uint32_t)(uintptr_t)to : 0;
}

bool streamed_ready(uint32_t address, uint32_t bytes)
{
	if (!open() || !g_ahead_file || !bytes || address < X360_STREAMED_BASE)
		return false;
	const uint32_t offset = address - X360_STREAMED_BASE;
	const uint32_t first = offset / BLOCK_BYTES, end = std::min((offset + bytes - 1) / BLOCK_BYTES + 1, g_file_blocks);
	std::unique_lock<std::mutex> lock(g_mutex);
	g_last_read = g_frame;
	find_memory();
	if (!g_memory || end - first > g_block_count / 2)
		return false;
	bool ready = true;
	for (uint32_t number = first; number < end; number++) {
		Block *const block = find(number);
		if (block)
			block->used = g_frame;
		ready &= block && block->state == READY;
	}
	if (!ready && (g_wanted >= g_wanted_end || g_wanted < first || g_wanted_end != end)) {
		g_wanted = first;
		g_wanted_end = end;
		g_changed.notify_all();
	}
	return ready;
}

bool streamed_quick()
{
	const std::unique_lock<std::mutex> lock(g_mutex);
	return g_memory;
}

void streamed_done()
{
	constexpr size_t KEPT_WORDS = (64 << 10) / sizeof(uint64_t);
	for (std::vector<uint64_t> &words : g_slots)
		if (words.capacity() > KEPT_WORDS)
			std::vector<uint64_t>().swap(words);
}

void streamed_end_frame(bool memory_short)
{
	std::unique_lock<std::mutex> lock(g_mutex);
	g_frame++;
	if (!g_memory || (!memory_short && g_frame - g_last_read < GONE_FRAMES))
		return;
	free_blocks(lock);
}

void streamed_give_back()
{
	std::unique_lock<std::mutex> lock(g_mutex);
	free_blocks(lock);
}

void streamed_log_use()
{
	const uint32_t reads = g_reads.exchange(0), bytes = g_bytes.exchange(0), asked = g_asked.exchange(0), ahead = g_ahead.exchange(0);
	if (asked || reads)
		streamed_host_log("[x360] world map: %u asked for, %u reads, %u of them ahead, %u KB; %u KB kept", asked, reads, ahead,
			bytes >> 10, g_block_count * (BLOCK_BYTES >> 10));
}
