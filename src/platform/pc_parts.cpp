// What the runtime asks of its PC parts (settings overlay, window, text entry, crash reports), answered for a console
// that has none of them. Nothing the game itself calls belongs here.
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "Cafe/HW/Latte/Renderer/Renderer.h"
#include "core/build_info.h"
#include "core/runtime.h"
#include "gfx/renderer.h"
#include "hooks/collision_wireframe.h"
#include "overlay/hostui.h"
#include "overlay/overlay.h"
#include "overlay/settings.h"
#include "overlay/text_entry.h"
#include "xsdk/system.h"

namespace build {
const char *version() { return "x360"; }
const char *commit() { return ""; }
}

// Only its type is asked for, to choose how the parsers lay out resources; ours follow Vulkan's.
std::unique_ptr<Renderer> g_renderer = std::make_unique<Renderer>(RendererAPI::Vulkan);
void select_decompiler_api(render::Api) {}
void cemu_shim_log(const std::string &message) { LOG("[decompiler] %s", message.c_str()); }

namespace collision_wireframe {
void capture(Cpu *) {}
}

namespace hostui {
// Whoever posts wants another thread than the game's to do it; there is no window thread, so it runs here.
void post(std::function<void()> fn) { fn(); }
// The one setting there is: the game's language is the console's. The runtime takes English for one the game's disc hasn't,
// and its Portuguese is Portugal's, the only one Nintendo made.
bool get(const char *name, std::string &value)
{
	if (strcmp(name, "language"))
		return false;
	// The Wii U's numbers, as the game asks for them, by XGetLanguage's. The Wii U has no Polish.
	static const uint8_t languages[] = { 1, 1, 0, 3, 2, 5, 4, 7, 11, 9, 6, 1, 10 };
	uint32_t console = xsdk_system_language();
	// For X360 Mobile, whose console is an English one: a file beside the .xex with another of XGetLanguage's numbers.
	if (FILE *const file = fopen("game:\\language.txt", "r")) {
		unsigned other;
		if (fscanf(file, "%u", &other) == 1)
			console = other;
		fclose(file);
	}
	value = std::to_string(console < sizeof languages ? languages[console] : 1);
	LOG("[x360] the console's language is %u, the game's %s", (unsigned)console, value.c_str());
	return true;
}
void set(const char *, const std::string &) {}
void reload_settings() {}
bool run_in_background() { return true; }
bool app_focused() { return true; }
}

namespace settings {
bool apply(const char *, const std::string &) { return false; }
}

namespace overlay {
bool is_open() { return false; }
const char *settings_tab() { return ""; }
std::vector<Item> items() { return {}; }
void script_open(const char *) {}
void script_close() {}
bool script_click_item(const char *) { return false; }
bool script_click_at(float, float) { return false; }
}

namespace text_entry {
// False sends the game's keyboard to input::prompt_text (src/platform/input_x360.cpp).
bool start(const Request &, Done) { return false; }
void dismiss() {}
}
