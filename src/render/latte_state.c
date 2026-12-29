#include "latte_state.h"

#include <math.h>
#include <string.h>

enum {
	CB_TARGET_MASK = 0xA08E,
	SX_ALPHA_TEST_CONTROL = 0xA104,
	DB_STENCILREFMASK = 0xA10C,
	DB_STENCILREFMASK_BF = 0xA10D,
	PA_CL_VPORT_XSCALE = 0xA10F,
	CB_BLEND0_CONTROL = 0xA1E0,
	DB_DEPTH_CONTROL = 0xA200,
	CB_COLOR_CONTROL = 0xA202,
	PA_CL_CLIP_CNTL = 0xA204,
	PA_SU_SC_MODE_CNTL = 0xA205,
	PA_SU_POLY_OFFSET_FRONT_SCALE = 0xA380,
	PA_SU_POLY_OFFSET_FRONT_OFFSET = 0xA381,
	COLOR_TARGETS = 8,
	ROP_COPY = 0xCC,
};

static uint32_t field(uint32_t value, uint32_t first_bit, uint32_t bits)
{
	return value >> first_bit & ((1u << bits) - 1);
}

static uint32_t blend_factor(uint32_t factor, uint32_t *needs)
{
	// Latte's factors 0 to 14, then 19 and 20. 11 and 12, both-source-alpha, set the pair at once in old APIs.
	static const uint8_t factors[] = { D3D9_BLEND_ZERO, D3D9_BLEND_ONE, D3D9_BLEND_SRCCOLOR, D3D9_BLEND_INVSRCCOLOR,
		D3D9_BLEND_SRCALPHA, D3D9_BLEND_INVSRCALPHA, D3D9_BLEND_DESTALPHA, D3D9_BLEND_INVDESTALPHA,
		D3D9_BLEND_DESTCOLOR, D3D9_BLEND_INVDESTCOLOR, D3D9_BLEND_SRCALPHASAT, D3D9_BLEND_SRCALPHA,
		D3D9_BLEND_INVSRCALPHA, D3D9_BLEND_BLENDFACTOR, D3D9_BLEND_INVBLENDFACTOR };
	if (factor < sizeof factors)
		return factors[factor];
	if (factor == 19)
		return D3D9_BLEND_EXT_CONSTANTALPHA;
	if (factor == 20)
		return D3D9_BLEND_EXT_INVCONSTANTALPHA;
	*needs |= LATTE_NEEDS_DUAL_SOURCE;
	return D3D9_BLEND_ONE;
}

static uint32_t blend_operation(uint32_t function)
{
	static const uint8_t operations[8] = { D3D9_BLENDOP_ADD, D3D9_BLENDOP_SUBTRACT, D3D9_BLENDOP_MIN, D3D9_BLENDOP_MAX,
		D3D9_BLENDOP_REVSUBTRACT, D3D9_BLENDOP_ADD, D3D9_BLENDOP_ADD, D3D9_BLENDOP_ADD };
	return operations[function & 7];
}

static void set_blend(const uint32_t *registers, uint32_t *v, uint32_t *needs)
{
	const uint32_t control = registers[CB_COLOR_CONTROL];
	const uint32_t enabled = field(control, 8, 8);
	const uint32_t target_mask = registers[CB_TARGET_MASK];
	const uint32_t blend = registers[CB_BLEND0_CONTROL];
	v[D3D9_RS_COLORWRITEENABLE] = target_mask & 0xF;
	v[D3D9_RS_ALPHABLENDENABLE] = enabled & 1;
	if (enabled & 1) {
		v[D3D9_RS_SRCBLEND] = blend_factor(field(blend, 0, 5), needs);
		v[D3D9_RS_BLENDOP] = blend_operation(field(blend, 5, 3));
		v[D3D9_RS_DESTBLEND] = blend_factor(field(blend, 8, 5), needs);
		v[D3D9_RS_SEPARATEALPHABLENDENABLE] = field(blend, 29, 1);
		if (field(blend, 29, 1)) {
			v[D3D9_RS_SRCBLENDALPHA] = blend_factor(field(blend, 16, 5), needs);
			v[D3D9_RS_BLENDOPALPHA] = blend_operation(field(blend, 21, 3));
			v[D3D9_RS_DESTBLENDALPHA] = blend_factor(field(blend, 24, 5), needs);
		}
	}
	const bool own_blends = field(control, 7, 1) != 0;
	for (uint32_t target = 1; target < COLOR_TARGETS; target++) {
		const uint32_t mask = field(target_mask, target * 4, 4);
		if (!mask)
			continue;
		const bool same = mask == (target_mask & 0xF) && (enabled >> target & 1) == (enabled & 1) &&
			(!own_blends || !(enabled & 1) || registers[CB_BLEND0_CONTROL + target] == blend);
		if (!same)
			*needs |= LATTE_NEEDS_TARGET_BLEND;
	}
	if (field(control, 16, 8) != ROP_COPY)
		*needs |= LATTE_NEEDS_LOGIC_OP;
}

