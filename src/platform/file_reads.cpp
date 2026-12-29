#include "file_reads.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <thread>

#include <sys/stat.h>
#include <unistd.h>

#include "streamed_data_host.h"
#include "x360_prefetch.h"
#include "xsdk/log.h"

namespace {

struct Reads {
	uint32_t count = 0, bytes = 0, ahead = 0;
	uint64_t us = 0;

	void add(uint32_t size, uint64_t taken)
	{
		count++;
		bytes += size;
		us += taken;
	}
};

struct Open {
	std::FILE *file = nullptr;
	Reads reads;
	uint64_t began = 0;
};

constexpr uint32_t kOpenMost = 32, kLoggedBytes = 512 << 10;

uint64_t now_us()
{
	using namespace std::chrono;
	return (uint64_t)duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count();
}

std::mutex g_mutex;
Open g_open[kOpenMost];
Reads g_all;

// What follows the last large read. One file's at a time: the game loads one after the other.
constexpr uint32_t kAheadLeast = 256 << 10, kAheadMost = 1 << 20;
struct Ahead {
	std::FILE *file = nullptr;
	uint8_t *memory = nullptr;
	long position = 0;
	uint32_t bytes = 0, got = 0;
	bool wanted = false, reading = false;
};
std::mutex g_ahead_mutex;
std::condition_variable g_ahead_changed;
Ahead g_ahead;

void read_ahead()
{
	streamed_host_thread();
	std::unique_lock<std::mutex> lock(g_ahead_mutex);
	for (;;) {
		g_ahead_changed.wait(lock, [] { return g_ahead.wanted; });
		g_ahead.wanted = false;
		g_ahead.reading = true;
		const Ahead now = g_ahead;
		lock.unlock();
		// Not through the FILE, whose position is the game's.
		const ssize_t got = pread(fileno(now.file), now.memory, now.bytes, now.position);
		// Lines the CPU has from before aren't what the disk wrote (streamed_data.cpp, load).
		x360_flush_cache(now.memory, now.bytes);
		lock.lock();
		g_ahead.got = got > 0 ? (uint32_t)got : 0;
		g_ahead.reading = false;
		g_ahead_changed.notify_all();
	}
}

void wait_for_it(std::unique_lock<std::mutex> &lock)
{
	g_ahead_changed.wait(lock, [] { return !g_ahead.wanted && !g_ahead.reading; });
}

// The bytes at the file's position, if they were read ahead.
bool take_ahead(void *to, size_t bytes, std::FILE *file, long position, size_t &read)
{
	std::unique_lock<std::mutex> lock(g_ahead_mutex);
	if (g_ahead.file != file || g_ahead.position != position || !g_ahead.bytes)
		return false;
	wait_for_it(lock);
	// Less than was asked for is the end of the file, or a failure for a read of the game's own to meet.
	if (bytes > g_ahead.got && (g_ahead.got == g_ahead.bytes || !g_ahead.got))
		return false;
	read = std::min<size_t>(bytes, g_ahead.got);
	memcpy(to, g_ahead.memory, read);
	g_ahead.bytes = 0;
	return fseek(file, position + (long)read, SEEK_SET) == 0;
}

void start_ahead(size_t bytes, std::FILE *file, long position)
{
	static bool started;
	std::unique_lock<std::mutex> lock(g_ahead_mutex);
	if (g_ahead.file && g_ahead.file != file)
		return;
	wait_for_it(lock);
	if (!g_ahead.memory && !(g_ahead.memory = (uint8_t *)streamed_host_memory(kAheadMost)))
		return;
	g_ahead.file = file;
	g_ahead.position = position;
	g_ahead.bytes = (uint32_t)bytes;
	g_ahead.got = 0;
	g_ahead.wanted = true;
	if (!started)
		std::thread(read_ahead).detach();
	started = true;
	g_ahead_changed.notify_all();
}

// The kernel fails a read into pages that are still without memory. The title's own write gets them some.
size_t read_through(void *to, size_t bytes, std::FILE *file, long position)
{
	uint8_t piece[4096];
	size_t done = 0;
	clearerr(file);
	if (fseek(file, position, SEEK_SET) != 0)
		return 0;
	while (done < bytes) {
		const size_t got = fread(piece, 1, std::min(sizeof piece, bytes - done), file);
		memcpy((uint8_t *)to + done, piece, got);
		done += got;
		if (got < sizeof piece)
			break;
	}
	static bool logged;
	if (!logged)
		xsdk_log_write("[x360] a read of %u KB at %p didn't go straight there: %u KB in pieces", (unsigned)(bytes >> 10), to,
			(unsigned)(done >> 10));
	logged = true;
	return done;
}

void end_ahead(std::FILE *file)
{
	std::unique_lock<std::mutex> lock(g_ahead_mutex);
	if (g_ahead.file != file)
		return;
	wait_for_it(lock);
	if (g_ahead.memory) {
		x360_flush_cache(g_ahead.memory, kAheadMost);
		streamed_host_free(g_ahead.memory);
	}
	g_ahead = {};
}

// A packed archive read whole: the game has it back with only its beginning there, and the rest comes while that is
// unpacked, which waits for it (file_reads_ready).
constexpr uint32_t kFirstBytes = 64 << 10, kRestLeast = 256 << 10, kPieceBytes = 256 << 10;
struct Rest {
	std::FILE *file = nullptr;
	int descriptor = -1;
	uint8_t *to = nullptr;
	uint32_t position = 0, bytes = 0, got = 0;
	bool wanted = false, busy = false;
};
std::mutex g_rest_mutex;
std::condition_variable g_rest_changed;
Rest g_rest;
// Those of g_rest, to be told without the lock that there is nothing to wait for.
std::atomic<const uint8_t *> g_rest_from{nullptr}, g_rest_end{nullptr};

void read_piece(const Rest &rest, uint32_t at, uint32_t bytes)
{
	uint32_t done = 0;
	while (done < bytes) {
		const ssize_t got = pread(rest.descriptor, rest.to + at + done, bytes - done, rest.position + at + done);
		if (got <= 0)
			break;
		done += (uint32_t)got;
	}
	// What unpacks the piece before asks for lines ahead, past its end: they are from before the disk wrote these.
	x360_flush_cache(rest.to + at, bytes);
	// As in read_through.
	uint8_t piece[4096];
	while (done < bytes) {
		const ssize_t got = pread(rest.descriptor, piece, std::min<uint32_t>(sizeof piece, bytes - done), rest.position + at + done);
		if (got <= 0) {
			// It was there a moment ago, so the disk is gone. Zeros end in an error of the unpacker's.
			xsdk_log_write("[x360] the rest of a file can't be read: %u KB left", (unsigned)((rest.bytes - at - done) >> 10));
			memset(rest.to + at + done, 0, bytes - done);
			return;
		}
		memcpy(rest.to + at + done, piece, (size_t)got);
		done += (uint32_t)got;
	}
}

void read_rests()
{
	streamed_host_thread();
	std::unique_lock<std::mutex> lock(g_rest_mutex);
	for (;;) {
		g_rest_changed.wait(lock, [] { return g_rest.wanted; });
		g_rest.wanted = false;
		const Rest now = g_rest;
		for (uint32_t at = 0; at < now.bytes;) {
			const uint32_t piece = std::min(kPieceBytes, now.bytes - at);
			lock.unlock();
			read_piece(now, at, piece);
			lock.lock();
			g_rest.got = at += piece;
			g_rest_changed.notify_all();
		}
		g_rest.busy = false;
		g_rest_from = g_rest_end = nullptr;
		g_rest_changed.notify_all();
	}
}

void wait_for_rest(std::FILE *file)
{
	std::unique_lock<std::mutex> lock(g_rest_mutex);
	g_rest_changed.wait(lock, [=] { return !g_rest.busy || (file && g_rest.file != file); });
}

// Reads the beginning, and leaves the rest to come. False if this isn't such a read: nothing was read then.
bool read_beginning(uint8_t *to, size_t bytes, std::FILE *file, long position, size_t &read)
{
	if (position != 0 || bytes < kRestLeast)
		return false;
	struct stat about;
	if (fstat(fileno(file), &about) != 0 || about.st_size < (off_t)kRestLeast || about.st_size > INT32_MAX)
		return false;
	const uint32_t whole = (uint32_t)std::min<uint64_t>(bytes, (uint64_t)about.st_size);
	if (whole < kRestLeast)
		return false;
	wait_for_rest(nullptr);
	if (pread(fileno(file), to, kFirstBytes, 0) != (ssize_t)kFirstBytes || memcmp(to, "Yaz0", 4) != 0 ||
		fseek(file, (long)whole, SEEK_SET) != 0) {
		(void)fseek(file, 0, SEEK_SET);
		return false;
	}
	static bool started;
	const std::lock_guard<std::mutex> lock(g_rest_mutex);
	g_rest = { file, fileno(file), to + kFirstBytes, kFirstBytes, whole - kFirstBytes, 0, true, true };
	g_rest_from = g_rest.to;
	g_rest_end = to + whole;
	if (!started)
		std::thread(read_rests).detach();
	started = true;
	g_rest_changed.notify_all();
	read = whole;
	return true;
}

Open *find(std::FILE *file)
{
	Open *const found = std::find_if(g_open, g_open + kOpenMost, [=](const Open &open) { return open.file == file; });
	return found == g_open + kOpenMost ? nullptr : found;
}

}

