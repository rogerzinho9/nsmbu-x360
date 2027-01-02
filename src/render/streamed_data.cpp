#include "streamed_data.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <bitset>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "streamed_data_host.h"
#include "x360_prefetch.h"

namespace {

// The file comes in blocks of this size, which stay for the next draws: read one by one, a draw's few kilobytes cost a
// trip of the disk each, and a step of the map asks for hundreds. One thread reads all of them, so that the disk goes
// along the file, many at once where they follow each other. In this order: what a draw needs; what the map's last visit
// started with; the rest of the vertices and indices of the world a draw was of, 3 to 7 MB that are together in the file,
// and then of the others it has drawn and the castle, which the view from above shows; and what is around the last block that wasn't here.
constexpr uint32_t BLOCK_BYTES = 64 << 10, BLOCKS_MOST = 256, BLOCKS_LEAST = 32, BLOCKS_AT_ONCE = 8;
constexpr uint32_t FILE_BLOCKS_MOST = 4096, URGENT_MOST = 256, NONE = UINT32_MAX;
// In frames: a block nothing read for this long gives its place to one read ahead; and after this long without a read
// the map isn't there any more, and all of it goes back.
constexpr uint32_t OLD_FRAMES = 600, GONE_FRAMES = 300;
constexpr uint32_t PAUSE_MS = 2;
// In frames with the map: those that wait for what they draw, and those whose blocks the next visit reads first.
constexpr uint32_t OPENING_FRAMES = 20, FIRST_FRAMES = 90;
// After this many in a row that left something for later, blocks may be taking each other's places: for some frames then
// only the first draw left has its own read, and so each comes in its turn. None waits: the view going over other worlds
// leaves something in every frame, and a frame that waited for all of it stopped the picture for up to 2 s.
constexpr uint32_t LATER_MOST = 240, ALONE_FRAMES = 60;
// The first frames of a map that only ask for what they draw, each then waiting for all of it at once; and how long at most.
constexpr uint32_t GATHER_FRAMES = 3, GATHER_MOST_MS = 3000;
// Without memory for blocks each read stops the picture: after so long in a frame the rest is left for the next. But after many
// frames in a row that left some, one has all its time, as what comes last might never have its turn.
constexpr uint32_t READ_MOST_MS = 30, STARVED_MOST = 120;
// Blocks found when memory was short are few, and take each other's places: how often more are looked for while draws are left
// for later.
constexpr uint32_t GROW_FRAMES = 30;
// A read that takes this long is logged, the first many of them.
constexpr uint32_t SLOW_MS = 300, SLOW_LOGGED_MOST = 40;
constexpr uint32_t SUM_STEP = 0x9E3779B1, TRIES_MOST = 4, WRONG_LOGGED_MOST = 40;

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
uint64_t g_file_bytes;

std::mutex g_mutex;
std::condition_variable g_changed;
uint8_t *g_memory;
// What the disk writes to. A copy of one block asks for lines ahead, past its end, and those of the next block, taken into
// the CPU's cache while the disk was still writing it, would stay as they were before.
uint8_t *g_landing;
uint32_t g_block_count, g_frame, g_last_read, g_center, g_waiting;
bool g_center_known, g_loading_ahead;
// The memory goes back once what is being read is there: nothing more is, but for what is waited for.
bool g_giving;
// Blocks asked for ahead of their use, first and past the last.
uint32_t g_wanted, g_wanted_end;
Block g_blocks[BLOCKS_MOST];

struct Blocks {
	uint32_t next, end;
};
// What draws need, by number; one that couldn't be read; and whether blocks are read one by one, as many at once failed.
std::vector<uint32_t> g_urgent;
uint32_t g_failed = NONE;
bool g_one_by_one;
// Each world's vertices and indices, and what is left to look at of the last one's.
Blocks g_worlds[X360_STREAMED_WORLDS_MOST], g_world;
uint32_t g_world_count, g_world_now = NONE;
// The worlds gone on with after that one, a bit each: those anything was drawn of so far, and the castle, which is
// CS_W8a and CS_W8b of the twelve.
constexpr uint32_t CASTLE = 1u << 8 | 1u << 9, ALL_WORLDS = 12;
uint32_t g_drawn_worlds, g_next_worlds;
// Frames the map was drawn in and, since the last one, those it wasn't.
uint32_t g_shown, g_absent;
// The blocks the last visit's first frames asked for, those this one's did so far, and those that are read ahead of it.
std::bitset<FILE_BLOCKS_MOST> g_first, g_first_now;
// The textures they drew, by address, in order.
constexpr uint32_t FIRST_TEXTURES_MOST = 1023;
std::vector<uint32_t> g_first_textures, g_first_textures_now;
std::vector<uint32_t> g_again;
bool g_prepared, g_first_to_write;
// Frames in a row that left something for later.
uint32_t g_later_frames;
bool g_later_now, g_took_later;
std::atomic<uint32_t> g_later;
// What the frame gathers, and how many did since the map began.
std::vector<uint32_t> g_gathered;
uint32_t g_gathers;
bool g_gathering;
// This frame's time in reads, once the map is there; whether it left some for that; and the frames in a row that did.
uint64_t g_read_us;
bool g_out_of_time;
uint32_t g_starved;
// A sum of each block, made on the PC with the file; none without that file. Read once, before anything else reads.
std::vector<uint32_t> g_sums;
std::atomic<uint32_t> g_wrong;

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

bool fresh(const Block &block) { return block.state == LOADING || (block.state == READY && g_frame - block.used < OLD_FRAMES); }

// As tools/shrink_assets.py's sums(): of whole blocks, past the file's end of zeros.
uint32_t sum_of(const uint8_t *from)
{
	const uint32_t *const words = (const uint32_t *)from;
	uint32_t sum = 0;
	for (uint32_t i = 0; i < BLOCK_BYTES / 4; i += 4) {
		if (i % (X360_CACHE_LINE / 4) == 0 && i + (X360_AHEAD_BYTES + X360_CACHE_LINE) / 4 <= BLOCK_BYTES / 4)
			x360_prefetch(&words[i + X360_AHEAD_BYTES / 4]);
		sum = (((sum * SUM_STEP + words[i]) * SUM_STEP + words[i + 1]) * SUM_STEP + words[i + 2]) * SUM_STEP + words[i + 3];
	}
	return sum;
}

// The first of these blocks that isn't what the file has, or count.
uint32_t first_wrong(const uint8_t *from, uint32_t number, uint32_t count)
{
	for (uint32_t i = 0; i < count; i++)
		if (number + i < g_sums.size() && sum_of(from + i * BLOCK_BYTES) != g_sums[number + i])
			return i;
	return count;
}

// Reads blocks that follow each other into places that do, with the lock let go of meanwhile. What the file doesn't have is
// zero.
bool load(std::unique_lock<std::mutex> &lock, FILE *file, Block *blocks, uint32_t number, uint32_t count)
{
	for (uint32_t i = 0; i < count; i++)
		blocks[i] = { number + i, g_frame, LOADING };
	uint8_t *const to = bytes_of(*blocks);
	const uint32_t bytes = count * BLOCK_BYTES;
	const uint64_t offset = (uint64_t)number * BLOCK_BYTES, left = g_file_bytes > offset ? g_file_bytes - offset : 0;
	uint8_t *const landing = g_landing ? g_landing : to;
	lock.unlock();
	const auto began = std::chrono::steady_clock::now();
	size_t read = 0;
	bool good = false;
	for (uint32_t tries = 0; !good && tries < TRIES_MOST; tries++) {
		const bool found = !fseek(file, (long)offset, SEEK_SET);
		read = found ? fread(landing, 1, bytes, file) : 0;
		// Less than the file has is a failure too, whatever the disk says of it: zeros would be drawn as vertices.
		good = found && read >= std::min<uint64_t>(bytes, left);
		clearerr(file);
		if (!good)
			break;
		// The disk writes past the CPU's cache, which may still have lines of what was read here before.
		x360_flush_cache(landing, bytes);
		memset(landing + read, 0, bytes - read);
		const uint32_t wrong = first_wrong(landing, number, count);
		if (landing != to)
			memcpy(to, landing, bytes);
		if (wrong == count && (landing == to || first_wrong(to, number, count) == count))
			break;
		static std::atomic<uint32_t> logged;
		g_wrong++;
		// If it is always so, the sums are of another file.
		good = tries + 1 == TRIES_MOST;
		if (logged++ < WRONG_LOGGED_MOST)
			streamed_host_log("[x360] world map: block %u of %u+%u isn't the file's (%s), try %u", (unsigned)(wrong == count ? number : number + wrong),
				(unsigned)number, (unsigned)count, wrong == count ? "its copy" : "as read", (unsigned)(tries + 1));
	}
	const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - began).count();
	static std::atomic<uint32_t> logged;
	if (ms >= SLOW_MS && logged++ < SLOW_LOGGED_MOST)
		streamed_host_log("[x360] slow disk: %u KB of the world map took %u ms", (unsigned)(read >> 10), (unsigned)ms);
	g_reads++;
	g_bytes += (uint32_t)read;
	lock.lock();
	for (uint32_t i = 0; i < count; i++)
		blocks[i].state = good ? READY : EMPTY;
	g_changed.notify_all();
	return good;
}

