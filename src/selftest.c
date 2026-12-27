#include "selftest.h"

// Before ppc.h on purpose: it includes the ppc.h beside it, which has to be this project's.
#include "recomp_table.h"

#include "ppc.h"

#include "platform/audio_ring.h"
#include "platform/pad_map.h"
#include "render/latte_state.h"
#include "x360_math.h"

static const char *const names[SELFTEST_COUNT] = {
	"32-bit stores are big-endian",
	"16- and 64-bit loads match bytes",
	"guest address is host address",
	"mfcr packs CR with bit 0 first",
	"mtcrf then mfcr round-trips",
	"lwarx/stwcx. stores and sets EQ",
	"stwcx. without a reservation fails",
	"paired-single load and store",
	"fres and frsqrte estimates",
	"tick conversion without 128 bits",
	"Direct3D 9's default states",
	"Latte blending to Xenos",
	"Latte depth, stencil and culling to Xenos",
	"what Latte states can't be drawn is reported",
	"Latte viewport and quads",
	"controller mapping",
	"audio queue",
};

const char *selftest_name(uint32_t bit)
{
	return bit < SELFTEST_COUNT ? names[bit] : "?";
}

#define CHECK(bit, condition) (failed |= (condition) ? 0u : 1u << (bit))

static uint32_t check_cpu(uint32_t scratch)
{
	static Cpu cpu;
	Cpu *const c = &cpu;
	volatile uint8_t *const bytes = (volatile uint8_t *)scratch;
	uint32_t failed = 0;

	st32(scratch, 0x11223344);
	st32(scratch + 4, 0x55667788);
	__asm__ volatile("" ::: "memory");
	CHECK(0, bytes[0] == 0x11 && bytes[3] == 0x44);
	CHECK(1, ld16(scratch + 2) == 0x3344 && ld64(scratch) == 0x1122334455667788ull);
	CHECK(2, (uint32_t)ppc_ptr(scratch) == scratch);

	c->cr[0] = 1;
	c->cr[6] = 1;
	c->cr[31] = 1;
	CHECK(3, ppc_mfcr(c) == 0x82000001);
	ppc_mtcrf(c, 0xFF, 0xA5C30F96);
	CHECK(4, ppc_mfcr(c) == 0xA5C30F96);

	const uint32_t loaded = ppc_lwarx(c, scratch);
	ppc_stwcx(c, scratch, loaded + 1);
	CHECK(5, loaded == 0x11223344 && c->cr[2] == 1 && ld32(scratch) == 0x11223345);
	ppc_stwcx(c, scratch, 0);
	CHECK(6, c->cr[2] == 0 && ld32(scratch) == 0x11223345);

	stf32(scratch + 8, 1.5);
	stf32(scratch + 12, -2.25);
	psq_load(c, 1, scratch + 8, 0, 0);
	psq_store(c, 1, scratch + 16, 0, 0);
	// GQR1: signed 16-bit, scale 8, for load and store.
	c->gqr[1] = 0x08070807;
	psq_store(c, 1, scratch + 24, 0, 1);
	CHECK(7, c->f[1].ps0 == 1.5 && c->f[1].ps1 == -2.25 && ld32(scratch + 16) == 0x3FC00000 &&
			ld32(scratch + 20) == 0xC0100000 && ld32(scratch + 24) == 0x0180FDC0);

	// A coarse bound: it catches a wrong table or word order, not a wrong last bit.
	const double reciprocal = ppc_fres(2.0);
	const double root = ppc_frsqrte(4.0);
	CHECK(8, fabs(reciprocal - 0.5) < 0.5 / 256 && fabs(root - 0.5) < 0.5 / 256);
	// 1 s and 100 days, where a plain 64-bit product would wrap.
	CHECK(9, x360_mul_div(1000000000ull, 62156250, 1000000000) == 62156250 &&
			x360_mul_div(8640000000000000ull, 62156250, 1000000000) == 537030000000000ull);
	return failed;
}

static uint32_t registers[0x10000];

static void set_float(uint32_t reg, float value)
{
	memcpy(&registers[reg], &value, sizeof value);
}

