// Runs src/render/streamed_data.cpp on the PC over a file made here: what is read must be the file's, whatever was read
// ahead or gave its place. usage: c++ -std=c++20 -Iinclude -Isrc/render tests/host/streamed_data_test.cpp
// -lpthread -o T && T FILE_TO_MAKE
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <vector>


// A disk whose bytes don't always get to the CPU, as past its cache: the sums must tell.
static size_t bad_fread(void *to, size_t size, size_t count, FILE *file);
#define fread bad_fread
// Whole, for its slots: the addresses it returns are of 32 bits.
#include "../../src/render/streamed_data.cpp"
#undef fread

static uint32_t g_spoilt, g_disk_us;
static size_t bad_fread(void *to, size_t size, size_t count, FILE *file)
{
	static uint32_t reads;
	if (g_disk_us)
		std::this_thread::sleep_for(std::chrono::microseconds(g_disk_us));
	const size_t read = fread(to, size, count, file);
	if (to == g_landing && read >= BLOCK_BYTES && ++reads % 5 == 0) {
		((uint32_t *)to)[reads * 7919 % (BLOCK_BYTES / 4)] ^= 1u << reads % 32;
		g_spoilt++;
	}
	return read;
}

static const char *g_name;
static uint32_t g_most = 16 << 20;

const char *streamed_host_file() { return g_name; }
void *streamed_host_memory(uint32_t bytes) { return bytes <= g_most ? malloc(bytes) : nullptr; }
void streamed_host_free(void *memory) { free(memory); }
void streamed_host_thread() {}
void streamed_host_sleep(uint32_t ms) { std::this_thread::sleep_for(std::chrono::microseconds(ms * 20)); }
void streamed_host_log(const char *format, ...)
{
	va_list arguments;
	va_start(arguments, format);
	vprintf(format, arguments);
	va_end(arguments);
	puts("");
}

static uint32_t next()
{
	static uint32_t seed = 1;
	seed = seed * 1664525 + 1013904223;
	return seed >> 4;
}

// The view goes over the map: every frame draws things that aren't here. None may wait for the disk, and all must come, with
// room for all of them or for a quarter.
static bool pan(uint32_t bytes_of_file, uint32_t memory)
{
	constexpr uint32_t THINGS = 40, BYTES = 200000;
	g_most = memory;
	streamed_give_back();
	uint32_t waits = 0, frames = 0, came = 0;
	for (uint32_t i = 0; i < OPENING_FRAMES; i++)
		streamed_end_frame(false, true);
	for (uint32_t view = 0; view < 30; view++) {
		std::vector<uint32_t> things;
		for (uint32_t i = 0; i < THINGS; i++)
			things.push_back(X360_STREAMED_BASE + next() % ((bytes_of_file - BYTES) / 4) * 4);
		for (uint32_t frame = 0; frame < 3000 && !things.empty(); frame++, frames++) {
			std::erase_if(things, [&](uint32_t address) {
				if (streamed_later(address, BYTES))
					return false;
				const std::unique_lock<std::mutex> lock(g_mutex);
				const uint32_t offset = address - X360_STREAMED_BASE;
				for (uint32_t number = offset / BLOCK_BYTES; number <= (offset + BYTES - 1) / BLOCK_BYTES; number++) {
					const Block *const block = find(number);
					waits += !block || block->state != READY;
				}
				came++;
				return true;
			});
			// Always something new at the view's edge.
			streamed_later(X360_STREAMED_BASE + next() % ((bytes_of_file - BYTES) / 4) * 4, 4000);
			streamed_end_frame(false, true);
			std::this_thread::sleep_for(std::chrono::microseconds(100));
		}
	}
	printf("view over the map, %u KB: %u of %u came, %u would wait, %u frames\n", memory >> 10, came, 30 * THINGS, waits, frames);
	return came == 30 * THINGS && !waits;
}

