// The game: places its memory, loads its data from game:\game, and starts its main thread. The order is that of
// nsmbu-recomp/runtime/src/main.cpp, less what a console has no use for. The log is nsmbu_game.log beside the .xex.
#include <cstdint>
#include <cstdlib>
#include <string>
#include <thread>

#include "core/env.h"
#include "core/game_folder.h"
#include "core/install_paths.h"
#include "core/runtime.h"
#include "gfx/renderer.h"
#include "fault_log.h"
#include "guest_memory.h"
#include "hooks/interp.h"
#include "mods/content.h"
#include "mods/packages.h"
#include "platform/save_x360.h"
#include "recomp_table.h"
#include "x360_memory_map.h"
#include "xsdk/log.h"

void mem_setup_heaps(uint32_t data_end);
void mem_init_data_imports(uint32_t alloc_slot, uint32_t alloc_ex_slot, uint32_t free_slot);

namespace {

constexpr uint32_t kFopenMax = 20;

bool init_data_imports()
{
	uint32_t alloc = 0, alloc_ex = 0, release = 0;
	for (unsigned i = 0; i < g_recomp_import_count; i++) {
		const RecompImport &import = g_recomp_imports[i];
		if (import.is_func)
			continue;
		// tools/decompile.py puts them here; code translated without it has them in physical memory.
		if (import.addr - X360_DATA_IMPORTS_BASE >= X360_DATA_IMPORTS_BYTES) {
			xsdk_log_write("FAIL: data import %s is at 0x%08X; run tools/decompile.py again", import.name,
				(unsigned)import.addr);
			return false;
		}
		const std::string name = import.name;
		if (name == "MEMAllocFromDefaultHeap")
			alloc = import.addr;
		else if (name == "MEMAllocFromDefaultHeapEx")
			alloc_ex = import.addr;
		else if (name == "MEMFreeToDefaultHeap")
			release = import.addr;
		else if (name == "__gh_FOPEN_MAX")
			st32(import.addr, kFopenMax);
		else if (name == "environ")
			st32(import.addr, import.addr + 0x10);
	}
	mem_init_data_imports(alloc, alloc_ex, release);
	return true;
}

bool load_game(LoadedModule &module)
{
	install_paths::bootstrap();
	// After it, as it sets the folder too.
	save_open();
	mods::content::set_game_root(config::game_dir);
	mods::packages::initialize();
	if (const std::string why = game_folder::unusable_reason(config::game_dir); !why.empty()) {
		xsdk_log_write("FAIL: %s", why.c_str());
		return false;
	}
	mem::init();
	const std::string rpx = config::rpx_path();
	if (!load_rpx(rpx, module)) {
		xsdk_log_write("FAIL: cannot read %s", rpx.c_str());
		return false;
	}
	if (module.entry != g_recomp_entry_point) {
		xsdk_log_write("FAIL: %s is not the build this title was made from (entry 0x%08X, not 0x%08X)", rpx.c_str(),
			(unsigned)module.entry, (unsigned)g_recomp_entry_point);
		return false;
	}
	xsdk_log_write("PASS: loaded %s, %s, data to 0x%08X", rpx.c_str(), g_guest_build_label, (unsigned)module.data_end);
	return true;
}

uint32_t make_argv()
{
	const uint32_t argv = mem::runtime_alloc(16), name = mem::runtime_alloc(16);
	mem::write_cstr(name, config::kRpxName, 16);
	st32(argv, name);
	return argv;
}

}

int main(int argc, char **argv)
{
	// Each line goes out before the next thing runs, so the last one says where a hang or crash was.
	(void)setenv("NSMBU_LOG_SYNC", "1", 0);
	xsdk_log_write("nsmbu: the game, %u functions", g_recomp_func_count);
	fault_log_open();
	guest_memory_log_free("at start");
	if (!guest_memory_init())
		return 1;
	guest_memory_log_free("after the guest's regions");
	env::apply_saved();
	// The game's own 60 frames a second, with none made between them.
	interp::set_mode(0);
	render::choose(argc, argv);

	LoadedModule module{};
	if (!load_game(module))
		return 1;
	dispatch::init();
	if (!init_data_imports())
		return 1;
	mem_setup_heaps(module.data_end);
	threads::init(module);
	const uint32_t guest_argv = make_argv();
	render::init();
	guest_memory_log_free("before the game's main thread");

	// From here on a thread of its own writes the log: a line took the stick some 10 ms, and a report has ten of them, which
	// stopped the picture for a tenth of a second every two.
	if (!xsdk_log_set_async(true))
		xsdk_log_write("log: no thread to write it, so each line is waited for");
	std::thread([module, guest_argv] {
		threads::run_main(module, 1, guest_argv);
		LOG("[boot] the game's main thread returned");
		std::exit(0);
	}).detach();
	render::run_main_loop();
	return 0;
}
