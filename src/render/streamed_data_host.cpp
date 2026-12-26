#include "streamed_data_host.h"

#include <cstdarg>
#include <cstdio>

#include "x360_streamed_data.h"
#include "x360_threads.h"
#include "xsdk/kernel.h"
#include "xsdk/log.h"
#include "xsdk/thread.h"

const char *streamed_host_file() { return X360_STREAMED_FILE; }

// Not from malloc: addresses below MEM2 are few.
void *streamed_host_memory(uint32_t bytes)
{
	// What the map's draws keep, and the game, need some of what is left.
	constexpr uint32_t PAGE_BYTES = 4096, SPARE_BYTES = 24 << 20;
	MM_QUERY_STATISTICS_RESULT statistics = { .size = sizeof statistics };
	if (!NT_SUCCESS(MmQueryStatistics(&statistics)) || statistics.title.available_pages < (bytes + SPARE_BYTES) / PAGE_BYTES)
		return nullptr;
	return MmAllocatePhysicalMemoryEx(0, bytes, PAGE_READWRITE, 0, UINT32_MAX, 0);
}

void streamed_host_free(void *memory) { MmFreePhysicalMemory(0, memory); }
void streamed_host_thread() { x360_place_thread(X360_HARDWARE_AUDIO); }
void streamed_host_sleep(uint32_t ms) { xsdk_thread_sleep(ms); }

void streamed_host_log(const char *format, ...)
{
	char line[256];
	va_list arguments;
	va_start(arguments, format);
	vsnprintf(line, sizeof line, format, arguments);
	va_end(arguments);
	xsdk_log_write("%s", line);
}
