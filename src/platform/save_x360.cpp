#include "save_x360.h"

#include <mutex>
#include <sys/stat.h>

#include "core/runtime.h"
#include "xsdk/kernel.h"
#include "xsdk/log.h"
#include "xsdk/xam.h"

namespace {

constexpr uint32_t kWaitMs = 10000;

// XAM writes into it while a call runs, so it stays here.
XsdkSave g_save;
bool g_mounted;
std::mutex g_mutex;

}

void save_open()
{
	uint32_t result = xsdk_save_mount(&g_save, XSDK_XAM_USER_NONE, "save", "nsmbu",
		(const uint16_t *)u"New Super Mario Bros. U");
	if (result == ERROR_IO_PENDING)
		result = xsdk_save_wait(&g_save, kWaitMs);
	if (result != ERROR_SUCCESS) {
		xsdk_log_write("[save] no save package (0x%08X): saves go beside the .xex", (unsigned)result);
		return;
	}
	g_mounted = true;
	config::save_dir = "save:";
	(void)mkdir("save:/common", 0777);
	(void)mkdir("save:/user", 0777);
	xsdk_log_write("[save] package %s", g_save.disposition == XSDK_SAVE_CREATED ? "made" : "opened");
}

void save_flush()
{
	const std::lock_guard lock(g_mutex);
	if (!g_mounted)
		return;
	xsdk_xam_prepare(&g_save.overlapped);
	uint32_t result = xsdk_xam_returned(&g_save.overlapped, XamContentFlush(g_save.drive, &g_save.overlapped));
	if (result == ERROR_IO_PENDING)
		result = xsdk_xam_wait(&g_save.overlapped, kWaitMs, nullptr);
	if (result != ERROR_SUCCESS)
		LOG("[save] the package was not flushed: 0x%08X", (unsigned)result);
}
