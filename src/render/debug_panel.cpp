#include "debug_panel.h"

#include <algorithm>
#include <chrono>
#include <cstdio>

#include "core/runtime.h"
#include "guest_memory.h"
#include "shader_cache.h"
#include "texture_cache.h"
#include "vertex_stream.h"
#include "x360_memory_map.h"
#include "xsdk/kernel.h"
#include "xsdk/log.h"
#include "xsdk/text.h"

DebugCounts g_debug_counts;
uint64_t g_debug_waited_for_game;
uint64_t g_debug_stages[STAGE_COUNT], g_debug_stage_began;
uint64_t g_debug_gpu_waits, g_debug_reads;

namespace {

enum Shown { NOTHING, WHOLE, ONE_LINE, SHOWN_COUNT };
// A television may cut a twentieth of the picture off at each side.
constexpr int32_t LEFT = 64, TOP = 36;
constexpr uint32_t WHITE = 0xFFFFFFFF, GREEN = 0xFF60FF60, YELLOW = 0xFFFFE040, RED = 0xFFFF6050, SHADOW = 0xFF000000;
constexpr double TICKS_PER_MS = 50000;
constexpr uint64_t NANOSECONDS = 1000000000, WINDOW = NANOSECONDS / 2;
// How many windows go by from a line in the log to the next.
constexpr uint32_t WINDOWS_PER_LOG = 10;
constexpr uint16_t BOTH_STICKS = INPUT_GAMEPAD_LEFT_THUMB | INPUT_GAMEPAD_RIGHT_THUMB;

bool g_open;
uint32_t g_shown = NOTHING;
char g_first[64], g_rest[768];
// Only in the log.
char g_parts[320];
uint32_t g_color = WHITE;

// Of the window being measured.
uint64_t g_window_began, g_last_frame, g_longest, g_shortest, g_present, g_waited_before;
uint32_t g_frames, g_windows;
DebugCounts g_counts_before;
uint64_t g_stages_before[STAGE_COUNT], g_gpu_waits_before, g_reads_before;

uint64_t now()
{
	return (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(
		std::chrono::steady_clock::now().time_since_epoch()).count();
}

void read_buttons()
{
	static bool held, there[4];
	static uint32_t looked_for;
	bool pressed = false;
	// Of the controllers that aren't there, one is asked for in a frame.
	looked_for = (looked_for + 1) % 4;
	for (uint32_t player = 0; player < 4; player++) {
		if (!there[player] && player != looked_for)
			continue;
		INPUT_STATE state{};
		there[player] = XamInputGetState(player, 0, &state) == ERROR_SUCCESS;
		pressed |= there[player] && (state.gamepad.buttons & BOTH_STICKS) == BOTH_STICKS;
	}
	if (pressed && !held)
		g_shown = (g_shown + 1) % SHOWN_COUNT;
	held = pressed;
}

void put(int32_t y, uint32_t color, const char *text)
{
	xsdk_text_draw(LEFT + 2, y + 2, 1, SHADOW, text);
	xsdk_text_draw(LEFT, y, 1, color, text);
}

void write_lines(uint64_t spent)
{
	const double frames = g_frames, ms = (double)spent / frames / 1e6;
	const uint64_t waited = g_debug_waited_for_game - g_waited_before;
	const double game = (double)waited / frames / 1e6, present = (double)g_present / frames / 1e6;
	const auto each = [&](uint32_t DebugCounts::*count) {
		return (unsigned)((g_debug_counts.*count - g_counts_before.*count) / g_frames);
	};
	const auto ticks = [&](uint64_t total, uint64_t before) {
		return (double)(total - before) / TICKS_PER_MS / frames;
	};
	const auto stage = [&](DebugStage which) { return ticks(g_debug_stages[which], g_stages_before[which]); };
	const GuestMemoryUse memory = guest_memory_use();
	const ShaderCounts shaders = shader_cache_counts();
	snprintf(g_first, sizeof g_first, "FPS %.1f   %.1f ms", 1000 / ms, ms);
	g_color = ms <= 34.5 ? GREEN : ms <= 50 ? YELLOW : RED;
	snprintf(g_rest, sizeof g_rest,
		"min %.1f  max %.1f ms\n"
		"render %.1f  GPU/tela %.1f  espera o jogo %.1f ms\n"
		"comandos %.1f  shaders %.1f  texturas %.1f  telas %.1f\n"
		"vertices %.1f  desenho %.1f  espera GPU %.1f  disco %.1f\n"
		"desenhos %u  poupados %u  passagens %u\n"
		"vertices %u\n"
		"MEM2 %.1f / %u MB  (pico %.1f)\n"
		"livre %u MB  texturas %.1f MB  vertices %.1f MB\n"
		"shaders %u  feitos na hora %u  falhas %u",
		(double)g_shortest / 1e6, (double)g_longest / 1e6, std::max(ms - present - game, 0.0), present, game,
		std::max(stage(STAGE_COMMANDS) - game, 0.0), stage(STAGE_ATTRIBUTES) + stage(STAGE_SHADERS) + stage(STAGE_LIGHTS),
		stage(STAGE_TEXTURES), stage(STAGE_TARGETS), stage(STAGE_INDICES) + stage(STAGE_VERTICES),
		stage(STAGE_STATES) + stage(STAGE_CONSTANTS) + stage(STAGE_DRAW), ticks(g_debug_gpu_waits, g_gpu_waits_before),
		ticks(g_debug_reads, g_reads_before),
		each(&DebugCounts::draws), each(&DebugCounts::kept), each(&DebugCounts::passes), each(&DebugCounts::vertices),
		memory.used_kb / 1024.0, (unsigned)(X360_MEM2_COMMIT_BYTES >> 20), memory.most_kb / 1024.0, (unsigned)memory.free_mb,
		texture_cache_bytes() / 1048576.0, vertex_stream_kept_bytes() / 1048576.0, (unsigned)shaders.made,
		(unsigned)shaders.compiled, (unsigned)shaders.failed);
	snprintf(g_parts, sizeof g_parts,
		"atributos %.2f  achar shader %.2f  luzes %.2f  indices %.2f  copiar vertices %.2f  estados %.2f  constantes %.2f  "
		"desenhar %.2f ms; constantes %u  instancias %u",
		stage(STAGE_ATTRIBUTES), stage(STAGE_SHADERS), stage(STAGE_LIGHTS), stage(STAGE_INDICES), stage(STAGE_VERTICES),
		stage(STAGE_STATES), stage(STAGE_CONSTANTS), stage(STAGE_DRAW), each(&DebugCounts::constants), each(&DebugCounts::instances));
}

// What a frame that stopped the picture was at, whether the panel is shown or not. The first many of them only.
void log_slow(uint64_t spent)
{
	constexpr uint64_t SLOW = 100'000'000;
	constexpr uint32_t LOGGED_MOST = 150;
	static uint32_t logged;
	static uint64_t stages[STAGE_COUNT], waited, reads;
	if (spent >= SLOW && logged < LOGGED_MOST) {
		logged++;
		const auto ms = [&](DebugStage stage) { return (unsigned)((double)(g_debug_stages[stage] - stages[stage]) / TICKS_PER_MS); };
		LOG("[x360] slow frame, %u ms: waiting for the game %u, shaders %u, textures %u, buffers %u, vertices %u, drawing %u, commands %u, ending %u; "
			"%u of it reading textures", (unsigned)(spent / 1000000), (unsigned)((g_debug_waited_for_game - waited) / 1000000),
			ms(STAGE_ATTRIBUTES) + ms(STAGE_SHADERS) + ms(STAGE_LIGHTS), ms(STAGE_TEXTURES), ms(STAGE_TARGETS),
			ms(STAGE_INDICES) + ms(STAGE_VERTICES), ms(STAGE_STATES) + ms(STAGE_CONSTANTS) + ms(STAGE_DRAW),
			ms(STAGE_COMMANDS), ms(STAGE_SHOW), (unsigned)((double)(g_debug_reads - reads) / TICKS_PER_MS));
	}
	std::copy_n(g_debug_stages, STAGE_COUNT, stages);
	waited = g_debug_waited_for_game;
	reads = g_debug_reads;
}

}

void debug_panel_open()
{
	const NTSTATUS status = xsdk_text_open();
	g_open = NT_SUCCESS(status);
	if (!g_open)
		xsdk_log_write("panel: no font, so no panel: 0x%08X", (unsigned)status);
}

bool debug_panel_draw()
{
	if (!g_open)
		return false;
	read_buttons();
	if (g_shown == NOTHING || !g_first[0])
		return false;
	put(TOP, g_color, g_first);
	if (g_shown == WHOLE)
		put(TOP + XSDK_TEXT_CELL_HEIGHT, WHITE, g_rest);
	return true;
}

void debug_panel_end_frame(uint64_t present_nanoseconds)
{
	const uint64_t time = now();
	if (!g_last_frame) {
		g_last_frame = g_window_began = time;
		g_shortest = ~0ull;
		return;
	}
	const uint64_t frame = time - g_last_frame;
	g_last_frame = time;
	log_slow(frame);
	g_longest = std::max(g_longest, frame);
	g_shortest = std::min(g_shortest, frame);
	g_present += present_nanoseconds;
	g_frames++;
	if (time - g_window_began < WINDOW)
		return;
	write_lines(time - g_window_began);
	if (g_windows++ % WINDOWS_PER_LOG == 0) {
		char line[sizeof g_rest];
		std::replace_copy(g_rest, g_rest + sizeof g_rest, line, '\n', ';');
		LOG("[panel] %s; %s", g_first, line);
		LOG("[panel] partes: %s", g_parts);
	}
	g_window_began = time;
	g_longest = g_present = 0;
	g_shortest = ~0ull;
	g_frames = 0;
	g_counts_before = g_debug_counts;
	g_waited_before = g_debug_waited_for_game;
	std::copy_n(g_debug_stages, STAGE_COUNT, g_stages_before);
	g_gpu_waits_before = g_debug_gpu_waits;
	g_reads_before = g_debug_reads;
}
