#include "sound_stream_host.h"

#include <cstdarg>
#include <cstdio>

#include "x360_threads.h"
#include "xsdk/kernel.h"
#include "xsdk/log.h"

void *sound_stream_host_memory(size_t bytes)
{
	// Not from malloc: addresses below MEM2 are few.
	void *const memory = MmAllocatePhysicalMemoryEx(0, (uint32_t)bytes, PAGE_READWRITE, 0, UINT32_MAX, 0);
	if (!memory)
		xsdk_log_write("sound: no memory for the cache, %u KB: the game has no sound", (unsigned)(bytes >> 10));
	return memory;
}

void sound_stream_host_thread() { x360_place_thread(X360_HARDWARE_AUDIO); }

void sound_stream_host_log(const char *format, ...)
{
	char line[256];
	va_list arguments;
	va_start(arguments, format);
	vsnprintf(line, sizeof line, format, arguments);
	va_end(arguments);
	xsdk_log_write("%s", line);
}
