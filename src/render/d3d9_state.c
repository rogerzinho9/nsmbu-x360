#include "d3d9_state.h"

#include <string.h>

// Clockwise faces are the front ones throughout, as Direct3D 9's stencil states have them.

static float bits_to_float(uint32_t bits)
{
	float value;
	memcpy(&value, &bits, sizeof value);
	return value;
}

void d3d9_states_reset(D3D9RenderStates *states)
{
	memset(states, 0, sizeof *states);
	uint32_t *const v = states->values;
	v[D3D9_RS_ZENABLE] = 1;
	v[D3D9_RS_FILLMODE] = D3D9_FILL_SOLID;
	v[D3D9_RS_ZWRITEENABLE] = 1;
	v[D3D9_RS_SRCBLEND] = v[D3D9_RS_SRCBLENDALPHA] = D3D9_BLEND_ONE;
	v[D3D9_RS_DESTBLEND] = v[D3D9_RS_DESTBLENDALPHA] = D3D9_BLEND_ZERO;
	v[D3D9_RS_BLENDOP] = v[D3D9_RS_BLENDOPALPHA] = D3D9_BLENDOP_ADD;
	v[D3D9_RS_CULLMODE] = D3D9_CULL_CCW;
	v[D3D9_RS_ZFUNC] = D3D9_CMP_LESSEQUAL;
	v[D3D9_RS_STENCILFAIL] = v[D3D9_RS_CCW_STENCILFAIL] = D3D9_STENCILOP_KEEP;
	v[D3D9_RS_STENCILZFAIL] = v[D3D9_RS_CCW_STENCILZFAIL] = D3D9_STENCILOP_KEEP;
	v[D3D9_RS_STENCILPASS] = v[D3D9_RS_CCW_STENCILPASS] = D3D9_STENCILOP_KEEP;
	v[D3D9_RS_STENCILFUNC] = v[D3D9_RS_CCW_STENCILFUNC] = D3D9_CMP_ALWAYS;
	v[D3D9_RS_STENCILMASK] = v[D3D9_RS_EXT_CCW_STENCILMASK] = 0xFFFFFFFF;
	v[D3D9_RS_STENCILWRITEMASK] = v[D3D9_RS_EXT_CCW_STENCILWRITEMASK] = 0xFFFFFFFF;
	for (uint32_t target = 0; target < XSDK_COLOR_TARGETS; target++)
		v[d3d9_color_write_state(target)] = XSDK_WRITE_ALL;
}

// Comparisons and stencil operations come in xsdk's order, from 1. A number out of range takes the default.
static uint32_t compare(uint32_t value)
{
	return value >= D3D9_CMP_NEVER && value <= D3D9_CMP_ALWAYS ? value - 1 : (uint32_t)XSDK_COMPARE_ALWAYS;
}

static uint32_t stencil_operation(uint32_t value)
{
	return value >= 1 && value <= 8 ? value - 1 : (uint32_t)XSDK_STENCIL_KEEP;
}

void d3d9_states_depth_stencil(const D3D9RenderStates *states, XsdkDepthStencil *setting)
{
	const uint32_t *const v = states->values;
	*setting = (XsdkDepthStencil){
		.depth_test = v[D3D9_RS_ZENABLE] != 0,
		.depth_write = v[D3D9_RS_ZENABLE] && v[D3D9_RS_ZWRITEENABLE],
		.depth_compare = compare(v[D3D9_RS_ZFUNC]),
		.stencil_test = v[D3D9_RS_STENCILENABLE] != 0,
		.stencil_compare = compare(v[D3D9_RS_STENCILFUNC]),
		.stencil_fail = stencil_operation(v[D3D9_RS_STENCILFAIL]),
		.stencil_depth_fail = stencil_operation(v[D3D9_RS_STENCILZFAIL]),
		.stencil_pass = stencil_operation(v[D3D9_RS_STENCILPASS]),
		.stencil_reference = (uint8_t)v[D3D9_RS_STENCILREF],
		.stencil_read_mask = (uint8_t)v[D3D9_RS_STENCILMASK],
		.stencil_write_mask = (uint8_t)v[D3D9_RS_STENCILWRITEMASK],
		.two_sided = v[D3D9_RS_STENCILENABLE] && v[D3D9_RS_TWOSIDEDSTENCILMODE],
		.back = {
			.compare = compare(v[D3D9_RS_CCW_STENCILFUNC]),
			.fail = stencil_operation(v[D3D9_RS_CCW_STENCILFAIL]),
			.depth_fail = stencil_operation(v[D3D9_RS_CCW_STENCILZFAIL]),
			.pass = stencil_operation(v[D3D9_RS_CCW_STENCILPASS]),
			.reference = (uint8_t)v[D3D9_RS_EXT_CCW_STENCILREF],
			.read_mask = (uint8_t)v[D3D9_RS_EXT_CCW_STENCILMASK],
			.write_mask = (uint8_t)v[D3D9_RS_EXT_CCW_STENCILWRITEMASK],
		},
	};
}

