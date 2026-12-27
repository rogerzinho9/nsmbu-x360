// Runs src/platform/file_reads.cpp on the PC over files made here: what is read must be the file's, wherever the game
// goes in it. usage: c++ -std=c++20 -Isrc/render -I../../tools/xsdk/include -fsanitize=thread
// -Isrc tests/host/file_reads_test.cpp -x c++ src/yaz0.c -lpthread -o T && T FOLDER
#include <csignal>
#include <cstdarg>
#include <cstdlib>
#include <vector>

#include <sys/mman.h>

#include "../../src/platform/file_reads.cpp"
#include "yaz0.h"

static bool g_memory_left = true;
static int g_blocks;

void *streamed_host_memory(uint32_t bytes) { return g_memory_left ? (g_blocks++, malloc(bytes)) : nullptr; }
void streamed_host_free(void *memory)
{
	g_blocks -= memory != nullptr;
	free(memory);
}
void streamed_host_thread() {}
extern "C" void xsdk_log_write(const char *, ...) {}

// Pages the kernel can't write to till the program has, as the console's.
static uint8_t *g_closed;
constexpr size_t CLOSED = 1 << 20;
static void open_page(int, siginfo_t *info, void *)
{
	uint8_t *const at = (uint8_t *)((uintptr_t)info->si_addr & ~(uintptr_t)4095);
	if (at < g_closed || at >= g_closed + CLOSED || mprotect(at, 4096, PROT_READ | PROT_WRITE))
		_Exit(3);
}

static int g_waits;
#ifdef __SANITIZE_THREAD__
// The unpacker may never catch up with the disk.
constexpr bool SLOW = true;
#else
constexpr bool SLOW = false;
#endif
uint32_t yaz0_ready(const uint8_t *in, uint32_t bytes)
{
	if (const uint32_t there = file_reads_ready(in, bytes, false))
		return there;
	g_waits++;
	return file_reads_ready(in, bytes, true);
}

// An archive unpacked while its end is still being read, as the game does it, and one that is closed instead.
static bool packed(const std::string &name)
{
	for (int round = 0; round < 60; round++) {
		std::vector<uint8_t> plain((300u << 10) + rand() % (3u << 20)), file(16);
		for (uint8_t &byte : plain)
			byte = (uint8_t)rand();
		memcpy(file.data(), "Yaz0", 4);
		for (int i = 0; i < 4; i++)
			file[4 + i] = (uint8_t)(plain.size() >> (24 - 8 * i));
		for (size_t i = 0; i < plain.size(); i++) {
			if (!(i % 8))
				file.push_back(0xFF);
			file.push_back(plain[i]);
		}
		std::FILE *const made = fopen(name.c_str(), "wb");
		if (!made || fwrite(file.data(), 1, file.size(), made) != file.size() || fclose(made))
			return false;
		std::FILE *const opened = fopen(name.c_str(), "rb");
		file_reads_whole(opened);
		// Read with more room than it takes, with less, and exactly.
		const size_t room = round % 3 == 0 ? file.size() + 5000 : round % 3 == 1 ? file.size() - 4000 : file.size();
		std::vector<uint8_t> in(room), out(plain.size() + 400);
		const size_t read = file_reads_read(in.data(), room, opened);
		if (read != std::min(room, file.size()) || (size_t)ftell(opened) != read)
			return false;
		if (round % 5 == 4) {
			file_reads_closing(opened, name);
			fclose(opened);
			if (memcmp(in.data(), file.data(), read))
				return false;
			continue;
		}
		if (round % 3 != 1 && round % 2) {
			if (yaz0_unpack_whole(out.data(), in.data()) != plain.size())
				return false;
		} else {
			Yaz0 state = {};
			state.out = out.data();
			state.left = (int32_t)plain.size();
			int32_t left = yaz0_unpack(&state, in.data() + 16, (uint32_t)read - 16);
			if (read < file.size()) {
				std::vector<uint8_t> end(file.size() - read);
				if (left <= 0 || file_reads_read(end.data(), end.size(), opened) != end.size())
					return false;
				left = yaz0_unpack(&state, end.data(), (uint32_t)end.size());
			}
			if (left)
				return false;
		}
		if (memcmp(out.data(), plain.data(), plain.size()))
			return false;
		file_reads_closing(opened, name);
		fclose(opened);
	}
	remove(name.c_str());
	return true;
}

