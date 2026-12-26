// Stage 0 of the port: proves on the console what the rest is built on, before any game code runs. It places the
// guest's memory, checks the CPU, renderer, controller and audio translations, then draws a test scene, green if all
// passed and red if not, until Back. The details are in nsmbu.log beside the .xex.

#include <stdbool.h>
#include <stdint.h>

#include "guest_memory.h"
#include "render/d3d9_device.h"
#include "selftest.h"
#include "test_scene.h"
#include "x360_memory_map.h"
#include "xsdk/log.h"

static bool check_translations(void)
{
	const uint32_t failed = selftest_run(X360_MEM2_BASE);
	for (uint32_t bit = 0; bit < SELFTEST_COUNT; bit++)
		xsdk_log_write("%s: %s", failed & 1u << bit ? "FAIL" : "PASS", selftest_name(bit));
	return !failed;
}

int main(void)
{
	xsdk_log_write("nsmbu: stage 0, press Back to end");
	guest_memory_log_free("at start");
	const bool memory_passed = guest_memory_init();
	guest_memory_log_free("after the guest's regions");
	// The checks write to MEM2, so they need it.
	const bool passed = memory_passed && check_translations();
	xsdk_log_write("nsmbu: stage 0 %s", passed ? "passed" : "FAILED");

	D3D9Device device;
	if (!NT_SUCCESS(d3d9_device_open(&device)))
		return 1;
	const bool drawn = test_scene_run(&device, passed);
	d3d9_device_close(&device);
	return passed && drawn ? 0 : 1;
}
