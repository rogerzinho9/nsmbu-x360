// The render thread's work while the game sends it none (tools/stage.py has it called).
#ifndef X360_RENDER_IDLE_H
#define X360_RENDER_IDLE_H

// Makes room if a thread of the game waits for memory: as a course loads the game may show no frame for a while, and it is
// at the end of one that the renderer otherwise frees what it can make again.
void x360_render_idle();

#endif
