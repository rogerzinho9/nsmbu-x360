// Direct3D 9's render states, by its public names' numbers, and their translation into xsdk's. No GPU calls here, so
// tools/run_selftest.py checks it on the PC. This is this project's own code: it uses no Microsoft header or library.
#ifndef X360_D3D9_STATE_H
#define X360_D3D9_STATE_H

#include <stdbool.h>
#include <stdint.h>

#include "xsdk/gpu.h"

#ifdef __cplusplus
extern "C" {
#endif

enum {
	D3D9_RS_ZENABLE = 7,
	D3D9_RS_FILLMODE = 8,
	D3D9_RS_ZWRITEENABLE = 14,
	D3D9_RS_SRCBLEND = 19,
	D3D9_RS_DESTBLEND = 20,
	D3D9_RS_CULLMODE = 22,
	D3D9_RS_ZFUNC = 23,
	D3D9_RS_ALPHABLENDENABLE = 27,
	D3D9_RS_STENCILENABLE = 52,
	D3D9_RS_STENCILFAIL = 53,
	D3D9_RS_STENCILZFAIL = 54,
	D3D9_RS_STENCILPASS = 55,
	D3D9_RS_STENCILFUNC = 56,
	D3D9_RS_STENCILREF = 57,
	D3D9_RS_STENCILMASK = 58,
	D3D9_RS_STENCILWRITEMASK = 59,
	D3D9_RS_COLORWRITEENABLE = 168,
	D3D9_RS_BLENDOP = 171,
	D3D9_RS_SLOPESCALEDEPTHBIAS = 175,
	D3D9_RS_TWOSIDEDSTENCILMODE = 185,
	D3D9_RS_CCW_STENCILFAIL = 186,
	D3D9_RS_CCW_STENCILZFAIL = 187,
	D3D9_RS_CCW_STENCILPASS = 188,
	D3D9_RS_CCW_STENCILFUNC = 189,
	D3D9_RS_COLORWRITEENABLE1 = 190,
	D3D9_RS_COLORWRITEENABLE2 = 191,
	D3D9_RS_COLORWRITEENABLE3 = 192,
	D3D9_RS_DEPTHBIAS = 195,
	D3D9_RS_SEPARATEALPHABLENDENABLE = 206,
	D3D9_RS_SRCBLENDALPHA = 207,
	D3D9_RS_DESTBLENDALPHA = 208,
	D3D9_RS_BLENDOPALPHA = 209,
	// Not Direct3D 9's: the counter-clockwise faces' own reference and masks, which GX2 and Xenos have.
	D3D9_RS_EXT_CCW_STENCILREF = 210,
	D3D9_RS_EXT_CCW_STENCILMASK = 211,
	D3D9_RS_EXT_CCW_STENCILWRITEMASK = 212,
	D3D9_RS_COUNT = 213,
};

enum { D3D9_CMP_NEVER = 1, D3D9_CMP_LESSEQUAL = 4, D3D9_CMP_ALWAYS = 8 };
enum { D3D9_CULL_NONE = 1, D3D9_CULL_CW = 2, D3D9_CULL_CCW = 3 };
enum { D3D9_FILL_POINT = 1, D3D9_FILL_WIREFRAME = 2, D3D9_FILL_SOLID = 3 };
enum { D3D9_BLENDOP_ADD = 1, D3D9_BLENDOP_SUBTRACT, D3D9_BLENDOP_REVSUBTRACT, D3D9_BLENDOP_MIN, D3D9_BLENDOP_MAX };
enum { D3D9_STENCILOP_KEEP = 1 };
enum {
	D3D9_BLEND_ZERO = 1,
	D3D9_BLEND_ONE = 2,
	D3D9_BLEND_SRCCOLOR = 3,
	D3D9_BLEND_INVSRCCOLOR = 4,
	D3D9_BLEND_SRCALPHA = 5,
	D3D9_BLEND_INVSRCALPHA = 6,
	D3D9_BLEND_DESTALPHA = 7,
	D3D9_BLEND_INVDESTALPHA = 8,
	D3D9_BLEND_DESTCOLOR = 9,
	D3D9_BLEND_INVDESTCOLOR = 10,
	D3D9_BLEND_SRCALPHASAT = 11,
	D3D9_BLEND_BLENDFACTOR = 14,
	D3D9_BLEND_INVBLENDFACTOR = 15,
	// Not Direct3D 9's: the constant's alpha alone.
	D3D9_BLEND_EXT_CONSTANTALPHA = 32,
	D3D9_BLEND_EXT_INVCONSTANTALPHA = 33,
	D3D9_BLEND_COUNT = 34,
};

// Floats, the depth biases, are held as their bits, as Direct3D 9 takes them.
typedef struct {
	uint32_t values[D3D9_RS_COUNT];
} D3D9RenderStates;

// Direct3D 9's defaults, with a depth buffer.
void d3d9_states_reset(D3D9RenderStates *states);
void d3d9_states_depth_stencil(const D3D9RenderStates *states, XsdkDepthStencil *setting);
// Every target blends alike, as in Direct3D 9, and has its own write mask.
void d3d9_states_blend(const D3D9RenderStates *states, uint32_t target, XsdkBlend *setting);
// The state that is target 0 to 3's write mask.
uint32_t d3d9_color_write_state(uint32_t target);
void d3d9_states_raster(const D3D9RenderStates *states, XsdkRaster *setting);

#ifdef __cplusplus
}
#endif

#endif