void want(uint32_t number)
{
	if (g_urgent.size() < URGENT_MOST && std::find(g_urgent.begin(), g_urgent.end(), number) == g_urgent.end())
		g_urgent.push_back(number);
}

// Goes on with the vertices and indices of the world this block has some of.
void want_world(uint32_t number)
{
	for (uint32_t i = 0; i < g_world_count; i++)
		if (i != g_world_now && number >= g_worlds[i].next && number < g_worlds[i].end) {
			g_drawn_worlds |= 1u << i;
			g_world_now = i;
			g_world = g_worlds[i];
			g_next_worlds = (g_drawn_worlds | (g_world_count == ALL_WORLDS ? CASTLE : 0)) & ~(1u << i);
			return;
		}
}

// The next block to read, its place, and whether a draw needs it. False if there is none, or no place for it.
bool next_block(uint32_t &number, Block *&to, bool &urgent)
{
	if (!g_memory || (g_giving && !g_waiting))
		return false;
	to = place();
	if (!to)
		return false;
	std::erase_if(g_urgent, [](uint32_t wanted) { return find(wanted); });
	urgent = !g_urgent.empty();
	if (urgent) {
		// Along the file from where the disk is, then from its start.
		static uint32_t last;
		const auto better = [](uint32_t a, uint32_t b) { return (a < last) != (b < last) ? a >= last : a < b; };
		const auto best = std::min_element(g_urgent.begin(), g_urgent.end(), better);
		number = last = *best;
		g_urgent.erase(best);
		return true;
	}
	if (g_waiting)
		return false;
	for (; g_wanted < g_wanted_end; g_wanted++)
		if (!find(g_wanted)) {
			number = g_wanted;
			return true;
		}
	if (fresh(*to))
		return false;
	while (!g_again.empty()) {
		number = g_again.back();
		g_again.pop_back();
		if (!find(number))
			return true;
	}
	for (;;) {
		for (; g_world.next < g_world.end; g_world.next++)
			if (!find(g_world.next)) {
				number = g_world.next;
				return true;
			}
		if (!g_next_worlds)
			break;
		g_world = g_worlds[std::countr_zero(g_next_worlds)];
		g_next_worlds &= g_next_worlds - 1;
	}
	if (!g_center_known)
		return false;
	for (uint32_t away = 1; away < g_block_count; away++)
		for (const uint32_t candidate : { g_center + away, g_center - away })
			if (candidate < g_file_blocks && !find(candidate)) {
				number = candidate;
				return true;
			}
	g_center_known = false;
	return false;
}