int main(int count, char **arguments)
{
	if (count < 2)
		return 2;
	constexpr int FILES = 3, ROUNDS = 6000;
	std::vector<uint8_t> whole[FILES];
	std::FILE *files[FILES];
	std::string names[FILES];
	srand(1);
	for (int i = 0; i < FILES; i++) {
		names[i] = std::string(arguments[1]) + "/reads" + std::to_string(i);
		whole[i].resize((3u << 20) + (i == 1 ? 0 : rand() % 70000));
		for (uint8_t &byte : whole[i])
			byte = (uint8_t)rand();
		std::FILE *const made = fopen(names[i].c_str(), "wb");
		if (!made || fwrite(whole[i].data(), 1, whole[i].size(), made) != whole[i].size() || fclose(made))
			return 2;
		file_reads_whole(files[i] = fopen(names[i].c_str(), "rb"));
	}
	const uint32_t sizes[] = { 1 << 20, 1 << 20, 1 << 20, 512 << 10, 300000, 4096, 16, 2 << 20 };
	std::vector<uint8_t> to(2 << 20);
	uint32_t ahead = 0;
	for (int round = 0; round < ROUNDS; round++) {
		g_memory_left = rand() % 8;
		const int i = rand() % 4 ? round / 40 % FILES : rand() % FILES;
		if (rand() % 6 == 0)
			fseek(files[i], rand() % 3 ? 0 : rand() % (long)whole[i].size(), SEEK_SET);
		const size_t at = (size_t)ftell(files[i]), size = sizes[rand() % 8];
		const size_t left = at < whole[i].size() ? whole[i].size() - at : 0, wanted = std::min(size, left);
		const size_t read = file_reads_read(to.data(), size, files[i]);
		if (read != wanted || memcmp(to.data(), whole[i].data() + at, read) || (size_t)ftell(files[i]) != at + read) {
			printf("FAIL: round %d, %zu at %zu of %zu: %zu\n", round, size, at, whole[i].size(), read);
			fflush(stdout);
			_Exit(1);
		}
		if (rand() % 30 == 0) {
			if (Open *const open = find(files[i]))
				ahead += open->reads.ahead;
			file_reads_closing(files[i], names[i]);
			fclose(files[i]);
			file_reads_whole(files[i] = fopen(names[i].c_str(), "rb"));
		}
	}
	if (!packed(std::string(arguments[1]) + "/packed") || !(g_waits || SLOW)) {
		printf("FAIL: an archive unpacked while it is read, %d waits\n", g_waits);
		fflush(stdout);
		_Exit(1);
	}
	g_closed = (uint8_t *)mmap(nullptr, CLOSED, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	struct sigaction action = {};
	action.sa_sigaction = open_page;
	action.sa_flags = SA_SIGINFO | SA_NODEFER;
	sigaction(SIGSEGV, &action, nullptr);
	for (const size_t size : { CLOSED, (size_t)5000 }) {
		mprotect(g_closed, CLOSED, PROT_NONE);
		fseek(files[1], 4321, SEEK_SET);
		if (file_reads_read(g_closed, size, files[1]) != size || memcmp(g_closed, whole[1].data() + 4321, size) ||
			ftell(files[1]) != 4321 + (long)size) {
			printf("FAIL: %zu bytes to pages without memory\n", size);
			fflush(stdout);
			_Exit(1);
		}
	}
	for (int i = 0; i < FILES; i++) {
		file_reads_closing(files[i], names[i]);
		fclose(files[i]);
		remove(names[i].c_str());
	}
	printf("%s: file reads, %d of them, %u ahead, %d blocks left\n", ahead > 100 && !g_blocks ? "PASS" : "FAIL", ROUNDS, ahead, g_blocks);
	// The thread that reads ahead never ends, and exit would wait for what it waits on.
	fflush(stdout);
	_Exit(ahead <= 100 || g_blocks);
}