typedef struct {
	uint32_t function, fail, pass, depth_fail, reference_masks;
} StencilFace;

static StencilFace stencil_face(uint32_t control, uint32_t first_bit, uint32_t reference_masks)
{
	// Latte orders the operations as Direct3D 9 does, from 0 rather than 1; so too the comparisons.
	return (StencilFace){ field(control, first_bit, 3) + 1, field(control, first_bit + 3, 3) + 1,
		field(control, first_bit + 6, 3) + 1, field(control, first_bit + 9, 3) + 1, reference_masks };
}

static void set_depth_stencil(const uint32_t *registers, uint32_t *v, bool front_clockwise)
{
	const uint32_t control = registers[DB_DEPTH_CONTROL];
	v[D3D9_RS_ZENABLE] = field(control, 1, 1);
	v[D3D9_RS_ZWRITEENABLE] = field(control, 2, 1);
	v[D3D9_RS_ZFUNC] = field(control, 4, 3) + 1;
	v[D3D9_RS_STENCILENABLE] = field(control, 0, 1);
	const bool two_sided = field(control, 7, 1) != 0;
	const StencilFace front = stencil_face(control, 8, registers[DB_STENCILREFMASK]);
	const StencilFace back = two_sided ? stencil_face(control, 20, registers[DB_STENCILREFMASK_BF]) : front;
	const StencilFace *const clockwise = front_clockwise ? &front : &back;
	const StencilFace *const counter = front_clockwise ? &back : &front;
	v[D3D9_RS_TWOSIDEDSTENCILMODE] = two_sided;
	v[D3D9_RS_STENCILFUNC] = clockwise->function;
	v[D3D9_RS_STENCILFAIL] = clockwise->fail;
	v[D3D9_RS_STENCILPASS] = clockwise->pass;
	v[D3D9_RS_STENCILZFAIL] = clockwise->depth_fail;
	v[D3D9_RS_STENCILREF] = field(clockwise->reference_masks, 0, 8);
	v[D3D9_RS_STENCILMASK] = field(clockwise->reference_masks, 8, 8);
	v[D3D9_RS_STENCILWRITEMASK] = field(clockwise->reference_masks, 16, 8);
	v[D3D9_RS_CCW_STENCILFUNC] = counter->function;
	v[D3D9_RS_CCW_STENCILFAIL] = counter->fail;
	v[D3D9_RS_CCW_STENCILPASS] = counter->pass;
	v[D3D9_RS_CCW_STENCILZFAIL] = counter->depth_fail;
	v[D3D9_RS_EXT_CCW_STENCILREF] = field(counter->reference_masks, 0, 8);
	v[D3D9_RS_EXT_CCW_STENCILMASK] = field(counter->reference_masks, 8, 8);
	v[D3D9_RS_EXT_CCW_STENCILWRITEMASK] = field(counter->reference_masks, 16, 8);
}

static uint32_t scaled_bits(uint32_t float_bits, float scale)
{
	float value;
	memcpy(&value, &float_bits, sizeof value);
	value *= scale;
	memcpy(&float_bits, &value, sizeof value);
	return float_bits;
}

