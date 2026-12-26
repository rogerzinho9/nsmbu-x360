// The queue between the game's mixer and the console's audio: 48 kHz stereo in, xsdk's 6-channel frames out.
#ifndef X360_AUDIO_RING_H
#define X360_AUDIO_RING_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum { AUDIO_RING_FRAMES = 1 << 14 };

// One thread writes and one reads. The positions only grow, wrapping at 2^32.
typedef struct {
	int16_t samples[AUDIO_RING_FRAMES * 2];
	uint32_t written;
	uint32_t read;
} AudioRing;

uint32_t audio_ring_queued(const AudioRing *ring);
// Queues all the frames, or none if they don't fit; returns how many.
uint32_t audio_ring_write(AudioRing *ring, const int16_t *stereo, uint32_t frames);
// Fills a frame of channel after channel floats, front left and right from the queue and the rest silent, padding with
// silence. Returns how many samples a channel came from the queue.
uint32_t audio_ring_read(AudioRing *ring, float *output, uint32_t samples, uint32_t channels, float gain);

#ifdef __cplusplus
}
#endif

#endif
