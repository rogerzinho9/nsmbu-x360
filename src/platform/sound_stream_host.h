// What sound_stream.cpp needs of the machine it runs on, which its test on the PC replaces (tests/host).
#ifndef X360_SOUND_STREAM_HOST_H
#define X360_SOUND_STREAM_HOST_H

#include <stddef.h>

// The cache's memory, or null.
void *sound_stream_host_memory(size_t bytes);
// Called first on the reader's thread.
void sound_stream_host_thread();
void sound_stream_host_log(const char *format, ...) __attribute__((format(printf, 1, 2)));

#endif