// The blocks a map starts with are kept beside its file, so that the first visit after the title is started has them too:
// the count of the file's blocks, a bit for each, the count of the textures and their addresses. Older files end before those.
bool first_file(const char *mode, std::bitset<FILE_BLOCKS_MOST> &first, std::vector<uint32_t> &textures)
{
	uint32_t words[1 + FILE_BLOCKS_MOST / 32] = { g_file_blocks };
	FILE *file = fopen((std::string(streamed_host_file()) + ".first").c_str(), mode);
	// X360 Mobile doesn't let the game write beside its files.
	if (!file)
		file = fopen("cache:\\worlds.gpu.first", mode);
	if (!file)
		return false;
	bool good;
	if (*mode == 'w') {
		for (uint32_t i = 0; i < FILE_BLOCKS_MOST; i++)
			words[1 + i / 32] |= (uint32_t)first.test(i) << i % 32;
		const uint32_t count = std::min<uint32_t>(textures.size(), FIRST_TEXTURES_MOST);
		good = fwrite(words, sizeof words, 1, file) == 1 && fwrite(&count, sizeof count, 1, file) == 1 &&
			fwrite(textures.data(), sizeof textures[0], count, file) == count;
	} else {
		good = fread(words, sizeof words, 1, file) == 1 && words[0] == g_file_blocks;
		for (uint32_t i = 0; good && i < FILE_BLOCKS_MOST; i++)
			first.set(i, words[1 + i / 32] >> i % 32 & 1);
		uint32_t count = 0;
		textures.clear();
		if (good && fread(&count, sizeof count, 1, file) == 1 && count <= FIRST_TEXTURES_MOST) {
			textures.resize(count);
			if (fread(textures.data(), sizeof textures[0], count, file) != count)
				textures.clear();
		}
	}
	return !fclose(file) && good;
}

