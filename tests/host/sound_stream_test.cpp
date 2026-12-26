// Checks src/platform/sound_stream.cpp on the PC against a sound archive: every group in it, loaded as the game does.
// usage: c++ -std=c++20 -Isrc -Isrc/platform tests/host/sound_stream_test.cpp src/platform/sound_stream.cpp -o T && T FILE.bfsar [PAGE]
#include <sys/mman.h>
#include <unistd.h>

#include <chrono>
#include <cstdarg>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <thread>
#include <vector>

#include "guest_memory.h"
#include "sound_stream.h"
#include "sound_stream_host.h"

// Guest memory where a page without memory can't be read, as on the console.
constexpr uint32_t kBase = 0x20000000, kSize = 128 << 20;
static uint32_t kPage = 4096;
static std::vector<bool> has(kSize / kPage);
uint32_t guest_memory_page(uint32_t) { return kPage; }

static void protect(uint32_t page, bool give)
{
	void *const at = (void *)(uintptr_t)(kBase + page * kPage);
	if (has[page] == give)
		return;
	has[page] = give;
	if (mmap(at, kPage, give ? PROT_READ | PROT_WRITE : PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == MAP_FAILED)
		abort();
}
void guest_heap_commit(uint32_t address, uint32_t bytes)
{
	for (uint32_t page = (address - kBase) / kPage; bytes && page <= (address + bytes - 1 - kBase) / kPage; page++)
		protect(page, true);
}
void guest_memory_take(uint32_t address, uint32_t bytes)
{
	for (uint32_t page = (address - kBase + kPage - 1) / kPage; page < (address + bytes - kBase) / kPage; page++)
		protect(page, false);
}
bool guest_memory_has(uint32_t, uint32_t) { return true; }

void *sound_stream_host_memory(size_t bytes) { return malloc(bytes); }
void sound_stream_host_thread() {}
void sound_stream_host_log(const char *format, ...)
{
	va_list arguments;
	va_start(arguments, format);
	vprintf(format, arguments);
	va_end(arguments);
	putchar('\n');
}

static uint32_t big32(const uint8_t *p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }

int main(int count, char **arguments)
{
	if (count != 2 && count != 3)
		return 2;
	if (count == 3)
		kPage = (uint32_t)atoi(arguments[2]);
	std::ifstream in(arguments[1], std::ios::binary);
	const std::vector<uint8_t> data{ std::istreambuf_iterator<char>(in), {} };
	if (mmap((void *)(uintptr_t)kBase, kSize, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0) ==
		MAP_FAILED)
		return 2;
	FILE *const file = fopen(arguments[1], "rb");
	sound_stream_opened(arguments[1], file);
	uint32_t groups = 0, waves = 0, failed = 0, most = 0;
	for (size_t at = 0; at + 0x40 <= data.size(); at += 32) {
		if (memcmp(&data[at], "FGRP", 4))
			continue;
		const uint32_t size = big32(&data[at + 12]);
		if (size > data.size() - at || size + 0x1000 > kSize)
			continue;
		// Not at a page's start, and with something of the game's on both sides.
		const uint32_t to = kBase + 0x740;
		guest_heap_commit(to - 64, 64);
		guest_heap_commit(to + size, 64);
		memset((void *)(uintptr_t)(to - 64), 0x5A, 64);
		memset((void *)(uintptr_t)(to + size), 0x5A, 64);
		size_t read = 0;
		fseek(file, (long)at, SEEK_SET);
		if (!sound_stream_read(file, to, size, &read) || read != size || ftell(file) != (long)(at + size)) {
			printf("FAIL: the group at 0x%zX wasn't read\n", at);
			failed++;
			continue;
		}
		groups++;
		uint32_t resident = 0;
		for (uint32_t page = 0; page <= (0x740 + size) / kPage; page++)
			resident += has[page];
		most = std::max(most, resident * (kPage >> 10));
		// Each wave's start, as the game reads it.
		uint32_t bad = 0;
		for (uint32_t i = 0; i + 320 <= size; i += 32)
			if (!memcmp(&data[at + i], "FWAV\xFE\xFF", 6)) {
				sound_stream_wave(to + i);
				waves++;
				const uint32_t length = std::min(320u, big32(&data[at + i + 12]));
				bad += memcmp((void *)(uintptr_t)(to + i), &data[at + i], length) != 0;
			}
		// Each byte, as the mixer reads it: a stretch at a time, once it is ready.
		SoundWindow window;
		for (uint32_t i = 0; i < size; i += 4000) {
			const uint32_t end = std::min(i + 4000, size);
			sound_stream_frame();
			while (!sound_stream_ready(to + i, end - i)) {
				std::this_thread::sleep_for(std::chrono::microseconds(20));
				sound_stream_frame();
			}
			sound_stream_prefetch(to + i + 16384);
			for (uint32_t j = i; j < end; j++)
				bad += sound_stream_byte(window, to + j) != data[at + j];
		}
		for (uint32_t i = 0; i < 64; i++)
			bad += *(uint8_t *)(uintptr_t)(to - 64 + i) != 0x5A || *(uint8_t *)(uintptr_t)(to + size + i) != 0x5A;
		if (bad)
			printf("FAIL: %u wrong in the group at 0x%zX\n", bad, at);
		failed += bad != 0;
	}
	const SoundStreamCounts counts = sound_stream_counts();
	printf("%s: %u groups, %u waves, at most %u KB of one in memory, %u blocks read, %u failed\n",
		failed || !groups || counts.failed ? "FAIL" : "PASS", groups, waves, most, counts.blocks_read, counts.failed);
	fflush(stdout);
	_exit(failed || !groups || counts.failed);
}
