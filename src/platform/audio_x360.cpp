// Replaces nsmbu-recomp/runtime/src/audio/audio_out.cpp: the runtime's mixer on the console's audio.
#include "audio/audio_out.h"

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <thread>

#include "audio_ring.h"
#include "sound_stream.h"
#include "x360_threads.h"
#include "xsdk/audio.h"
#include "xsdk/log.h"

namespace audio {
namespace {

constexpr int kTargetFrames = kRate * 40 / 1000;
constexpr uint32_t kSlotTimeoutMs = 1000;

AudioRing g_ring;
std::atomic<bool> g_started{ false };
std::atomic<bool> g_playing{ false };
std::atomic<bool> g_flush{ false };
std::atomic<bool> g_muted{ false };
std::atomic<float> g_volume{ 1.0f };
std::atomic<int> g_source{ OutputSelect::kAuto };
// 32 bits: the console's GCC makes 64-bit counters lock-free too, but these are read apart anyway.
std::atomic<uint32_t> g_underrun{ 0 }, g_dropped{ 0 };

void feed()
{
	x360_place_thread(X360_HARDWARE_AUDIO);
	for (;;) {
		float *frame;
		const NTSTATUS status = xsdk_audio_next_frame(kSlotTimeoutMs, &frame);
		if (status == STATUS_IO_TIMEOUT)
			continue;
		if (!NT_SUCCESS(status)) {
			xsdk_log_write("audio: xsdk_audio_next_frame failed: 0x%08X", (unsigned)status);
			g_playing = false;
			return;
		}
		if (g_flush.exchange(false))
			g_ring.read = __atomic_load_n(&g_ring.written, __ATOMIC_ACQUIRE);
		const uint32_t taken = audio_ring_read(&g_ring, frame, XSDK_AUDIO_FRAME_SAMPLES, XSDK_AUDIO_CHANNELS,
			g_muted ? 0.0f : g_volume.load());
		g_underrun += XSDK_AUDIO_FRAME_SAMPLES - taken;
		xsdk_audio_queue_frame();
	}
}

}

void init()
{
	if (g_started.exchange(true))
		return;
	const NTSTATUS status = xsdk_audio_open(0);
	if (!NT_SUCCESS(status)) {
		xsdk_log_write("audio: xsdk_audio_open failed: 0x%08X", (unsigned)status);
		return;
	}
	g_playing = true;
	std::thread(feed).detach();
}

// Every so often, how loud what the game made was at most, of 32768: 0 is a game that makes no sound, not an output fault.
static void log_level(const int16_t *stereo, int frames)
{
	constexpr int kLogFrames = kRate * 10;
	static int peak, counted;
	for (int i = 0; i < frames * 2; i++)
		peak = std::max(peak, std::abs((int)stereo[i]));
	if ((counted += frames) < kLogFrames)
		return;
	xsdk_log_write("audio: peak %d, %d frames queued, %u missing and %u dropped so far%s", peak, buffered_frames(),
		(unsigned)g_underrun, (unsigned)g_dropped, g_playing ? "" : ", no output");
	const SoundStreamCounts counts = sound_stream_counts();
	xsdk_log_write("audio: %u blocks of sounds read, %u with nothing, waited for %u times", (unsigned)counts.blocks_read,
		(unsigned)counts.failed, (unsigned)counts.late);
	peak = counted = 0;
}

void push(const int16_t *stereo, int frames)
{
	log_level(stereo, frames);
	if (g_playing && frames > 0 && !audio_ring_write(&g_ring, stereo, (uint32_t)frames))
		g_dropped += (uint32_t)frames;
}

// The runtime paces its mixer by this, so without a device it has to look on target.
int buffered_frames() { return g_playing ? (int)audio_ring_queued(&g_ring) : kTargetFrames; }
int target_frames() { return kTargetFrames; }
void flush() { g_flush = true; }
void stats(uint64_t &underrun, uint64_t &dropped)
{
	underrun = g_underrun;
	dropped = g_dropped;
}

bool muted() { return g_muted; }
void set_muted(bool on) { g_muted = on; }
bool toggle_muted()
{
	g_muted = !g_muted;
	return true;
}
bool mute_env_override() { return false; }
float volume() { return g_volume; }
void set_volume(float value) { g_volume = value >= 0.0f ? (value < 1.0f ? value : 1.0f) : 0.0f; }
bool volume_env_override() { return false; }

OutputSelect::Source output_source() { return (OutputSelect::Source)g_source.load(); }
void set_output_source(OutputSelect::Source source) { g_source = source; }
bool output_env_override() { return false; }
const char *output_source_id(OutputSelect::Source source)
{
	return source == OutputSelect::kTv ? "tv" : source == OutputSelect::kGamePad ? "gamepad" : "auto";
}
const char *output_source_label(OutputSelect::Source source)
{
	return source == OutputSelect::kTv ? "TV" : source == OutputSelect::kGamePad ? "GamePad" : "Auto (Off-TV Play)";
}

}