void file_reads_slow(const char *what, size_t bytes, uint64_t us)
{
	// Slower than a disk that turns ever is; the first many only.
	constexpr uint64_t kSlow = 300'000;
	constexpr uint32_t kLoggedMost = 40;
	static std::atomic<uint32_t> logged;
	if (us >= kSlow && us / 1000 > bytes / 8192 && logged++ < kLoggedMost)
		xsdk_log_write("[x360] slow disk: %u KB of %s took %u ms", (unsigned)(bytes >> 10), what, (unsigned)(us / 1000));
}

uint32_t file_reads_ready(const void *from, uint32_t bytes, bool wait)
{
	const uint8_t *const at = (const uint8_t *)from;
	const uint8_t *const first = g_rest_from, *const end = g_rest_end;
	if (!first || !end || at >= end || at + bytes <= first)
		return bytes;
	std::unique_lock<std::mutex> lock(g_rest_mutex);
	const auto there = [&]() -> uint32_t {
		const uint8_t *const last = g_rest.to + g_rest.got;
		if (!g_rest.busy || at + bytes <= last)
			return bytes;
		return at < last ? (uint32_t)(last - at) : 0;
	};
	if (wait)
		g_rest_changed.wait(lock, [&] { return there() != 0; });
	return there();
}

void file_reads_whole(std::FILE *file)
{
	if (file)
		setvbuf(file, nullptr, _IONBF, 0);
}

