// The picture's own measures over it: frames a second, milliseconds, and what the renderer and the memory hold. It isn't
// shown until both sticks are pressed; pressing them again leaves one line of it, and once more, none.
#ifndef X360_DEBUG_PANEL_H
#define X360_DEBUG_PANEL_H

#include <atomic>
#include <cstdint>

// What the renderer did since it started; the panel shows the difference between two moments.
struct DebugCounts {
	uint32_t draws, kept, passes, vertices, constants, instances;
};
extern DebugCounts g_debug_counts;
// Nanoseconds the render thread spent with nothing to do until the game sent more (tools/stage.py adds to it).
extern uint64_t g_debug_waited_for_game;

// Where the renderer's time goes, in timebase ticks. A stage takes what passed since the one before it ended.
enum DebugStage {
	STAGE_COMMANDS,
	// The vertices' attributes, which shaders, and what is told by them.
	STAGE_ATTRIBUTES,
	STAGE_SHADERS,
	STAGE_LIGHTS,
	STAGE_INDICES,
	STAGE_TEXTURES,
	STAGE_TARGETS,
	STAGE_VERTICES,
	// The states and shaders, the constants, and the draw itself.
	STAGE_STATES,
	STAGE_CONSTANTS,
	STAGE_DRAW,
	STAGE_SHOW,
	STAGE_COUNT
};
extern uint64_t g_debug_stages[STAGE_COUNT], g_debug_stage_began;
// Parts of the stages: waiting for the GPU, and for the disk.
extern uint64_t g_debug_gpu_waits, g_debug_reads;

inline uint64_t debug_ticks() { return __builtin_ppc_get_timebase(); }

inline void debug_stage(DebugStage stage)
{
	const uint64_t now = debug_ticks();
	g_debug_stages[stage] += now - g_debug_stage_began;
	g_debug_stage_began = now;
}

// Adds the time till the end of the block.
struct DebugTimer {
	uint64_t &total;
	uint64_t began = debug_ticks();
	explicit DebugTimer(uint64_t &to) : total(to) {}
	~DebugTimer() { total += debug_ticks() - began; }
};

// Once the GPU is open. Without memory for the font there is no panel.
void debug_panel_open();
// Over the finished picture, before it is resolved; true if it drew, and so changed the GPU's state.
bool debug_panel_draw();
// After the frame was shown: how long showing it took, waiting for the GPU included.
void debug_panel_end_frame(uint64_t present_nanoseconds);

#endif
