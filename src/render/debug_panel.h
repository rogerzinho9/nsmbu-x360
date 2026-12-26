// The picture's own measures over it: frames a second, milliseconds, and what the renderer and the memory hold. Pressing
// both sticks goes from the whole panel to one line, to none, and back.
#ifndef X360_DEBUG_PANEL_H
#define X360_DEBUG_PANEL_H

#include <atomic>
#include <cstdint>

// What the renderer did since it started; the panel shows the difference between two moments.
struct DebugCounts {
	uint32_t draws, kept, passes, vertices;
};
extern DebugCounts g_debug_counts;
// Nanoseconds the render thread spent with nothing to do until the game sent more (tools/stage.py adds to it).
extern uint64_t g_debug_waited_for_game;

// Once the GPU is open. Without memory for the font there is no panel.
void debug_panel_open();
// Over the finished picture, before it is resolved; true if it drew, and so changed the GPU's state.
bool debug_panel_draw();
// After the frame was shown: how long showing it took, waiting for the GPU included.
void debug_panel_end_frame(uint64_t present_nanoseconds);

#endif