// A map's first frames: what the first asks for comes together, and the next has all of it without a wait. Without memory for
// blocks, a frame past those stops for a few reads only, and all come all the same.
static bool opening(uint32_t bytes_of_file)
{
	constexpr uint32_t THINGS = 300, BYTES = 3000, VIEW_BYTES = 9 << 20;
	g_most = 16 << 20;
	g_disk_us = 2000;
	bool good = true;
	uint32_t asked = 0, left = 0, most_ms = 0;
	for (uint32_t view = 0; view < 12; view++) {
		streamed_give_back();
		for (uint32_t i = 0; i < GONE_FRAMES + 1; i++)
			streamed_end_frame(false, false);
		const uint32_t from = next() % ((bytes_of_file - VIEW_BYTES) / 4) * 4;
		std::vector<uint32_t> things;
		for (uint32_t i = 0; i < THINGS; i++)
			things.push_back(X360_STREAMED_BASE + from + next() % ((VIEW_BYTES - BYTES) / 4) * 4);
		for (const uint32_t address : things)
			asked += streamed_later(address, BYTES);
		const auto began = std::chrono::steady_clock::now();
		good &= streamed_gather() && streamed_took_later();
		most_ms = std::max(most_ms, (uint32_t)std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - began).count());
		streamed_end_frame(false, true);
		for (const uint32_t address : things)
			left += streamed_later(address, BYTES);
		good &= !streamed_gather();
		streamed_took_later();
		streamed_end_frame(false, true);
	}
	printf("a map's first frame: %u asked for, %u still not there in the next, %u ms at most\n", asked, left, most_ms);
	good &= asked > 12 * THINGS / 2 && !left;
	g_most = 0;
	streamed_give_back();
	for (uint32_t i = 0; i < OPENING_FRAMES; i++)
		streamed_end_frame(false, true);
	std::vector<uint32_t> things;
	for (uint32_t i = 0; i < 200; i++)
		things.push_back(X360_STREAMED_BASE + next() % ((bytes_of_file - BYTES) / 4) * 4);
	uint32_t frames = 0, longest = 0;
	for (; frames < 1000 && !things.empty(); frames++) {
		uint32_t reads = 0;
		std::erase_if(things, [&](uint32_t address) { return !streamed_later(address, BYTES) && ++reads && streamed_read(0, address, BYTES) | 1; });
		longest = std::max(longest, reads);
		streamed_end_frame(false, true);
	}
	printf("without memory: all came in %u frames, %u reads in one at most\n", frames, longest);
	good &= things.empty() && frames > 2 && longest <= READ_MOST_MS / 2 + 1;
	g_disk_us = 0;
	streamed_took_later();
	return good;
}

// Blocks found when memory was short: once there is more, draws left for later get room, and what was here is still right.
static bool growing(uint32_t bytes_of_file)
{
	constexpr uint32_t THINGS = 250, BYTES = 3000, FRAMES = 600;
	g_most = BLOCKS_LEAST * BLOCK_BYTES;
	streamed_give_back();
	for (uint32_t i = 0; i < OPENING_FRAMES; i++)
		streamed_end_frame(false, true);
	std::vector<uint32_t> things;
	for (uint32_t i = 0; i < THINGS; i++)
		things.push_back(X360_STREAMED_BASE + next() % ((9 << 20) / 4) * 4);
	// A busy computer's disk may take many more frames than that.
	const auto run = [&](uint32_t frames) {
		uint32_t left = 1;
		for (uint32_t frame = 0; frame < FRAMES || (left && frame < frames); frame++) {
			left = 0;
			for (const uint32_t address : things)
				left += streamed_later(address, BYTES);
			streamed_end_frame(false, true);
			std::this_thread::sleep_for(std::chrono::microseconds(100));
		}
		return left;
	};
	const uint32_t before = run(FRAMES), few = g_block_count;
	g_most = 16 << 20;
	const uint32_t after = run(FRAMES * 50);
	uint32_t wrong = 0;
	for (const uint32_t address : things) {
		// A slow disk leaves it for the next frame.
		bool read = false;
		for (uint32_t tries = 0; tries < FRAMES && !(read = streamed_read(0, address, BYTES)); tries++)
			streamed_end_frame(false, true);
		if (!read) {
			wrong++;
			continue;
		}
		// What is given back is 32 bits of its address, as the console's are.
		const uint32_t *const words = (const uint32_t *)g_slots[0].data();
		const uint32_t first = (address - X360_STREAMED_BASE) / 4;
		for (uint32_t i = 0; i < BYTES / 4; i++)
			wrong += first + i > 64 && words[i] != (first + i) * 2654435761u + 1;
	}
	printf("more memory: %u draws left a frame with %u blocks, %u with %u, %u words wrong\n", before, few, after, g_block_count, wrong);
	streamed_took_later();
	return few == BLOCKS_LEAST && before && g_block_count == BLOCKS_MOST && !after && !wrong;
}