void read_blocks()
{
	streamed_host_thread();
	std::unique_lock<std::mutex> lock(g_mutex);
	for (;;) {
		uint32_t number;
		Block *to;
		bool urgent;
		if (!next_block(number, to, urgent)) {
			if (std::exchange(g_first_to_write, false)) {
				std::bitset<FILE_BLOCKS_MOST> first = g_first, before;
				std::vector<uint32_t> textures = g_first_textures, textures_before;
				lock.unlock();
				if (!first_file("rb", before, textures_before) || before != first || textures_before != textures)
					first_file("wb", first, textures);
				lock.lock();
				continue;
			}
			g_changed.wait(lock);
			continue;
		}
		// Those that follow it too, while there is room after its place.
		uint32_t count = 1;
		while (!g_one_by_one && count < BLOCKS_AT_ONCE && to + count < g_blocks + g_block_count && !fresh(to[count]) &&
			number + count < g_file_blocks && !find(number + count))
			count++;
		g_loading_ahead = true;
		const bool good = load(lock, g_ahead_file, to, number, count);
		g_loading_ahead = false;
		g_ahead += good && !urgent;
		if (!good && count > 1) {
			if (urgent)
				want(number);
		} else if (!good) {
			g_failed = number;
			g_center_known = false;
			g_wanted = g_wanted_end = 0;
			g_world.next = g_world.end;
			g_next_worlds = 0;
			g_again.clear();
		}
		g_one_by_one = !good;
		g_changed.notify_all();
		if (urgent)
			continue;
		// The sounds are read from the same disk.
		lock.unlock();
		streamed_host_sleep(PAUSE_MS);
		lock.lock();
	}
}

// Once nobody reads into them or from them.
void free_blocks(std::unique_lock<std::mutex> &lock)
{
	g_giving = false;
	if (!g_memory)
		return;
	g_center_known = false;
	g_wanted = g_wanted_end = 0;
	g_again.clear();
	g_world_now = NONE;
	g_world = {};
	g_changed.wait(lock, [] { return !g_loading_ahead && !g_waiting; });
	if (!g_memory)
		return;
	x360_flush_cache(g_memory, g_block_count * BLOCK_BYTES);
	streamed_host_free(g_memory);
	g_memory = nullptr;
	if (g_landing) {
		x360_flush_cache(g_landing, BLOCKS_AT_ONCE * BLOCK_BYTES);
		streamed_host_free(g_landing);
	}
	g_landing = nullptr;
	g_block_count = 0;
	g_urgent.clear();
	std::fill_n(g_blocks, BLOCKS_MOST, Block{});
	g_changed.notify_all();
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
	g_file_bytes = (uint64_t)ftell(g_file);
	g_file_blocks = (uint32_t)((g_file_bytes + BLOCK_BYTES - 1) / BLOCK_BYTES);
	uint32_t head[2 + 2 * X360_STREAMED_WORLDS_MOST] = {};
	rewind(g_file);
	if (fread(head, 1, sizeof head, g_file) == sizeof head && head[0] == X360_STREAMED_GEOMETRY_MARK)
		for (; g_world_count < std::min<uint32_t>(head[1], X360_STREAMED_WORLDS_MOST); g_world_count++) {
			const uint32_t begin = head[2 + 2 * g_world_count], end = head[3 + 2 * g_world_count];
			g_worlds[g_world_count] = { begin / BLOCK_BYTES, std::min((end + BLOCK_BYTES - 1) / BLOCK_BYTES, g_file_blocks) };
		}
	clearerr(g_file);
	if (FILE *const sums = fopen((std::string(streamed_host_file()) + ".sum").c_str(), "rb")) {
		uint32_t count = 0;
		if (fread(&count, sizeof count, 1, sums) == 1 && count == g_file_blocks) {
			g_sums.resize(count);
			if (fread(g_sums.data(), sizeof g_sums[0], count, sums) != count)
				g_sums.clear();
		}
		fclose(sums);
	}
	streamed_host_log("[x360] world map: %u blocks, %u with a sum", (unsigned)g_file_blocks, (unsigned)g_sums.size());
	first_file("rb", g_first, g_first_textures);
	g_ahead_file = fopen(streamed_host_file(), "rb");
	setvbuf(g_file, nullptr, _IONBF, 0);
	if (g_ahead_file) {
		setvbuf(g_ahead_file, nullptr, _IONBF, 0);
		std::thread(read_blocks).detach();
	}
	return true;
}

