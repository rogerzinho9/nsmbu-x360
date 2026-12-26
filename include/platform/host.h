// Replaces nsmbu-recomp/runtime/src/platform/host.h for the Xbox 360: the same functions, on xsdk.
#pragma once

#include <pthread.h>
#include <sys/mman.h>
#include <unistd.h>

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "core/env.h"
#include "platform/filesystem.h"
#include "xsdk/thread.h"

namespace host {

inline void with_autorelease_pool(void (*fn)()) { fn(); }
inline void with_autorelease_pool(void (*fn)(void *), void *context) { fn(context); }
template <class Fn> void with_autorelease_pool(Fn &&fn) { std::forward<Fn>(fn)(); }

inline thread_local std::string thread_label;
inline void set_thread_name(const char *name) { thread_label = name; }
inline void get_thread_name(char *out, size_t size)
{
	if (size)
		snprintf(out, size, "%s", thread_label.empty() ? "host" : thread_label.c_str());
}

inline void boost_thread_priority()
{
	if (!env::NO_QOS())
		(void)xsdk_thread_set_priority(XSDK_CURRENT_THREAD, 1, nullptr);
}

// Titles load at a fixed address (xsdk:src/xsdk.ld).
inline uintptr_t executable_base() { return 0x82000000; }
inline std::string executable_path() { return "game:\\nsmbu.xex"; }
inline std::string exe_dir() { return "game:"; }
inline size_t page_size() { return 4096; }

// Nothing here says which pages were touched, so all count as touched.
inline bool memory_touched(void *, size_t) { return true; }
inline bool memory_resident_supported() { return false; }
inline int memory_resident(void *, size_t, unsigned char *) { return -1; }

// The kernel's rename doesn't replace a file.
inline bool replace_file(const std::string &from, const std::string &to)
{
	(void)remove(to.c_str());
	return rename(from.c_str(), to.c_str()) == 0;
}

// Settings, saves and logs stay beside the .xex.
inline const std::string &portable_user_dir()
{
	static const std::string dir = "game:/nsmbu";
	return dir;
}
inline bool portable() { return true; }
inline std::string config_dir() { return portable_user_dir(); }
inline std::string log_dir() { return config_dir() + "/logs"; }
inline void ensure_log_dir()
{
	std::error_code error;
	std::filesystem::create_directories(log_dir(), error);
}

}
