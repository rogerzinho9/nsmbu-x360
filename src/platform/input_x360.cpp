// Replaces the runtime's SDL input (nsmbu-recomp/runtime/src/platform/input_sdl.cpp): controller n is player n.
// Still missing, and not faked: rumble, the on-screen keyboard and tilting with the right stick.
#include "input/input.h"

#include <algorithm>
#include <cmath>
#include <iterator>

#include "pad_map.h"
#include "xsdk/log.h"

namespace input {
namespace {

bool read_pad(int player, PadMapState &state)
{
	INPUT_STATE raw{};
	if (player < 0 || player >= kMaxPlayers || XamInputGetState((uint32_t)player, 0, &raw) != ERROR_SUCCESS)
		return false;
	pad_map(&raw.gamepad, &state);
	return true;
}

}

void init() {}

PadState read(int player)
{
	PadState out;
	PadMapState pad;
	if (!read_pad(player, pad))
		return out;
	out.buttons = pad.buttons;
	out.lx = pad.left_x;
	out.ly = pad.left_y;
	out.rx = pad.right_x;
	out.ry = pad.right_y;
	return out;
}
PadState read() { return read(0); }

bool controller_connected(int player)
{
	PadMapState pad;
	return read_pad(player, pad);
}
std::string controller_name(int player) { return controller_connected(player) ? "Xbox 360 Controller" : ""; }
std::vector<ControllerDevice> controllers()
{
	std::vector<ControllerDevice> found;
	for (int player = 0; player < kMaxPlayers; player++)
		if (controller_connected(player))
			found.push_back({ (uint32_t)player + 1, controller_name(player), player });
	return found;
}
// The console's own ring of light says who is who.
void assign_controller(int, uint32_t) {}

void set_touch(bool, float, float) {}
void release_keys() {}
void held_keys(bool *keys) { std::fill_n(keys, 256, false); }
bool has_rumble() { return false; }
void stop_rumble_now() {}

// Scripting is a PC feature.
bool scripting_connect_player(int) { return false; }
bool scripting_disconnect_player(int) { return false; }
bool scripting_owns_player(int) { return false; }

void prompt_text(const std::u16string &initial, int, std::function<void(bool, std::u16string)> done)
{
	xsdk_log_write("input: the on-screen keyboard isn't done yet; cancelled");
	done(false, initial);
}

}