void find_memory()
{
	for (uint32_t count = BLOCKS_MOST; !g_memory && count >= BLOCKS_LEAST; count /= 2) {
		g_memory = (uint8_t *)streamed_host_memory(count * BLOCK_BYTES);
		g_block_count = g_memory ? count : 0;
		if (g_memory)
			g_landing = (uint8_t *)streamed_host_memory(BLOCKS_AT_ONCE * BLOCK_BYTES);
	}
}

// More memory for blocks, if there is now: what is here moves there. Not while any is read or waited for.
void grow()
{
	if (!g_memory || g_block_count >= BLOCKS_MOST || g_loading_ahead || g_waiting || g_giving)
		return;
	uint8_t *memory = nullptr;
	uint32_t count = BLOCKS_MOST;
	while (count > g_block_count && !(memory = (uint8_t *)streamed_host_memory(count * BLOCK_BYTES)))
		count /= 2;
	if (!memory)
		return;
	for (uint32_t i = 0; i < g_block_count; i++)
		if (g_blocks[i].state == READY)
			memcpy(memory + i * BLOCK_BYTES, g_memory + i * BLOCK_BYTES, BLOCK_BYTES);
	x360_flush_cache(g_memory, g_block_count * BLOCK_BYTES);
	streamed_host_free(g_memory);
	streamed_host_log("[x360] world map: room for %u KB of its file, from %u KB", (unsigned)(count * (BLOCK_BYTES >> 10)),
		(unsigned)(g_block_count * (BLOCK_BYTES >> 10)));
	g_memory = memory;
	g_block_count = count;
	g_changed.notify_all();
}

// Notes a block a draw asked for.
// A texture's count only while the map opens: those made ahead after that aren't what it starts with.
void asked_for(uint32_t number, bool texture = false)
{
	if (g_shown < (texture ? OPENING_FRAMES : FIRST_FRAMES) && number < FILE_BLOCKS_MOST)
		g_first_now.set(number);
	want_world(number);
}

// Whether the frame has no time for another read that stops it.
bool out_of_time()
{
	if (g_shown < OPENING_FRAMES || g_read_us < READ_MOST_MS * 1000 || g_starved >= STARVED_MOST)
		return false;
	g_out_of_time = g_took_later = true;
	g_later++;
	return true;
}

// streamed_later for a map's first frames.
bool gather(uint32_t first, uint32_t end)
{
	if (g_gathers >= GATHER_FRAMES)
		return false;
	find_memory();
	if (!g_memory || end - first > g_block_count / 2)
		return false;
	bool later = false;
	for (uint32_t number = first; number < end; number++) {
		asked_for(number);
		Block *const block = find(number);
		if (block)
			block->used = g_frame;
		later |= !block || block->state != READY;
		// More would take each other's places.
		if ((!block || block->state != READY) && g_gathered.size() < g_block_count * 3 / 4 &&
			std::find(g_gathered.begin(), g_gathered.end(), number) == g_gathered.end()) {
			g_gathered.push_back(number);
			if (!block)
				want(number);
		}
	}
	if (later) {
		g_gathering = g_took_later = true;
		g_last_read = g_frame;
		g_changed.notify_all();
	}
	return later;
}

void missed(uint32_t number)
{
	g_center = number;
	g_center_known = true;
}

