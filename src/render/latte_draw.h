// One GX2 draw, from the registers it was made with.
#ifndef X360_LATTE_DRAW_H
#define X360_LATTE_DRAW_H

#include <cstdint>

#include "d3d9_device.h"

struct DrawTotals {
	uint32_t drawn, no_shader, no_target, no_room, odd_primitive;
};

// GX2's primitive and index types. index_address is 0 for a draw without indices.
void latte_draw(D3D9Device *device, const uint32_t *registers, uint32_t primitive, uint32_t count, uint32_t index_type,
	uint32_t index_address, uint32_t base_vertex, uint32_t instances);
// What became of the draws since the last call.
DrawTotals latte_draw_totals();

// Something else set the GPU's constants, or may have.
void latte_constants_lost();
// The game wrote guest memory there, where constants may have been copied from.
void latte_constants_changed(uint32_t address, uint32_t bytes);

// Logs each draw from now on, or stops.
void latte_draw_trace(bool on);

#endif