size_t file_reads_read(void *to, size_t bytes, std::FILE *file)
{
	const uint64_t began = now_us();
	// The game asks for all its buffer takes. fread goes back for what a file doesn't have, and to be told that it is over
	// took 300 ms on the emulator, more than the file.
	const long start = ftell(file);
	struct stat about;
	if (start >= 0 && fstat(fileno(file), &about) == 0 && S_ISREG(about.st_mode))
		bytes = std::min<uint64_t>(bytes, about.st_size > start ? (uint64_t)(about.st_size - start) : 0);
	if (!bytes)
		return 0;
	const bool large = bytes >= kAheadLeast && bytes <= kAheadMost;
	// What this file has still to come takes the disk's head anyway.
	wait_for_rest(file);
	const long position = ftell(file);
	size_t read = 0;
	const bool begun = read_beginning((uint8_t *)to, bytes, file, position, read);
	const bool ahead = !begun && large && take_ahead(to, bytes, file, position, read);
	if (!begun && !ahead) {
		if (large)
			(void)fseek(file, position, SEEK_SET);
		read = fread(to, 1, bytes, file);
		x360_flush_cache(to, bytes);
		if (read < bytes && ferror(file))
			read = read_through(to, bytes, file, position);
	}
	if (!begun && large && read == bytes)
		start_ahead(bytes, file, position + (long)read);
	const uint64_t taken = now_us() - began;
	file_reads_slow("a file of the game", read, taken);
	const std::lock_guard<std::mutex> lock(g_mutex);
	g_all.add((uint32_t)read, taken);
	Open *open = find(file);
	if (!open && (open = find(nullptr)))
		*open = { file, {}, began };
	if (open) {
		open->reads.add((uint32_t)read, taken);
		open->reads.ahead += ahead;
	}
	return read;
}

void file_reads_closing(std::FILE *file, const std::string &name)
{
	wait_for_rest(file);
	end_ahead(file);
	Open closed;
	{
		const std::lock_guard<std::mutex> lock(g_mutex);
		Open *const open = find(file);
		if (!open)
			return;
		closed = *open;
		*open = {};
	}
	if (closed.reads.bytes >= kLoggedBytes)
		xsdk_log_write("[x360] file %s: %u KB in %u reads, %u of them ahead, %u ms of the %u it was open", name.c_str(),
			(unsigned)(closed.reads.bytes >> 10), (unsigned)closed.reads.count, (unsigned)closed.reads.ahead,
			(unsigned)(closed.reads.us / 1000),
			(unsigned)((now_us() - closed.began) / 1000));
}

void file_reads_log_use()
{
	Reads all;
	{
		const std::lock_guard<std::mutex> lock(g_mutex);
		all = g_all;
		g_all = {};
	}
	if (all.count)
		xsdk_log_write("[x360] files: %u KB in %u reads, %u ms", (unsigned)(all.bytes >> 10), (unsigned)all.count,
			(unsigned)(all.us / 1000));
}