bool copy_block(std::unique_lock<std::mutex> &lock, uint32_t number, uint32_t from, uint32_t bytes, uint8_t *to, bool once)
{
	asked_for(number, once);
	Block *block = find(number);
	while (!block || block->state != READY) {
		if (!block && !g_ahead_file) {
			block = place();
			if (!block || !load(lock, g_file, block, number, 1))
				return false;
			break;
		}
		if (!block && g_failed == number) {
			g_failed = NONE;
			return false;
		}
		if (!block) {
			want(number);
			missed(number);
		}
		g_changed.notify_all();
		g_changed.wait(lock);
		block = find(number);
	}
	// What is read only once gives its place before the rest does.
	// While the map is loading its textures are read one after the other, each to be made at once.
	block->used = !once ? g_frame : g_frame - (g_shown ? OLD_FRAMES / 2 : OLD_FRAMES);
	memcpy(to, bytes_of(*block) + from, bytes);
	return true;
}

}

namespace {

struct ReadTimer {
	std::chrono::steady_clock::time_point began = std::chrono::steady_clock::now();
	~ReadTimer()
	{
		const uint64_t us = (uint64_t)std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - began).count();
		const std::unique_lock<std::mutex> lock(g_mutex);
		g_read_us += us;
	}
};

}

uint32_t streamed_read(uint32_t slot, uint32_t address, uint32_t bytes)
{
	// Before the lock, so that it ends after it.
	const ReadTimer timer;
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
		const uint32_t read = (uint32_t)fread(to, 1, bytes, g_file);
		clearerr(g_file);
		x360_flush_cache(to, bytes);
		g_reads++;
		g_bytes += read;
		if (read < std::min<uint64_t>(bytes, g_file_bytes > offset ? g_file_bytes - offset : 0))
			return 0;
		return (uint32_t)(uintptr_t)to;
	}
	g_waiting++;
	bool good = true;
	for (uint32_t done = 0; good && done < bytes;) {
		const uint32_t number = (offset + done) / BLOCK_BYTES, from = (offset + done) % BLOCK_BYTES;
		const uint32_t part = std::min(BLOCK_BYTES - from, bytes - done);
		good = number >= g_file_blocks || copy_block(lock, number, from, part, to + done, slot == STREAMED_TEXTURE);
		done += part;
	}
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

bool streamed_later(uint32_t address, uint32_t bytes)
{
	if (!open() || !g_ahead_file || !bytes || address < X360_STREAMED_BASE)
		return false;
	const uint32_t offset = address - X360_STREAMED_BASE;
	const uint32_t first = offset / BLOCK_BYTES, end = std::min((offset + bytes - 1) / BLOCK_BYTES + 1, g_file_blocks);
	std::unique_lock<std::mutex> lock(g_mutex);
	if (g_shown < OPENING_FRAMES)
		return gather(first, end);
	g_last_read = g_frame;
	find_memory();
	if (!g_memory || end - first > g_block_count / 2)
		return out_of_time();
	bool later = false;
	for (uint32_t number = first; number < end; number++) {
		const Block *const block = find(number);
		later |= !block || block->state != READY;
	}
	const bool alone = later && g_later_frames >= LATER_MOST;
	if (alone && !g_later_now)
		std::erase_if(g_urgent, [=](uint32_t number) { return number < first || number >= end; });
	for (uint32_t number = first; number < end && !(alone && g_later_now); number++) {
		asked_for(number);
		Block *const block = find(number);
		if (block)
			block->used = g_frame;
		else {
			want(number);
			missed(number);
		}
	}
	if (later) {
		g_later_now = g_took_later = true;
		g_later++;
		g_changed.notify_all();
	}
	return later;
}

bool streamed_gather()
{
	std::unique_lock<std::mutex> lock(g_mutex);
	if (!std::exchange(g_gathering, false))
		return false;
	g_gathers++;
	const auto began = std::chrono::steady_clock::now();
	// One that is neither here nor asked for any more couldn't be read, or gave its place.
	const auto there = [] {
		return !g_memory || g_giving || std::all_of(g_gathered.begin(), g_gathered.end(), [](uint32_t number) {
			const Block *const block = find(number);
			return block ? block->state == READY : std::find(g_urgent.begin(), g_urgent.end(), number) == g_urgent.end();
		});
	};
	g_changed.notify_all();
	const bool all = g_changed.wait_for(lock, std::chrono::milliseconds(GATHER_MOST_MS), there);
	streamed_host_log("[x360] world map: %u blocks read together in %u ms%s", (unsigned)g_gathered.size(),
		(unsigned)std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - began).count(), all ? "" : ", not all");
	g_gathered.clear();
	return true;
}