static uint32_t check_renderer(void)
{
	uint32_t failed = 0;
	D3D9RenderStates states;
	XsdkDepthStencil depth;
	XsdkBlend blend;
	XsdkRaster raster;

	d3d9_states_reset(&states);
	d3d9_states_depth_stencil(&states, &depth);
	d3d9_states_blend(&states, 0, &blend);
	d3d9_states_raster(&states, &raster);
	CHECK(10, depth.depth_test && depth.depth_write && depth.depth_compare == XSDK_COMPARE_LESS_EQUAL &&
			!depth.stencil_test && blend.color_source == XSDK_BLEND_ONE && blend.color_dest == XSDK_BLEND_ZERO &&
			blend.write_mask == XSDK_WRITE_ALL && raster.cull == XSDK_CULL_BACK && raster.front_clockwise);

	// Target 0: colour source alpha, inverse source alpha, add; alpha apart: one, constant alpha, reverse subtract.
	registers[0xA202] = 0xCC << 16 | 1 << 8;
	registers[0xA08E] = 0x7;
	registers[0xA1E0] = 4 | 0 << 5 | 5 << 8 | 1 << 16 | 4 << 21 | 19 << 24 | 1u << 29;
	uint32_t needs = latte_to_d3d9_states(registers, &states);
	d3d9_states_blend(&states, 0, &blend);
	CHECK(11, needs == 0 && blend.color_source == XSDK_BLEND_SRC_ALPHA &&
			blend.color_dest == XSDK_BLEND_ONE_MINUS_SRC_ALPHA && blend.color_op == XSDK_BLEND_OP_ADD &&
			blend.alpha_source == XSDK_BLEND_ONE && blend.alpha_dest == XSDK_BLEND_CONSTANT_ALPHA &&
			blend.alpha_op == XSDK_BLEND_OP_REVERSE_SUBTRACT && blend.write_mask == 0x7);

	// Depth greater, no write; stencil: front not-equal, pass replace, back always, fail invert; back faces culled.
	registers[0xA200] = 1 | 1 << 1 | 4 << 4 | 1 << 7 | 5 << 8 | 2 << 14 | 7 << 20 | 5 << 23;
	registers[0xA10C] = 0x11 | 0x22 << 8 | 0x33 << 16;
	registers[0xA10D] = 0x44 | 0x55 << 8 | 0x66 << 16;
	registers[0xA205] = 1 << 1 | 1 << 11;
	set_float(0xA380, -32);
	set_float(0xA381, -(1 << 20));
	(void)latte_to_d3d9_states(registers, &states);
	d3d9_states_depth_stencil(&states, &depth);
	d3d9_states_raster(&states, &raster);
	// Latte's front is counter-clockwise here, so it lands on xsdk's back face, and its back, culled, on the front.
	CHECK(12, depth.depth_test && !depth.depth_write && depth.depth_compare == XSDK_COMPARE_GREATER &&
			depth.two_sided && depth.back.compare == XSDK_COMPARE_NOT_EQUAL && depth.back.pass == XSDK_STENCIL_REPLACE &&
			depth.back.reference == 0x11 && depth.back.read_mask == 0x22 && depth.back.write_mask == 0x33 &&
			depth.stencil_compare == XSDK_COMPARE_ALWAYS && depth.stencil_fail == XSDK_STENCIL_INVERT &&
			depth.stencil_reference == 0x44 && raster.cull == XSDK_CULL_FRONT &&
			raster.depth_bias_slope == -2 && raster.depth_bias == -0.0625f);

	registers[0xA104] = 1 << 3;
	registers[0xA202] = 0xEE << 16;
	registers[0xA205] = 3;
	needs = latte_to_d3d9_states(registers, &states);
	CHECK(13, needs == (LATTE_NEEDS_ALPHA_TEST | LATTE_NEEDS_LOGIC_OP | LATTE_CULLS_ALL));

	set_float(0xA10F, 640);
	set_float(0xA110, 640);
	set_float(0xA111, -360);
	set_float(0xA112, 360);
	set_float(0xA113, 1);
	set_float(0xA114, 0);
	registers[0xA204] = 1 << 19;
	LatteViewport viewport;
	latte_viewport(registers, &viewport);
	uint16_t triangles[12];
	const uint32_t count = latte_quads_to_triangles(triangles, NULL, 8);
	CHECK(14, viewport.x == 0 && viewport.y == 0 && viewport.width == 1280 && viewport.height == 720 &&
			viewport.min_depth == 0 && viewport.max_depth == 1 && count == 12 && triangles[5] == 3 &&
			triangles[6] == 4 && triangles[11] == 7);
	return failed;
}

static uint32_t check_platform(void)
{
	uint32_t failed = 0;
	const INPUT_GAMEPAD pad = { .buttons = INPUT_GAMEPAD_A | INPUT_GAMEPAD_DPAD_LEFT, .right_trigger = 255,
		.thumb_lx = 32767, .thumb_ry = 3000 };
	PadMapState state;
	pad_map(&pad, &state);
	CHECK(15, state.buttons == (0x8000 | 0x0800 | 0x0040) && state.left_x > 0.99f && state.left_y == 0 &&
			state.right_y == 0 && state.tilt == 1);

	static AudioRing ring;
	static const int16_t stereo[4] = { 16384, -16384, 32767, 0 };
	float frame[3 * 6];
	// Start next to where the positions wrap.
	ring.written = ring.read = UINT32_MAX;
	const uint32_t written = audio_ring_write(&ring, stereo, 2);
	const uint32_t read = audio_ring_read(&ring, frame, 3, 6, 0.5f);
	CHECK(16, written == 2 && read == 2 && frame[0] == 0.25f && frame[3] == -0.25f && frame[2] == 0 &&
			frame[6] == 0 && audio_ring_queued(&ring) == 0);
	return failed;
}

uint32_t selftest_run(uint32_t scratch)
{
	return check_cpu(scratch) | check_renderer() | check_platform();
}
