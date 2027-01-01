// The game's colour and depth buffers. What is drawn to sits in eDRAM, a set of buffers at a time; a buffer's texture
// has its picture whenever another set is drawn to, and it is drawn back from there when its turn comes again.
#ifndef X360_RENDER_TARGETS_H
#define X360_RENDER_TARGETS_H

#include <cstdint>

#include "d3d9_device.h"

struct RenderSurface {
	uint32_t address, width, height, format;
	bool depth;
	// The size it is made and drawn at here, which may be smaller than the game's.
	uint32_t drawn_width, drawn_height;
	// The eDRAM format, for a colour buffer.
	uint32_t target_format;
	XsdkTexture texture;
	// The texture holds the picture.
	bool stored;
	// The picture is one colour, or depth and stencil, that is still to be drawn.
	bool cleared;
	float clear[4];
	uint8_t clear_stencil;
	// Drawn to since its texture was last written: the picture is in eDRAM, whether it is drawn to now or was before.
	bool dirty;
	// What eDRAM holds when the frame ends isn't taken out, but `lost`: most buffers start each frame anew. One that is
	// read after all is `carried` over from then on.
	bool lost, carried;
	// Copies of the screen put here in this frame, and which of them, by a bit each, draws read when last made: one that
	// nothing reads isn't made.
	uint32_t copies, copies_read;
	uint64_t copies_frame;
	// The last frame that asked for it.
	uint32_t used;
	// The last frame that ended with its picture only in eDRAM. One drawn for the first time in a while isn't a buffer of
	// every frame's: what it holds, as the map's last picture for the wipe into a course, may be read in those after.
	uint32_t left;
	// How the game's memory holds it: texels from a row to the next, 0 while not known, and Latte's tile mode and swizzle.
	uint32_t pitch, tile_mode, swizzle;
	// What the game's CPU put in that memory, by a few words of it, and how many of its writes were looked at.
	uint64_t contents;
	uint32_t writes;
	// The picture starts as what is in that memory: nothing was drawn here since the CPU wrote it.
	bool from_memory;
	// What the picture was made from, where one draw made it all (latte_draw.cpp); 0 for not known.
	uint64_t recipe;
	// The shaders and textures among them. A frame may make such a picture more than once: the last frame that did, which
	// of its pictures is here, and those that draws read, by a bit each, in that frame and in the one before.
	uint64_t recipe_kind, recipe_frame;
	// The registers it was last made from, by which one that can wait is told before its textures are looked up. 0: it can't be.
	uint64_t recipe_quick;
	uint32_t recipe_draw, recipe_reads, recipe_read_before;
};

bool targets_open(D3D9Device *device);

// The buffers a draw's registers name; NULL for none. They are made the first time.
RenderSurface *targets_color(const uint32_t *registers, uint32_t index);
RenderSurface *targets_depth(const uint32_t *registers);
RenderSurface *targets_get(uint32_t address, uint32_t width, uint32_t height, uint32_t format, bool depth);
// The buffer a texture at this address is, or NULL.
RenderSurface *targets_find(uint32_t address);
// How many buffers were made so far.
uint32_t targets_made();
// The memory of their textures.
uint32_t targets_bytes();
// Frees those no frame has asked for in a while. Between frames.
void targets_trim(bool memory_short);

// Has the draws after go to these buffers. False if they can't, which is logged once. `whole` for a draw that writes
// every pixel of the colours, whose old pictures then aren't brought back.
bool targets_begin(RenderSurface *const colors[XSDK_COLOR_TARGETS], RenderSurface *depth, bool whole = false);
// Before a draw that tests or writes depth: only then is the depth's picture brought back.
void targets_use_depth();
// The buffer's place among the ones drawn to now, or -1.
int targets_slot(const RenderSurface *surface);
bool targets_have_depth();
// The size of the buffers drawn to now, as the game has it, then as they are here.
uint32_t targets_width();
uint32_t targets_height();
uint32_t targets_drawn_width();
uint32_t targets_drawn_height();
// Gives the buffer's texture its picture, if it isn't there yet, so draws can read it. Pictures otherwise stay in eDRAM
// till others need the room.
void targets_store(RenderSurface *surface);
void targets_clear(RenderSurface *surface, const float value[4], uint32_t stencil);
void targets_copy(RenderSurface *from, RenderSurface *to);
// targets_copy where the two are alike and `from` is drawn to now: its picture goes to a texture, which becomes the
// other's, and drawing goes on. False for any other two.
bool targets_hand_over(RenderSurface *from, RenderSurface *to);
// A draw reads the picture made here last.
void targets_copy_read(RenderSurface *surface);
// targets_hand_over for a `from` nothing draws to any more: drawing goes on with `to`.
bool targets_rename(RenderSurface *from, RenderSurface *to);
// Its picture is written over by something that isn't drawn here: there is none until it is cleared or drawn to.
void targets_forget(RenderSurface *surface);
// Shows the buffer, black for NULL, and ends the frame.
void targets_present(RenderSurface *shown, bool to_screen = true);

#endif
