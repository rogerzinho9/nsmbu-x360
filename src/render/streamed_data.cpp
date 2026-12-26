#include "streamed_data.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <vector>

#include "core/runtime.h"
#include "debug_panel.h"

namespace {

// Words, so that they are aligned as the guest's are.
std::vector<uint64_t> g_slots[STREAMED_SLOTS];
FILE *g_file;
bool g_opened;
uint32_t g_reads, g_bytes, g_held_most;

}

uint32_t streamed_read(uint32_t slot, uint32_t address, uint32_t bytes)
{
	const DebugTimer timer(g_debug_reads);
	if (!g_opened) {
		g_opened = true;
		g_file = fopen(X360_STREAMED_FILE, "rb");
		if (!g_file)
			LOG("FAIL: [x360] %s isn't there: the world map has no picture", X360_STREAMED_FILE);
	}
	if (!g_file || !bytes || fseek(g_file, (long)(address - X360_STREAMED_BASE), SEEK_SET))
		return 0;
	std::vector<uint64_t> &words = g_slots[slot];
	// One more, as some reads take whole words around the end.
	words.assign(bytes / 8 + 2, 0);
	g_reads++;
	g_bytes += (uint32_t)fread(words.data(), 1, bytes, g_file);
	return (uint32_t)(uintptr_t)words.data();
}

void streamed_done()
{
	constexpr size_t KEPT_WORDS = (64 << 10) / sizeof(uint64_t);
	size_t held = 0;
	for (const std::vector<uint64_t> &words : g_slots)
		held += words.capacity() * sizeof(uint64_t);
	g_held_most = std::max(g_held_most, (uint32_t)held);
	for (std::vector<uint64_t> &words : g_slots)
		if (words.capacity() > KEPT_WORDS)
			std::vector<uint64_t>().swap(words);
}

void streamed_log_use()
{
	if (g_reads)
		LOG("[x360] world map: %u reads, %u KB; %u KB held at most", g_reads, g_bytes >> 10, g_held_most >> 10);
	g_reads = g_bytes = 0;
}