static uint32_t blend_factor(uint32_t value)
{
	static const uint8_t factors[D3D9_BLEND_COUNT] = {
		[D3D9_BLEND_ZERO] = XSDK_BLEND_ZERO,
		[D3D9_BLEND_ONE] = XSDK_BLEND_ONE,
		[D3D9_BLEND_SRCCOLOR] = XSDK_BLEND_SRC_COLOR,
		[D3D9_BLEND_INVSRCCOLOR] = XSDK_BLEND_ONE_MINUS_SRC_COLOR,
		[D3D9_BLEND_SRCALPHA] = XSDK_BLEND_SRC_ALPHA,
		[D3D9_BLEND_INVSRCALPHA] = XSDK_BLEND_ONE_MINUS_SRC_ALPHA,
		[D3D9_BLEND_DESTALPHA] = XSDK_BLEND_DST_ALPHA,
		[D3D9_BLEND_INVDESTALPHA] = XSDK_BLEND_ONE_MINUS_DST_ALPHA,
		[D3D9_BLEND_DESTCOLOR] = XSDK_BLEND_DST_COLOR,
		[D3D9_BLEND_INVDESTCOLOR] = XSDK_BLEND_ONE_MINUS_DST_COLOR,
		[D3D9_BLEND_SRCALPHASAT] = XSDK_BLEND_SRC_ALPHA_SATURATE,
		[D3D9_BLEND_BLENDFACTOR] = XSDK_BLEND_CONSTANT_COLOR,
		[D3D9_BLEND_INVBLENDFACTOR] = XSDK_BLEND_ONE_MINUS_CONSTANT_COLOR,
		[D3D9_BLEND_EXT_CONSTANTALPHA] = XSDK_BLEND_CONSTANT_ALPHA,
		[D3D9_BLEND_EXT_INVCONSTANTALPHA] = XSDK_BLEND_ONE_MINUS_CONSTANT_ALPHA,
	};
	return value < D3D9_BLEND_COUNT ? factors[value] : (uint32_t)XSDK_BLEND_ZERO;
}

static uint32_t blend_operation(uint32_t value)
{
	switch (value) {
	case D3D9_BLENDOP_SUBTRACT:
		return XSDK_BLEND_OP_SUBTRACT;
	case D3D9_BLENDOP_REVSUBTRACT:
		return XSDK_BLEND_OP_REVERSE_SUBTRACT;
	case D3D9_BLENDOP_MIN:
		return XSDK_BLEND_OP_MIN;
	case D3D9_BLENDOP_MAX:
		return XSDK_BLEND_OP_MAX;
	default:
		return XSDK_BLEND_OP_ADD;
	}
}

uint32_t d3d9_color_write_state(uint32_t target)
{
	return target ? D3D9_RS_COLORWRITEENABLE1 + target - 1 : (uint32_t)D3D9_RS_COLORWRITEENABLE;
}

void d3d9_states_blend(const D3D9RenderStates *states, uint32_t target, XsdkBlend *setting)
{
	const uint32_t *const v = states->values;
	// xsdk's write mask has Direct3D 9's bits: red 1, green 2, blue 4, alpha 8.
	*setting = (XsdkBlend){
		.color_source = XSDK_BLEND_ONE,
		.color_dest = XSDK_BLEND_ZERO,
		.color_op = XSDK_BLEND_OP_ADD,
		.alpha_source = XSDK_BLEND_ONE,
		.alpha_dest = XSDK_BLEND_ZERO,
		.alpha_op = XSDK_BLEND_OP_ADD,
		.write_mask = v[d3d9_color_write_state(target)] & XSDK_WRITE_ALL,
	};
	if (!v[D3D9_RS_ALPHABLENDENABLE])
		return;
	const bool separate = v[D3D9_RS_SEPARATEALPHABLENDENABLE] != 0;
	setting->color_source = blend_factor(v[D3D9_RS_SRCBLEND]);
	setting->color_dest = blend_factor(v[D3D9_RS_DESTBLEND]);
	setting->color_op = blend_operation(v[D3D9_RS_BLENDOP]);
	setting->alpha_source = blend_factor(v[separate ? D3D9_RS_SRCBLENDALPHA : D3D9_RS_SRCBLEND]);
	setting->alpha_dest = blend_factor(v[separate ? D3D9_RS_DESTBLENDALPHA : D3D9_RS_DESTBLEND]);
	setting->alpha_op = blend_operation(v[separate ? D3D9_RS_BLENDOPALPHA : D3D9_RS_BLENDOP]);
}

void d3d9_states_raster(const D3D9RenderStates *states, XsdkRaster *setting)
{
	const uint32_t *const v = states->values;
	*setting = (XsdkRaster){
		.cull = v[D3D9_RS_CULLMODE] == D3D9_CULL_CW ? XSDK_CULL_FRONT
			: v[D3D9_RS_CULLMODE] == D3D9_CULL_CCW ? XSDK_CULL_BACK
												   : XSDK_CULL_NONE,
		.front_clockwise = true,
		.depth_bias = bits_to_float(v[D3D9_RS_DEPTHBIAS]),
		.depth_bias_slope = bits_to_float(v[D3D9_RS_SLOPESCALEDEPTHBIAS]),
		.fill = v[D3D9_RS_FILLMODE] == D3D9_FILL_POINT ? XSDK_FILL_POINTS
			: v[D3D9_RS_FILLMODE] == D3D9_FILL_WIREFRAME ? XSDK_FILL_WIREFRAME
														 : XSDK_FILL_SOLID,
	};
}