bool streamed_took_later() { return std::exchange(g_took_later, false); }

bool streamed_opening()
{
	const std::unique_lock<std::mutex> lock(g_mutex);
	return g_shown < OPENING_FRAMES;
}

void streamed_prepare()
{
	if (!open() || !g_ahead_file)
		return;
	std::unique_lock<std::mutex> lock(g_mutex);
	g_shown = g_gathers = 0;
	if (g_prepared)
		return;
	g_first_now.reset();
	g_first_textures_now.clear();
	if (g_first.none())
		return;
	find_memory();
	if (!g_memory)
		return;
	g_prepared = true;
	g_last_read = g_frame;
	// The vertices and indices first, which stay for the draws; then the textures, each of which gives its place to others once
	// it is made. All is in the order of the file.
	const auto geometry = [](uint32_t number) {
		return std::any_of(g_worlds, g_worlds + g_world_count, [=](const Blocks &world) { return number >= world.next && number < world.end; });
	};
	g_again.clear();
	for (const bool turn : { true, false })
		for (uint32_t number = 0; number < std::min(g_file_blocks, FILE_BLOCKS_MOST); number++)
			if (g_first.test(number) && geometry(number) == turn)
				g_again.push_back(number);
	std::reverse(g_again.begin(), g_again.end());
	streamed_host_log("[x360] world map: %u KB of its last visit are read ahead", (unsigned)(g_again.size() * (BLOCK_BYTES >> 10)));
	g_changed.notify_all();
}

void streamed_texture_first(uint32_t address)
{
	const std::unique_lock<std::mutex> lock(g_mutex);
	if (g_shown >= OPENING_FRAMES || g_first_textures_now.size() >= FIRST_TEXTURES_MOST)
		return;
	const auto place = std::lower_bound(g_first_textures_now.begin(), g_first_textures_now.end(), address);
	if (place == g_first_textures_now.end() || *place != address)
		g_first_textures_now.insert(place, address);
}

bool streamed_texture_was_first(uint32_t address)
{
	const std::unique_lock<std::mutex> lock(g_mutex);
	return std::binary_search(g_first_textures.begin(), g_first_textures.end(), address);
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

void streamed_end_frame(bool memory_short, bool map_drawn)
{
	std::unique_lock<std::mutex> lock(g_mutex);
	g_frame++;
	if (map_drawn) {
		if (++g_shown == FIRST_FRAMES) {
			// Without memory for blocks nothing was noted.
			if (g_first_now.any())
				g_first = g_first_now;
			if (!g_first_textures_now.empty())
				g_first_textures = g_first_textures_now;
			g_first_to_write = true;
			g_changed.notify_all();
		}
		g_absent = 0;
		g_prepared = false;
	} else if (++g_absent == GONE_FRAMES) {
		g_shown = g_gathers = 0;
	}
	static uint32_t left;
	left += g_later_now || g_out_of_time;
	if (g_frame % GROW_FRAMES == 0 && std::exchange(left, 0) && !memory_short)
		grow();
	g_starved = std::exchange(g_out_of_time, false) ? g_starved + 1 : 0;
	g_read_us = 0;
	g_later_frames = g_later_now ? (g_later_frames + 1) % (LATER_MOST + ALONE_FRAMES) : 0;
	g_later_now = false;
	const bool gave = std::exchange(g_giving, false);
	if (!g_memory || (!memory_short && (g_shown || g_frame - g_last_read < GONE_FRAMES))) {
		if (gave)
			g_changed.notify_all();
		return;
	}
	// The picture doesn't stop for the disk: a frame on, that read is done.
	if (g_loading_ahead)
		g_giving = true;
	else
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
		streamed_host_log("[x360] world map: %u asked for, %u left for a later frame, %u reads, %u of them ahead, %u KB; %u KB kept, %u wrong",
			asked, g_later.exchange(0), reads, ahead, bytes >> 10, g_block_count * (BLOCK_BYTES >> 10), g_wrong.exchange(0));
}