int main(int count, char **arguments)
{
	if (count < 2)
		return 2;
	g_name = arguments[1];
	constexpr uint32_t WORDS = (24 << 20) / 4 + 777;
	std::vector<uint32_t> words(WORDS + (1 << 18));
	for (uint32_t i = 0; i < WORDS; i++)
		words[i] = i * 2654435761u + 1;
	// Where two worlds' vertices are.
	const uint32_t head[] = { X360_STREAMED_GEOMETRY_MARK, 2, 8192, 5 << 20, 13 << 20, (17 << 20) + 5 };
	std::copy(std::begin(head), std::end(head), words.begin());
	FILE *const file = fopen(g_name, "wb");
	fwrite(words.data(), 4, WORDS, file);
	fclose(file);
	{
		const uint32_t blocks = (WORDS * 4 + BLOCK_BYTES - 1) / BLOCK_BYTES;
		words.resize(std::max<size_t>(words.size(), blocks * BLOCK_BYTES / 4));
		std::vector<uint32_t> sums = { blocks };
		for (uint32_t i = 0; i < blocks; i++)
			sums.push_back(sum_of((const uint8_t *)words.data() + i * BLOCK_BYTES));
		FILE *const list = fopen((std::string(g_name) + ".sum").c_str(), "wb");
		fwrite(sums.data(), 4, sums.size(), list);
		fclose(list);
	}
	bool good = true;
	uint32_t left = 0, frames_left = 0;
	uint32_t near = 0, came = 0, asked = 0;
	good &= opening(WORDS * 4);
	good &= growing(WORDS * 4);
	good &= pan(WORDS * 4, 16 << 20);
	good &= pan(WORDS * 4, 2 << 20);
	streamed_took_later();
	// Short of memory while the disk is at it: the frame's end doesn't wait, and the memory goes back all the same.
	{
		uint32_t freed = 0;
		for (uint32_t i = 0; i < 200; i++) {
			g_most = 16 << 20;
			streamed_later(X360_STREAMED_BASE + next() % (WORDS - 60000) * 4, 200000);
			for (uint32_t frame = 0; frame < 5000; frame++, std::this_thread::sleep_for(std::chrono::microseconds(100))) {
				streamed_end_frame(true, true);
				const std::unique_lock<std::mutex> lock(g_mutex);
				if (!g_memory) {
					freed++;
					break;
				}
				g_changed.notify_all();
			}
			std::this_thread::sleep_for(std::chrono::microseconds(200));
		}
		printf("memory given back %u of 200 times\n", freed);
		good &= freed == 200;
		streamed_took_later();
	}
	// Another thread is short of memory at any time.
	std::thread([] {
		for (;;) {
			streamed_give_back();
			std::this_thread::sleep_for(std::chrono::milliseconds(3));
		}
	}).detach();
	for (uint32_t round = 0; round < 60000; round++) {
		if (round % 8 == 0)
			streamed_end_frame(round % 20000 == 10000, round / 1000 % 3);
		// The memory may be less, or none.
		g_most = round < 20000 ? 16 << 20 : round < 40000 ? 2 << 20 : 0;
		if (round % 3000 == 0)
			near = next() % WORDS;
		const uint32_t first = (near + next() % (1 << 18)) % WORDS;
		const uint32_t bytes = 4 + next() % (next() % 50 ? 6000 : 900000);
		const uint32_t slot = next() % STREAMED_SLOTS;
		// Asked for ahead of time: what is said to be here must be read right all the same, and mostly it does get here.
		if (round % 40 == 0) {
			const uint32_t ahead = X360_STREAMED_BASE + next() % (WORDS - 60000) * 4;
			bool ready = false;
			for (uint32_t i = 0; i < 100 && !ready; i++) {
				ready = streamed_ready(ahead, 200000);
				if (!ready)
					std::this_thread::sleep_for(std::chrono::microseconds(50));
			}
			came += ready;
			asked += round < 40000;
		}
		// The map comes and goes: what its last visit read is read again. Something left for later comes, if only once the list
		// of what the map starts with is written.
		if (round % 1000 == 990)
			streamed_prepare();
		if (round % 50 == 7) {
			const uint32_t later = X360_STREAMED_BASE + next() % (WORDS - 60000) * 4;
			constexpr uint32_t LONGEST = 50000;
			uint32_t frames = 0;
			for (; frames < LONGEST && streamed_later(later, 200000); frames++) {
				streamed_end_frame(false, true);
				std::this_thread::sleep_for(std::chrono::microseconds(100));
			}
			good &= frames < LONGEST;
			left += frames > 0;
			frames_left += frames;
			if (streamed_took_later() != (frames > 0))
				good = false;
		}
		const uint32_t place = streamed_read(slot, X360_STREAMED_BASE + first * 4, bytes);
		const uint8_t *const read = (const uint8_t *)g_slots[slot].data();
		// 0 is a failure, but also the low half of some addresses here.
		good &= place == (uint32_t)(uintptr_t)read && !memcmp(read, &words[first], bytes);
		streamed_done();
	}
	streamed_log_use();
	printf("%u of %u came before their use\n", came, asked);
	good &= came > asked / 2;
	printf("%u left for later, %.1f frames each\n", left, (double)frames_left / left);
	good &= left > 0;
	// What the map starts with is there for the next time, and only for the same file.
	std::bitset<FILE_BLOCKS_MOST> first, other;
	std::vector<uint32_t> textures, wanted = { 3, 5, 900 };
	{
		const std::unique_lock<std::mutex> lock(g_mutex);
		const bool kept = first_file("rb", first, textures) && first.any() && first_file("wb", other, wanted) &&
			first_file("rb", first, textures) && first.none() && textures == wanted;
		g_file_blocks++;
		const bool refused = !first_file("rb", first, textures);
		g_file_blocks--;
		printf("what it starts with: %s, %s\n", kept ? "kept" : "LOST", refused ? "not another file's" : "ANOTHER FILE'S");
		good &= kept && refused;
	}
	printf("%u reads spoilt\n", g_spoilt);
	good &= g_spoilt > 100;
	remove((std::string(g_name) + ".first").c_str());
	remove((std::string(g_name) + ".sum").c_str());
	remove(g_name);
	puts(good ? "PASS" : "FAIL");
	fflush(stdout);
	// The thread that reads ahead never ends.
	_Exit(!good);
}
