// Latte's state registers, as the runtime's GX2 layer keeps them, into Direct3D 9 render states.
// Register numbers and bit fields: nsmbu-recomp/vendor/cemu/Cafe/HW/Latte/ISA/LatteReg.h.
#ifndef X360_LATTE_STATE_H
#define X360_LATTE_STATE_H

#include <stdint.h>

#include "d3d9_state.h"

#ifdef __cplusplus
extern "C" {
#endif

// What a draw asks for that these states can't say. The caller logs it, so a wrong picture has a known cause.
enum {
	// The pixel shader has to discard by alpha itself.
	LATTE_NEEDS_ALPHA_TEST = 1 << 0,
	LATTE_NEEDS_LOGIC_OP = 1 << 1,
	LATTE_NEEDS_DUAL_SOURCE = 1 << 2,
	// Targets past the first blend otherwise than it.
	LATTE_NEEDS_TARGET_BLEND = 1 << 3,
	// Both faces are culled: the draw covers nothing and can be skipped.
	LATTE_CULLS_ALL = 1 << 4,
};

typedef struct {
	float x, y, width, height, min_depth, max_depth;
} LatteViewport;

// registers is indexed by Latte register number, in the CPU's byte order. Returns LATTE_NEEDS_* bits.
uint32_t latte_to_d3d9_states(const uint32_t *registers, D3D9RenderStates *states);
// All the registers that it looks at.
enum {
	LATTE_STATE_KEY_WORDS = 17,
};
void latte_state_key(const uint32_t *registers, uint32_t key[LATTE_STATE_KEY_WORDS]);
// LATTE_CULLS_ALL, from PA_SU_SC_MODE_CNTL alone.
static inline bool latte_culls_all(const uint32_t *registers)
{
	return (registers[0xA205] & 3) == 3;
}
void latte_viewport(const uint32_t *registers, LatteViewport *viewport);

// Quads, which Xenos draws here as triangles: writes 6 indices a quad and returns how many. indices may be NULL for
// quads drawn without them. The provoking corner isn't kept, which only flat shading would show.
uint32_t latte_quads_to_triangles(uint16_t *output, const uint16_t *indices, uint32_t index_count);

#ifdef __cplusplus
}
#endif

#endif
