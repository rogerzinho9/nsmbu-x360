// What streamed_data.cpp needs of the machine it runs on, so that a test can run it on the PC.
#ifndef X360_RENDER_STREAMED_DATA_HOST_H
#define X360_RENDER_STREAMED_DATA_HOST_H

#include <cstdint>

const char *streamed_host_file();
// NULL when there is none to spare.
void *streamed_host_memory(uint32_t bytes);
void streamed_host_free(void *memory);
// The calling thread is the one that reads ahead.
void streamed_host_thread();
void streamed_host_sleep(uint32_t ms);
void streamed_host_log(const char *format, ...);

#endif
