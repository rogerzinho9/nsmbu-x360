#include "audio_ring.h"

#include <string.h>

uint32_t audio_ring_queued(const AudioRing *ring)
{
	return __atomic_load_n(&ring->written, __ATOMIC_ACQUIRE) - __atomic_load_n(&ring->read, __ATOMIC_ACQUIRE);
}

uint32_t audio_ring_write(AudioRing *ring, const int16_t *stereo, uint32_t frames)
{
	if (frames > AUDIO_RING_FRAMES - audio_ring_queued(ring))
		return 0;
	const uint32_t written = ring->written;
	for (uint32_t i = 0; i < frames; i++) {
		const uint32_t slot = (written + i) % AUDIO_RING_FRAMES * 2;
		ring->samples[slot] = stereo[i * 2];
		ring->samples[slot + 1] = stereo[i * 2 + 1];
	}
	__atomic_store_n(&ring->written, written + frames, __ATOMIC_RELEASE);
	return frames;
}

uint32_t audio_ring_read(AudioRing *ring, float *output, uint32_t samples, uint32_t channels, float gain)
{
	const uint32_t queued = audio_ring_queued(ring);
	const uint32_t taken = queued < samples ? queued : samples;
	const uint32_t read = ring->read;
	const float scale = gain / 32768.0f;
	memset(output, 0, samples * channels * sizeof *output);
	for (uint32_t i = 0; i < taken; i++) {
		const uint32_t slot = (read + i) % AUDIO_RING_FRAMES * 2;
		output[i] = ring->samples[slot] * scale;
		output[samples + i] = ring->samples[slot + 1] * scale;
	}
	__atomic_store_n(&ring->read, read + taken, __ATOMIC_RELEASE);
	return taken;
}