// What lies on another surface is drawn a little nearer than it: the world map's foam on its water. Direct3D 9 has one
// offset for both faces; the game sets both the same.
static void set_depth_bias(const uint32_t *registers, uint32_t *v)
{
	// The slope is per sixteenth of a pixel. The constant is in the least steps of a depth: of 24 bits, or of a float
	// between a half and 1, where most of a scene is, which is the same.
	static const float slope = 1.0f / 16, step = 1.0f / (1 << 24);
	v[D3D9_RS_SLOPESCALEDEPTHBIAS] = scaled_bits(registers[PA_SU_POLY_OFFSET_FRONT_SCALE], slope);
	v[D3D9_RS_DEPTHBIAS] = scaled_bits(registers[PA_SU_POLY_OFFSET_FRONT_OFFSET], step);
}

void latte_state_key(const uint32_t *registers, uint32_t key[LATTE_STATE_KEY_WORDS])
{
	static const uint16_t places[] = { PA_SU_SC_MODE_CNTL, PA_SU_POLY_OFFSET_FRONT_SCALE, PA_SU_POLY_OFFSET_FRONT_OFFSET,
		DB_DEPTH_CONTROL, DB_STENCILREFMASK, DB_STENCILREFMASK_BF, CB_COLOR_CONTROL, CB_TARGET_MASK, SX_ALPHA_TEST_CONTROL,
		CB_BLEND0_CONTROL, CB_BLEND0_CONTROL + 1, CB_BLEND0_CONTROL + 2, CB_BLEND0_CONTROL + 3, CB_BLEND0_CONTROL + 4,
		CB_BLEND0_CONTROL + 5, CB_BLEND0_CONTROL + 6, CB_BLEND0_CONTROL + 7 };
	_Static_assert(sizeof places / sizeof *places == LATTE_STATE_KEY_WORDS, "the key's size");
	for (uint32_t i = 0; i < LATTE_STATE_KEY_WORDS; i++)
		key[i] = registers[places[i]];
}

uint32_t latte_to_d3d9_states(const uint32_t *registers, D3D9RenderStates *states)
{
	uint32_t needs = 0;
	d3d9_states_reset(states);
	uint32_t *const v = states->values;
	const uint32_t mode = registers[PA_SU_SC_MODE_CNTL];
	const bool front_clockwise = field(mode, 2, 1) != 0;
	const bool cull_front = field(mode, 0, 1) != 0;
	const bool cull_back = field(mode, 1, 1) != 0;
	if (cull_front && cull_back)
		needs |= LATTE_CULLS_ALL;
	v[D3D9_RS_CULLMODE] = cull_front == cull_back ? D3D9_CULL_NONE
		: cull_front == front_clockwise ? D3D9_CULL_CW
										: D3D9_CULL_CCW;
	if (field(mode, 11, 1))
		set_depth_bias(registers, v);
	set_depth_stencil(registers, v, front_clockwise);
	set_blend(registers, v, &needs);
	const uint32_t alpha_test = registers[SX_ALPHA_TEST_CONTROL];
	if (field(alpha_test, 3, 1) && !field(alpha_test, 8, 1))
		needs |= LATTE_NEEDS_ALPHA_TEST;
	return needs;
}

void latte_viewport(const uint32_t *registers, LatteViewport *viewport)
{
	float v[6];
	memcpy(v, &registers[PA_CL_VPORT_XSCALE], sizeof v);
	const float half_width = fabsf(v[0]);
	const float half_height = fabsf(v[2]);
	// Clip space's z runs 0 to 1 with DX_CLIP_SPACE_DEF set, else -1 to 1.
	const bool z_from_zero = field(registers[PA_CL_CLIP_CNTL], 19, 1) != 0;
	*viewport = (LatteViewport){ v[1] - half_width, v[3] - half_height, 2 * half_width, 2 * half_height,
		z_from_zero ? v[5] : v[5] - v[4], v[5] + v[4] };
}

uint32_t latte_quads_to_triangles(uint16_t *output, const uint16_t *indices, uint32_t index_count)
{
	static const uint8_t corners[6] = { 0, 1, 2, 0, 2, 3 };
	uint32_t written = 0;
	for (uint32_t quad = 0; quad + 4 <= index_count; quad += 4)
		for (uint32_t i = 0; i < 6; i++) {
			const uint32_t corner = quad + corners[i];
			output[written++] = indices ? indices[corner] : (uint16_t)corner;
		}
	return written;
}
