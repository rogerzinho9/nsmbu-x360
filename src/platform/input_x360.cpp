// Replaces the runtime's SDL input (nsmbu-recomp/runtime/src/platform/input_sdl.cpp): controller n is player n.
// What each button does is in remote_buttons.h, for the Wii Remote, and here for the GamePad. Still missing, and not faked:
// the on-screen keyboard.
#include "input/input.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <iterator>
#include <mutex>
#include <thread>

#include "course_menu.h"
#include "hle/pad_players.h"
#include "input/input_map.h"
#include "input/motion/motion.h"
#include "input/rumble.h"
#include "input_steps.h"
#include "pad_map.h"
#include "rumble_hold.h"
#include "x360_threads.h"
#include "xsdk/log.h"
#include "xsdk/thread.h"

namespace input {
namespace {

PressLatch g_latch[kMaxPlayers];
std::atomic<bool> g_there[kMaxPlayers];
std::atomic<bool> g_rumble_over{ false };

bool set_motors(int player, bool on)
{
	// The Wii port's strengths, found on the console.
	INPUT_VIBRATION speeds{};
	if (on) {
		speeds.left_motor_speed = 0x8000;
		speeds.right_motor_speed = 0xC000;
	}
	return XamInputSetState((uint32_t)player, 0, &speeds) == ERROR_SUCCESS;
}

// The runtime knows what the game asked of the Wii Remote's motor and of the GamePad's; one the game forgot counts as off.
void turn_motors(int player, uint32_t now)
{
	constexpr uint64_t LOOK_US = 8000;
	static RumbleHold holds[kMaxPlayers];
	static int told;
	const RumbleHold::Order order = holds[player].step(rumble::host_level(player, LOOK_US) > 0.0f, now);
	if (order == RumbleHold::NOTHING)
		return;
	const bool done = set_motors(player, order == RumbleHold::START);
	if (told < 10) {
		told++;
		xsdk_log_write("[rumble] player %d %s%s", player + 1, order == RumbleHold::START ? "on" : "off", done ? "" : ", failed");
	}
}

// The game looks at the controllers once a step, and a step can take a third of a second on the map: what was pressed and
// let go of between two looks was never seen. This one looks all the time.
void watch_buttons()
{
	constexpr uint32_t PERIOD_MS = 8;
	x360_place_thread(X360_HARDWARE_CLOCK);
	// The motors keep the last speed they were given, also once the game is gone.
	std::atexit(stop_rumble_now);
	for (;;) {
		const uint32_t now = (uint32_t)std::chrono::duration_cast<std::chrono::milliseconds>(
			std::chrono::steady_clock::now().time_since_epoch()).count();
		for (int player = 0; player < kMaxPlayers; player++) {
			INPUT_STATE raw{};
			if (g_there[player].load(std::memory_order_relaxed) && XamInputGetState((uint32_t)player, 0, &raw) == ERROR_SUCCESS)
				g_latch[player].seen(raw.gamepad.buttons);
			if (g_there[player].load(std::memory_order_relaxed) && !g_rumble_over.load(std::memory_order_relaxed))
				turn_motors(player, now);
		}
		xsdk_thread_sleep(PERIOD_MS);
	}
}

bool read_pad(int player, PadMapState &state)
{
	INPUT_STATE raw{};
	if (player < 0 || player >= kMaxPlayers)
		return false;
	static std::once_flag watched;
	std::call_once(watched, [] { std::thread(watch_buttons).detach(); });
	const bool there = XamInputGetState((uint32_t)player, 0, &raw) == ERROR_SUCCESS;
	g_there[player].store(there, std::memory_order_relaxed);
	if (!there)
		return false;
	raw.gamepad.buttons |= g_latch[player].held();
	pad_map(&raw.gamepad, &state);
	return true;
}

}

void init() {}

void step_done()
{
	for (PressLatch &latch : g_latch)
		latch.step();
}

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
	// The right stick and the triggers tilt what moves with the controller.
	static std::once_flag bound;
	std::call_once(bound, [] { motion::set_tilt_bound(true); });
	if (player == 0 && gamepad_is_player_one()) {
		// The Wii Remote's are logged by the runtime.
		static std::atomic<uint32_t> before;
		const uint32_t pressed = out.buttons & ~before.exchange(out.buttons);
		if (pressed)
			xsdk_log_write("[pad] gamepad press %08X", (unsigned)pressed);
	}
	const bool playing = !input_map::menu_navigation() && !course_menu_open();
	if (playing) {
		out.buttons &= ~(kZL | kZR);
		out.rx = std::clamp(out.rx + pad.tilt, -1.0f, 1.0f);
	} else if (player == 0 && gamepad_is_player_one()) {
		// On the GamePad B opens the map's items and L looks around: X and Y do too, as with the Wii Remote.
		out.buttons |= (out.buttons & kX ? kB : 0u) | (out.buttons & kY ? kL : 0u);
	}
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
bool has_rumble() { return true; }
void stop_rumble_now()
{
	g_rumble_over.store(true, std::memory_order_relaxed);
	for (int player = 0; player < kMaxPlayers; player++)
		if (g_there[player].load(std::memory_order_relaxed))
			(void)set_motors(player, false);
}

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
