// The game's sounds, read from the disc as they play. Its archive, 232 MB, has the music in it too, and the Wii U's game
// loads it by groups, 50 MB and more for a course. Here a group's waves stay in the file: the game gets their addresses,
// without memory behind them, and what it reads itself, the start of each wave's file; the mixer takes the samples from
// here, through a cache.
#ifndef X360_SOUND_STREAM_H
#define X360_SOUND_STREAM_H

#include <stdint.h>

#ifdef __cplusplus
#include <cstddef>
#include <cstdio>
#include <string>

// A file was opened: remembers it if it is the sound archive.
void sound_stream_opened(const std::string &path, std::FILE *file);
// The game reads its archive at the file's position: true if that is done, with the bytes the game is to believe were read
// in *read. False for any other file, which is still to be read.
bool sound_stream_read(std::FILE *file, uint32_t to, size_t bytes, size_t *read);

// The mixer's side, for its one thread.
// What a voice reads its bytes through: those from begin on, this many.
struct SoundWindow {
	const uint8_t *bytes = nullptr;
	uint32_t begin = 0, count = 0, epoch = 0;
};
// A frame of the mixer begins: what it asks for stays until the next.
void sound_stream_frame();
// Whether these bytes can be read now. If not, they are being read from the disc.
bool sound_stream_ready(uint32_t address, uint32_t bytes);
// Has the disc read what is at this address, for later.
void sound_stream_prefetch(uint32_t address);
void sound_stream_window(uint32_t address, SoundWindow *window);
uint32_t sound_stream_epoch();
inline uint8_t sound_stream_byte(SoundWindow &window, uint32_t address)
{
	if (address - window.begin >= window.count || window.epoch != sound_stream_epoch())
		sound_stream_window(address, &window);
	return window.bytes[address - window.begin];
}
struct SoundStreamCounts {
	uint32_t blocks_read, late, failed;
};
SoundStreamCounts sound_stream_counts();

extern "C" {
#endif

// The game looked up a wave's file in a group and will read how it starts. tools/memory_patches.py puts this call there.
void sound_stream_wave(uint32_t wave);

#ifdef __cplusplus
}
#endif

#endif
