#!/usr/bin/env python3
"""Lays out nsmbu-recomp's runtime for the Xbox 360 in build/stage, leaving nsmbu-recomp as it is.

usage: tools/stage.py [OUTPUT]        NSMBU_RECOMP_DIR overrides ../nsmbu-recomp

The stage is links to upstream's files, except those this project replaces or edits. An include path can't do it:
upstream includes some headers relative to the file, which finds upstream's copy first. Every edit must match exactly
once, so an upstream update that moves the code stops here and not on the console.
"""
import os
import pathlib
import re
import shutil
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
RECOMP = pathlib.Path(os.environ.get("NSMBU_RECOMP_DIR", ROOT.parent / "nsmbu-recomp")).resolve()

# Upstream file -> this project's replacement.
REPLACED = {
    "include/ppc.h": "include/ppc.h",
    "src/platform/host.h": "include/platform/host.h",
    "src/core/write_watch.cpp": "src/platform/write_watch_x360.cpp",
    "src/audio/audio_out.cpp": "src/platform/audio_x360.cpp",
    "src/platform/input_sdl.cpp": "src/platform/input_x360.cpp",
    "src/hle/remote_hold.h": "src/platform/remote_buttons.h",
}

CONSTANTS = {
    "kMem2Start": "X360_LOW_HEAPS_BASE",
    "kMem2End": "X360_MEM2_BASE + X360_MEM2_BYTES",
    "kRuntimeStart": "X360_RUNTIME_BASE",
    "kRuntimeEnd": "X360_RUNTIME_BASE + X360_RUNTIME_BYTES",
    "kHostStart": "X360_RUNTIME_BASE + X360_RUNTIME_BYTES / 2",
    "kFixedStart": "X360_RUNTIME_BASE + X360_RUNTIME_BYTES - 0x10000",
    "kFgBucket": "X360_FG_BUCKET_BASE",
    "kFgBucketSize": "X360_FG_BUCKET_BYTES",
    "kMem1": "X360_MEM1_BASE",
    "kMem1Size": "X360_MEM1_BYTES",
}

# (pattern, replacement) per file.
EDITS = {
    "src/core/runtime.h": [(r"constexpr uint32_t %s = 0x[0-9A-F]+;" % name, "constexpr uint32_t %s = %s;" % (name, value))
                           for name, value in CONSTANTS.items()]
    + [(r'#include "ppc\.h"\n', '#include "ppc.h"\n#include "x360_memory_map.h"\n')],
    # main() places the guest's memory, before anything else can take its addresses.
    "src/core/core.cpp": [(r"void init\(\) \{\n#ifdef __APPLE__\n.*?\n\}\n\n(?=static std::mutex g_alloc_log_m;)",
                           "void init() {\n"
                           '    if (!guest_memory_ready()) fatal("the guest\'s memory was not placed");\n'
                           '    LOG("[mem] guest addresses are host addresses");\n'
                           "}\n\n"),
                          # The code stays out of memory (include/x360_memory_map.h), so it isn't unpacked either; nor
                          # are symbols and relocations, which the loader only drops.
                          (r"        sec\.size = be32\(sh \+ 20\);\n",
                           "        sec.size = be32(sh + 20);\n"
                           "        if (sec.type != 0x80000004 && (sec.addr < mem::kMem2Start || sec.addr >= mem::kMem2End)) continue;\n"),
                          # Its pages are new, and so 0 already: to write that would give memory to those nothing uses.
                          (r"    if \(mem2_lo < mem2_hi\) memset\(mem::ptr\(mem2_lo\), 0, mem2_hi - mem2_lo\);\n", ""),
                          (r"            memset\(mem::ptr\(sec\.addr\), 0, sec\.size\);\n", ""),
                          (r"    memset\(ptr\(start\), 0, size\);\n",
                           "    guest_heap_commit(start, size);\n    memset(ptr(start), 0, size);\n"),
                          (r"constexpr uint32_t kTextSize = 0x01000000;", "constexpr uint32_t kTextSize = X360_GUEST_TEXT_BYTES;"),
                          # A place for each of the code's instructions took 11 MB for 84 thousand functions: a table of
                          # these alone, by their address, has a third of its places taken.
                          (r"static PpcFunc\* g_text_table;\n",
                           "struct TextFunc { std::atomic<uint32_t> addr; std::atomic<PpcFunc> fn; };\n"
                           "static constexpr uint32_t kTextBits = 18, kTextPlaces = 1u << kTextBits;\n"
                           "static TextFunc* g_text_table;\n"
                           "static uint32_t g_text_count;\n"
                           "static inline uint32_t text_place(uint32_t addr) { return ((addr >> 2) * 2654435761u) >> (32 - kTextBits); }\n"),
                          (r"\(PpcFunc\*\)calloc\(kTextSize / 4, sizeof\(PpcFunc\)\)",
                           "(TextFunc*)calloc(kTextPlaces, sizeof(TextFunc))"),
                          (r"        g_text_table\[\(addr - kTextBase\) >> 2\] = fn;\n        return;\n",
                           "        addr &= ~3u;\n"
                           "        std::unique_lock lk(g_other_mutex);\n"
                           "        uint32_t at = text_place(addr);\n"
                           "        while (const uint32_t there = g_text_table[at].addr.load(std::memory_order_relaxed)) {\n"
                           "            if (there == addr) break;\n"
                           "            at = (at + 1) % kTextPlaces;\n"
                           "        }\n"
                           "        if (!g_text_table[at].addr.load(std::memory_order_relaxed) && ++g_text_count > kTextPlaces / 2)\n"
                           '            fatal("more functions than their table holds");\n'
                           "        g_text_table[at].fn.store(fn, std::memory_order_release);\n"
                           "        g_text_table[at].addr.store(addr, std::memory_order_release);\n"
                           "        return;\n"),
                          (r"    if \(addr - kTextBase < kTextSize\) return g_text_table\[\(addr - kTextBase\) >> 2\];\n",
                           "    if (addr - kTextBase < kTextSize) {\n"
                           "        addr &= ~3u;\n"
                           "        for (uint32_t at = text_place(addr);; at = (at + 1) % kTextPlaces) {\n"
                           "            const uint32_t there = g_text_table[at].addr.load(std::memory_order_acquire);\n"
                           "            if (there == addr) return g_text_table[at].fn.load(std::memory_order_relaxed);\n"
                           "            if (!there) return nullptr;\n"
                           "        }\n"
                           "    }\n"),
                          (r'#include "core/runtime\.h"\n', '#include "core/runtime.h"\n#include "guest_memory.h"\n')],
    "src/core/threads.cpp": [(r"    static std::once_flag tick;\n",
                              "    // call_once takes a lock each time in this C++ library.\n    static std::atomic<bool> ticks;\n"
                              "    static std::once_flag tick;\n    if (!ticks.load(std::memory_order_acquire))\n"),
                             (r"        if \(env::WATCH_MEM\(\)\) std::thread\(mem_watch_thread\)\.detach\(\);\n",
                              "        if (env::WATCH_MEM()) std::thread(mem_watch_thread).detach();\n"
                              "        ticks.store(true, std::memory_order_release);\n"),
                             (r'#include "core/runtime\.h"\n', '#include "core/runtime.h"\n#include "x360_math.h"\n'),
                             (r"\(\(unsigned __int128\)ns \* kTicksPerSec / 1000000000ull\)",
                              "x360_mul_div(ns, kTicksPerSec, 1000000000ull)"),
                             (r"\(\(unsigned __int128\)t \* 1000000000ull / timebase::kTicksPerSec\)",
                              "x360_mul_div(t, 1000000000ull, timebase::kTicksPerSec)"),
                             (r'#include "platform/sleep\.h"\n', '#include "platform/sleep.h"\n#include "x360_threads.h"\n'),
                             (r'host::set_thread_name\("sched tick"\);',
                              'host::set_thread_name("sched tick");\n    x360_place_thread(X360_HARDWARE_CLOCK);'),
                             (r'host::set_thread_name\("alarm"\);',
                              'host::set_thread_name("alarm");\n    x360_place_thread(X360_HARDWARE_CLOCK);'),
                             (r'host::set_thread_name\(name\.empty\(\) \? "guest" : name\.c_str\(\)\);',
                              'host::set_thread_name(name.empty() ? "guest" : name.c_str());\n    x360_place_guest_thread(ht->core);'),
                             # Stacks are committed whole here, and the game starts many threads.
                             (r"pthread_attr_setstacksize\(&attr, 64 << 20\);",
                              "pthread_attr_setstacksize(&attr, X360_GUEST_THREAD_STACK_BYTES);"),
                             # For save states, which walk a thread's host stack; xsdk doesn't give its bounds. As on
                             # Windows, upstream then parks threads another way.
                             (r"    pthread_attr_t attr; pthread_getattr_np\(.*?\n.*?\n    uintptr_t lo=\(uintptr_t\)stack, hi=lo\+size;\n",
                              "    return;\n    uintptr_t hi = 0, lo = 0;\n")],
    "src/gx2/gx2_core.cpp": [(r'host::set_thread_name\("GX2 render"\);',
                              'host::set_thread_name("GX2 render");\n    x360_place_thread(X360_HARDWARE_RENDER);'),
                             (r'#include "vsync_pacing\.h"\n', '#include "vsync_pacing.h"\n#include "x360_threads.h"\n'),
                             (r'#include "core/runtime\.h"\n', '#include "core/runtime.h"\n#include "x360_math.h"\n'),
                             (r"\(\(unsigned __int128\)vsync_period_ns\(\) \* timebase::kTicksPerSec / 1000000000ull\)",
                              "x360_mul_div(vsync_period_ns(), timebase::kTicksPerSec, 1000000000ull)")],
}

# The queue to the render thread took two locks a command, and the game sends some ten thousand a frame: commands gather
# on the game's side first. Most write a few registers, which is all that is left of that here: which kinds changed is for the
# PC's renderer and its profiler to know.
EDITS["src/gx2/gx2_core.cpp"] += [
    (r"static void enqueue\(Op op, const uint32\* payload, uint32 n\) \{.*?\n\}\n(?=static|\n|enum)",
     '''// For the few instructions of a command: a mutex takes some hundred, and there are ten thousand commands a frame.
struct ShortLock {
    std::atomic<uint32>& taken;
    explicit ShortLock(std::atomic<uint32>& t) : taken(t) {
        for (uint32 tries = 1; taken.exchange(1, std::memory_order_acquire); tries++)
            // The one that has it may be waiting for room, or for this very core.
            if (tries % 64 == 0) std::this_thread::sleep_for(std::chrono::microseconds(100));
    }
    ~ShortLock() { taken.store(0, std::memory_order_release); }
};
static constexpr size_t kGatheredWords = 1024;
static uint32 g_q_gathered[kGatheredWords];
static size_t g_q_gathered_count;
static std::atomic<uint32> g_q_gathered_taken;
static uint32 g_q_last = OP_NOP;
static std::atomic<bool> g_q_started;

static void enqueue(Op op, const uint32* payload, uint32 n) {
    // call_once takes a lock each time in this C++ library.
    if (__builtin_expect(!g_q_started.load(std::memory_order_acquire), 0)) {
        static std::once_flag once;
        std::call_once(once, [] { std::thread(render_thread_main).detach(); });
        g_q_started.store(true, std::memory_order_release);
    }
    ShortLock gathered(g_q_gathered_taken);
    g_q_last = op;
    const bool waits = op == OP_FLUSH || op == OP_DRAW_DONE || op == OP_SWAP || op == OP_FENCE || op == OP_COPY_TO_SCAN;
    const uint32 header = op | (n << 8);
    const bool fits = g_q_gathered_count + 1 + n <= kGatheredWords;
    if (fits) {
        uint32* const to = &g_q_gathered[g_q_gathered_count];
        to[0] = header;
        for (uint32 i = 0; i < n; i++) to[i + 1] = payload[i];
        g_q_gathered_count += 1 + n;
        if (!waits) return;
    }
    std::unique_lock<std::mutex> lk(g_q_mutex);
    g_q_space_cv.wait(lk, [] { return g_q_pending.size() <= kQResumeWords; });
    g_q_pending.insert(g_q_pending.end(), g_q_gathered, g_q_gathered + g_q_gathered_count);
    g_q_gathered_count = 0;
    if (!fits) {
        if (!waits && 1 + n <= kGatheredWords / 2) {
            g_q_gathered[0] = header;
            for (uint32 i = 0; i < n; i++) g_q_gathered[i + 1] = payload[i];
            g_q_gathered_count = 1 + n;
        } else {
            g_q_pending.push_back(header);
            g_q_pending.insert(g_q_pending.end(), payload, payload + n);
        }
    }
    g_swaps_queued += op == OP_SWAP;
    if (g_q_waiting) g_q_cv.notify_one();
}
'''),
    (r"        if \(render::deferred_present_due\(\) && render::g_backend && render::g_backend->repeat_present\)\n"
     r"            render::g_backend->repeat_present\(\);\n        execute_one\(op, &words\[i \+ 1\], n\);\n",
     '''        x360_prefetch(&words[i + X360_AHEAD_BYTES / 4]);
        if (op == OP_SET_REGS && n) {
            apply_regs(words[i + 1], &words[i + 2], n - 1);
            i += 1 + n;
            continue;
        }
        execute_one(op, &words[i + 1], n);
'''),
    # The game swaps, then waits for the GPU before the next frame's logic. By then the swap is all that is left to do, and
    # it reads none of the game's memory: the game goes on when the render thread gets to it, not after the GPU's picture.
    (r"HLE\(gx2, GX2DrawDone\) \{\n    BlockingScope b;\n",
     '''static bool only_swap_left() {
    ShortLock gathered(g_q_gathered_taken);
    return g_render_thread && g_q_last == OP_SWAP;
}
static void wait_for_swap() {
    std::unique_lock<std::mutex> lk(g_q_mutex);
    while (g_swaps_reached < g_swaps_queued) {
        if (threads::reboot_killing()) {
            lk.unlock();
            threads::abort_for_reboot();
        }
        g_q_done_cv.wait_for(lk, std::chrono::milliseconds(2));
    }
}
HLE(gx2, GX2DrawDone) {
    if (only_swap_left() && nsmbu_course_goes_on()) {
        g_swap_waited_later = true;
        ret(c, 1);
        return;
    }
    BlockingScope b;
    if (only_swap_left()) {
        wait_for_swap();
        ret(c, 1);
        return;
    }
'''),
    (r"        render::swap\(\);\n        break;\n",
     '''        {
            std::lock_guard<std::mutex> lk(g_q_mutex);
            g_swaps_reached++;
            g_q_done_cv.notify_all();
        }
        render::swap();
        break;
'''),
    (r"static uint64_t g_fence_issued = 0, g_fence_done = 0;\n",
     "static uint64_t g_fence_issued = 0, g_fence_done = 0;\nstatic uint64_t g_swaps_queued = 0, g_swaps_reached = 0;\n"),
    # A batch cut short by an error may not have got to its swaps.
    (r"            g_q_work\.swap\(g_q_pending\);\n",
     "            g_q_work.swap(g_q_pending);\n            work_swaps = g_swaps_queued;\n"),
    (r"    for \(;;\) \{\n        \{\n            std::unique_lock<std::mutex> lk\(g_q_mutex\);\n            g_q_waiting = true;\n",
     "    uint64_t work_swaps = 0;\n    for (;;) {\n        {\n            std::unique_lock<std::mutex> lk(g_q_mutex);\n"
     "            g_q_waiting = true;\n"),
    (r"        g_q_work\.clear\(\);\n",
     "        g_q_work.clear();\n        if (g_swaps_reached < work_swaps) {\n            std::lock_guard<std::mutex> lk(g_q_mutex);\n"
     "            g_swaps_reached = work_swaps;\n        }\n"),
]

EDITS["src/mods/guest_mem.cpp"] = [(r"constexpr uint32_t %s = [^;]+;" % name, "constexpr uint32_t %s = %s;" % (name, value))
                                   for name, value in {
                                       "kMem2Start": "X360_LOW_HEAPS_BASE",
                                       "kMem2End": "X360_MEM2_BASE + X360_MEM2_BYTES",
                                       "kFgStart": "X360_FG_BUCKET_BASE",
                                       "kFgEnd": "X360_FG_BUCKET_BASE + X360_FG_BUCKET_BYTES",
                                       "kMem1Start": "X360_MEM1_BASE",
                                       "kMem1End": "X360_MEM1_BASE + X360_MEM1_BYTES",
                                   }.items()] + [(r'#include "ppc\.h"\n', '#include "ppc.h"\n#include "x360_memory_map.h"\n')]
# Merged draws' indices: the original's room for them is more than the whole runtime region here.
EDITS["src/gx2/draw_runs.h"] = [(r"constexpr uint32 kIndexScratchBytes = [^;]+;", "constexpr uint32 kIndexScratchBytes = 1 << 20;")]
# Saves are in a package, which keeps what is written once it is flushed.
EDITS["src/hle/fs.cpp"] = [
    (r'#include "core/runtime\.h"\n', '#include "core/runtime.h"\n#include "file_reads.h"\n#include "guest_memory.h"\n#include "save_x360.h"\n#include "sound_stream.h"\n'),
    # The sound archive's files, whose sounds stay in them.
    (r'    FILE\* f = fopen\(hp\.c_str\(\), m\.c_str\(\)\);\n',
     "    FILE* f = fopen(hp.c_str(), m.c_str());\n    if (m[0] == 'r') file_reads_whole(f);\n    sound_stream_opened(hp, f);\n"),
    (r"        fclose\(it->second\.f\);\n", "        file_reads_closing(it->second.f, it->second.path);\n        fclose(it->second.f);\n"),
    # The kernel fails a read into pages without memory, and a write from them; the game's own touch of them gets them some.
    (r"    if \(host::file_seek\(f, pos, SEEK_SET\) != 0\) return 0;\n    size_t n;\n",
     "    if (host::file_seek(f, pos, SEEK_SET) != 0) return 0;\n"
     "    if (dst < X360_VIRTUAL_END) guest_heap_commit(dst, size * count);\n    size_t n;\n"),
    (r"    FILE\* f = file\(arg\(c, 5\)\);\n    if \(!f \|\| size == 0\) \{ ret\(c, 0\); return; \}\n    size_t n;\n    \{\n        BlockingScope b;\n\n",
     "    FILE* f = file(arg(c, 5));\n    if (!f || size == 0) { ret(c, 0); return; }\n"
     "    if (dst < X360_VIRTUAL_END) guest_heap_commit(dst, size * count);\n    size_t n;\n    {\n        BlockingScope b;\n\n"),
    (r"        n = fwrite\(mem::ptr\(src\), ", "        guest_heap_commit(src, size * count);\n        n = fwrite(mem::ptr(src), "),
    (r"HLE\(nn_save, SAVEFlushQuota\) \{ ret\(c, 0\); \}", "HLE(nn_save, SAVEFlushQuota) { save_flush(); ret(c, 0); }")]
# The unpacker (src/yaz0.c) has the game's processor while it works, and gives it back while it waits for the disk.
EDITS["src/hle/fs.cpp"] += [(r"\Z", '''
extern "C" uint32_t yaz0_ready(const uint8_t* in, uint32_t bytes) {
    const uint32_t there = file_reads_ready(in, bytes, false);
    if (there) return there;
    BlockingScope b;
    return file_reads_ready(in, bytes, true);
}
''')]
# Whether a file of the game's is there, and its size, from memory (src/platform/content_index.h).
EDITS["src/hle/fs.cpp"] += [
    (r"    struct stat st;\n    if \(stat\(p\.c_str\(\), &st\) == 0\) return p;\n    static std::mutex mu;\n",
     "    struct stat st;\n    if (content_find(config::game_dir + \"/content\", p, nullptr) != CONTENT_UNKNOWN || stat(p.c_str(), &st) == 0) return p;\n"
     "    static std::mutex mu;\n"),
    (r"    if \(stat\(read_path\(gpath\)\.c_str\(\), &st\) != 0\) return FS_NOT_FOUND;\n",
     "    const std::string path = read_path(gpath);\n"
     "    const ContentKnown known = content_find(config::game_dir + \"/content\", path, &st);\n"
     "    if (known == CONTENT_MISSING || (known == CONTENT_UNKNOWN && stat(path.c_str(), &st) != 0)) return FS_NOT_FOUND;\n"),
    (r'#include "core/runtime\.h"\n', '#include "core/runtime.h"\n#include "content_index.h"\n')]
# Both ways to read a file.
EDITS["src/hle/fs.cpp"] += [
    (r"n = fread\(mem::ptr\(dst\), 1, \(size_t\)size \* count, f\);(?=\n    \}\n    %s)" % after,
     "if (!sound_stream_read(f, dst, (size_t)size * count, &n)) n = file_reads_read(mem::ptr(dst), (size_t)size * count, f);")
    for after in (r"return", r"ret\(")]
EDITS["src/gx2/gx2_core.cpp"] += [
    (r"static void apply_regs\(uint32 first, const uint32\* v, uint32 n\) \{.*?\n\}\n",
     '''static void apply_regs(uint32 first, const uint32* v, uint32 n) {
    if (first >= kNumRegs || n > kNumRegs - first) return;
    g_register_blocks.touch(first, n);
    uint32* const to = &g_regs[first];
    if (uint32* const shadow = g_shadow ? g_shadow + first : nullptr)
        for (uint32 i = 0; i < n; ++i) to[i] = shadow[i] = v[i];
    else
        for (uint32 i = 0; i < n; ++i) to[i] = v[i];
}
'''),
    (r"    if \(draw_runs::any_on\(\) && draw_runs::before_op\(op, p, n\)\) return;\n", ""),
]

# In a course that isn't changing, the logic of a frame runs while the last one is still being drawn. All of it comes before
# the frame's first command, and what the renderer reads is double: of 15000 ranges a frame, none was another by then. So the
# wait is at that command, not where the game asks for it. On the map the logic writes over vertices and constants that are
# still to be read.
EDITS["src/gx2/gx2_core.cpp"] += [
    (r"static void enqueue\(Op op, const uint32\* payload, uint32 n\) \{\n",
     '''static std::atomic<bool> g_swap_waited_later;
void finish_last_frame() {
    // The game's own thread sets it.
    if (!g_swap_waited_later.load(std::memory_order_relaxed)) return;
    {
        std::unique_lock<std::mutex> lk(g_q_mutex);
        while (g_swaps_reached < g_swaps_queued && !threads::reboot_killing())
            g_q_done_cv.wait_for(lk, std::chrono::milliseconds(2));
    }
    g_swap_waited_later = false;
}

static void enqueue(Op op, const uint32* payload, uint32 n) {
    if (op != OP_INVALIDATE) finish_last_frame();
'''),
    (r"void emit\(Op op, const uint32\* payload, uint32 n\) \{\n",
     "void emit(Op op, const uint32* payload, uint32 n) {\n    if (op != OP_INVALIDATE && g_swap_waited_later.load(std::memory_order_relaxed)) {\n"
     "        BlockingScope b;\n        finish_last_frame();\n    }\n"),
    # A thread's own variable is a call into the kernel here. Lists are rarely being recorded when a command comes.
    (r"static thread_local Recording t_rec;\n",
     "static thread_local Recording t_rec;\nstatic std::atomic<int> g_recordings;\n"),
    (r"    if \(t_rec\.start\) \{\n        uint32 bytes = 4 \* \(n \+ 1\);\n",
     "    if (g_recordings.load(std::memory_order_relaxed) && t_rec.start) {\n        uint32 bytes = 4 * (n + 1);\n"),
    (r"    t_rec\.start = t_rec\.pos = arg\(c, 0\);\n",
     "    g_recordings += !t_rec.start;\n    t_rec.start = t_rec.pos = arg(c, 0);\n"),
    (r"    t_rec = Recording\{\};\n    ret\(c, size\);\n",
     "    g_recordings -= t_rec.start != 0;\n    t_rec = Recording{};\n    ret(c, size);\n"),
    (r"    static thread_local std::vector<uint32> buf;\n    buf\.resize\(count \+ 1\);\n",
     "    uint32 few[17];\n    std::vector<uint32> many;\n    if (count > 16) many.resize(count + 1);\n"
     "    uint32* const buf = count > 16 ? many.data() : few;\n"),
    (r"    emit\(OP_SET_REGS, buf\.data\(\), count \+ 1\);\n", "    emit(OP_SET_REGS, buf, count + 1);\n"),
    (r'#include "vsync_pacing\.h"\n', '#include "vsync_pacing.h"\n#include <atomic>\n#include "x360_prefetch.h"\nbool nsmbu_course_goes_on();\n'),
]
# Each list of commands begun was held against all those still queued, under locks, for a line in the log.
EDITS["src/gx2/gx2_core.cpp"] += [
    (r"static void dl_lease\(uint32_t ea, uint32_t bytes\) \{\n", "static void dl_lease(uint32_t ea, uint32_t bytes) {\n    return;\n"),
    (r"static void check_dl_race\(uint32_t ea, uint32_t bytes\) \{\n",
     "static void check_dl_race(uint32_t ea, uint32_t bytes) {\n    return;\n"),
]
# A mutex of the game's took three of the host's to lock and two to unlock, and woke its waiters without having any.
EDITS["src/core/threads.cpp"] += [
    (r"    std::unordered_map<uint32_t, T\*> map;\n    T\* get\(uint32_t addr\) \{\n        std::lock_guard<std::mutex> lk\(m\);\n"
     r"        T\*& p = map\[addr\];\n        if \(!p\) p = new T\(\);\n        return p;\n",
     """    std::unordered_map<uint32_t, T*> map;
    // The ones used of late, the address and the object in one word.
    std::atomic<uint64_t> recent[64]{};
    std::atomic<uint64_t>& place(uint32_t addr) { return recent[(addr >> 2 ^ addr >> 8) % 64]; }
    T* get(uint32_t addr) {
        std::atomic<uint64_t>& known = place(addr);
        const uint64_t there = known.load(std::memory_order_acquire);
        if (there >> 32 == addr && (uint32_t)there) return (T*)(uintptr_t)(uint32_t)there;
        std::lock_guard<std::mutex> lk(m);
        T*& p = map[addr];
        if (!p) p = new T();
        known.store((uint64_t)addr << 32 | (uint32_t)(uintptr_t)p, std::memory_order_release);
        return p;
"""),
    (r"        T\*& p = map\[addr\];\n        delete p;\n        p = new T\(\);\n",
     "        place(addr) = 0;\n        T*& p = map[addr];\n        delete p;\n        p = new T();\n"),
    (r"    void clear\(\) \{\n        std::lock_guard<std::mutex> lk\(m\);\n        for \(auto& \[a, p\] : map\)",
     "    void clear() {\n        std::lock_guard<std::mutex> lk(m);\n        for (auto& known : recent) known = 0;\n"
     "        for (auto& [a, p] : map)"),
    (r"    const void\* owner = nullptr;\n    int count = 0;\n\};\nstatic ObjTable<HMutex> g_mutexes;",
     "    const void* owner = nullptr;\n    int count = 0;\n    int waiting = 0;\n};\nstatic ObjTable<HMutex> g_mutexes;"),
    (r"    park_wait\(lk, mx->cv, \[&\] \{ return mx->owner == nullptr; \}, W_MUTEX, addr\);\n    mx->owner = self;\n",
     "    if (mx->owner) {\n        mx->waiting++;\n"
     "        park_wait(lk, mx->cv, [&] { return mx->owner == nullptr; }, W_MUTEX, addr);\n        mx->waiting--;\n    }\n"
     "    mx->owner = self;\n"),
    (r"    HMutex\* mx = g_mutexes\.get\(addr\);\n    \{\n        std::lock_guard<std::mutex> lk\(mx->m\);\n        if \(--mx->count > 0\) return;\n"
     r"        mx->owner = nullptr;\n        mx->count = 0;\n    \}\n",
     "    HMutex* mx = g_mutexes.get(addr);\n    {\n        std::lock_guard<std::mutex> lk(mx->m);\n        if (--mx->count > 0) return;\n"
     "        mx->owner = nullptr;\n        mx->count = 0;\n        if (!mx->waiting) return;\n    }\n"),
]
# How long the render thread has nothing to do, for the panel (src/render/debug_panel.h).
EDITS["src/gx2/gx2_core.cpp"] += [
    (r'#include "vsync_pacing\.h"\n', '#include "vsync_pacing.h"\n#include "debug_panel.h"\n#include "guest_memory.h"\n#include "render_idle.h"\n'),
    (r"(                    g_q_cv\.wait\(lk, \[\] \{ return !g_q_pending\.empty\(\); \}\);\n)",
     r"""                    const uint64_t slept = rprof::now_ns();
                    while (!g_q_cv.wait_for(lk, std::chrono::milliseconds(10), [] { return !g_q_pending.empty(); })) {
                        if (!guest_memory_asked()) continue;
                        lk.unlock();
                        {
                            std::unique_lock<std::recursive_mutex> drawing(g_exec_mutex, std::try_to_lock);
                            if (drawing) x360_render_idle();
                        }
                        lk.lock();
                    }
                    g_debug_waited_for_game += rprof::now_ns() - slept;
"""),
]
# The sound's frame, every 3 ms, holds the Wii U core that a helper of the game's renderer runs on. It lets go of it once
# the game's own part is done, and what isn't heard isn't made: silent channels, and the GamePad's while it plays nothing.
EDITS["src/hle/ax.cpp"] = [
    (r"        ax_resample::upsample\(in, kSamples, out, hist, shift\);\n        return;\n",
     '''        bool silent = true;
        for (int i = 0; silent && i < kSamples; i++) silent = !in[i];
        for (float x : hist.x) silent = silent && x == 0;
        if (silent) memset(out, 0, kSamples48 * sizeof *out);
        else ax_resample::upsample(in, kSamples, out, hist, shift);
        return;
'''),
    (r"    merge_tv\(tv\);\n    merge_drc\(drc\);\n", "    merge_tv(tv);\n    if (g_output.play_drc) merge_drc(drc);\n    else memset(drc, 0, sizeof drc);\n"),
    (r"    int32_t tv_lr\[2\]", "    threads::release_core();\n    int32_t tv_lr[2]"),
]
# Samples come from the disc (src/platform/sound_stream.h). A voice whose next ones aren't here yet waits for them.
EDITS["src/hle/ax.cpp"] += [
    (r'#include "guest_addr\.h"\n', '#include "guest_addr.h"\n#include "sound_stream.h"\n'),
    (r"    ChMix tv\[kTvChannels\]\[kBuses\];\n", "    ChMix tv[kTvChannels][kBuses];\n    SoundWindow window;\n"),
    (r"v\.scale = \*mem::ptr\(off >> 1\);", "v.scale = sound_stream_byte(v.window, off >> 1);"),
    (r"uint8_t byte = \*mem::ptr\(off >> 1\);", "uint8_t byte = sound_stream_byte(v.window, off >> 1);"),
    (r"case PCM16: s = \(int16_t\)ld16\(v\.cur_abs \* 2\); break;",
     """case PCM16: {
        const int high = sound_stream_byte(v.window, v.cur_abs * 2);
        s = (int16_t)(high << 8 | sound_stream_byte(v.window, v.cur_abs * 2 + 1));
        break;
    }"""),
    (r"case PCM8: s = \(int8_t\)\*mem::ptr\(v\.cur_abs\) << 8; break;",
     "case PCM8: s = (int8_t)sound_stream_byte(v.window, v.cur_abs) << 8; break;"),
    (r"void decode\(Voice& v, float\* out\) \{\n",
     """// Whether the samples of a voice's next frame are here, asking for those that follow them.
bool samples_ready(const Voice& v) {
    constexpr uint32_t kAhead = 16 * 1024;
    const uint32_t samples = v.filter == FILTER_NONE ? kSamples : ((v.frac + std::min<uint32_t>(v.ratio, 0x80000) * kSamples) >> 16) + 1;
    // What offsets count: 14 of 16 half bytes are samples of ADPCM.
    const uint32_t units = v.format == ADPCM ? samples * 8 / 7 + 4 : samples;
    const auto byte = [&](uint32_t at) { return v.format == ADPCM ? at / 2 : v.format == PCM16 ? at * 2 : at; };
    const auto span = [&](uint32_t at, uint32_t count) {
        return sound_stream_ready(byte(at), byte(at + count - 1) - byte(at) + 2);
    };
    const uint32_t left = v.cur_abs <= v.end_abs ? v.end_abs - v.cur_abs + 1 : units;
    bool ready = span(v.cur_abs, std::min(units, left));
    if (v.loop && v.loop_abs <= v.end_abs) {
        if (units > left) ready = span(v.loop_abs, std::min(units - left, v.end_abs - v.loop_abs + 1)) && ready;
        else if (byte(left) < kAhead) sound_stream_prefetch(byte(v.loop_abs));
    }
    if (byte(left) > kAhead) sound_stream_prefetch(byte(v.cur_abs) + kAhead);
    return ready;
}

void decode(Voice& v, float* out) {
"""),
    (r"    float buf\[kSamples\];\n(?=    for \(Voice& v : g_voices\))", "    float buf[kSamples];\n    sound_stream_frame();\n"),
    (r"        decode\(v, buf\);\n", "        if (!samples_ready(v)) continue;\n        decode(v, buf);\n"),
]
# In each step on the map with no direction held, it took START and BACK out of what the game had read of the controllers,
# and Y pressed B as well. It meant to do that in the view of the whole map alone, but the byte it knows that by is 1 for as
# long as the map is there; and the player can press B.
EDITS["src/hooks/cs_probe.cpp"] = [
    (r"(extern \"C\" void nsmbu_align_map_camera\(Cpu\* c\) \{\n)    release_map_view_on_shoulder\(c\);\n",
     "[[maybe_unused]] static void (*const g_not_called)(Cpu*) = release_map_view_on_shoulder;\n"
     "extern \"C\" void nsmbu_align_map_camera(Cpu*) {\n"
     "    input::step_done();\n"),
    (r"(    if \(factory == GC\(0x0202B4C8\)\) \{\n)",
     "    LOG(\"[scene] made by %08X\", factory);\n    guest_memory_new_scene();\n    if (factory == GC(0x0202B4C8)) {\n"),
    # The map's loading begins, from the saves or from a course. 0202B4C8 is a course, which needs that memory.
    (r'        LOG\("\[scene\] CourseSelect from save \(controller %s\)",\n(.*?;)\n',
     '    {\n        map_prepare();\n        LOG("[scene] CourseSelect from save (controller %s)",\n'
     '            guest_has_pro_controller() ? "Pro Controller" : "Wii Remote");\n    }\n'),
    (r"extern \"C\" void hook_02994164\(Cpu\* c\) \{\n",
     "namespace gx2 { void finish_last_frame(); }\nextern \"C\" void hook_02994164(Cpu* c) {\n    gx2::finish_last_frame();\n"),
    (r"    interp::begin_course_setup\(\);\n", "    gx2::finish_last_frame();\n    interp::begin_course_setup();\n"),
    (r'#include "core/runtime\.h"\n', '#include "core/runtime.h"\n#include "input_steps.h"\n#include "guest_memory.h"\n#include "map_textures.h"\n')]
# For GX2DrawDone, on the game's own thread: a course, with no other scene to come and no wipe over it. Not the map: it won
# 0.6 FPS there on the console, and vertices came out torn.
EDITS["src/mods/sdk/nsmbu.cpp"] = [
    (r"bool scene_transition\(uint32_t creator, uint32_t fader, std::string& err\) \{\n",
     '''bool course_goes_on() {
    std::string err;
    uint32_t now = 0;
    return t_guest_cpu && scene_now_creator(now, err) && now == kCreatorCourseTask && scene_change_open(err);
}

bool scene_transition(uint32_t creator, uint32_t fader, std::string& err) {
'''),
    (r"\Z", "\nbool nsmbu_course_goes_on() { return mods::scene::course_goes_on(); }\n")]
# This project's renderer takes Vulkan's place, so what upstream asks of Vulkan it asks of ours.
EDITS["src/gfx/renderer.cpp"] = [
    (r"void select_decompiler_api\(render::Api api\);\n",
     "void select_decompiler_api(render::Api api);\nnamespace render { const Backend& x360_backend(); }\n"),
    (r"#ifdef NSMBU_HAS_VULKAN\n    if \(a == Api::Vulkan\) return &vulkan_backend\(\);\n#endif\n",
     "    if (a == Api::Vulkan) return &x360_backend();\n"),
    (r'return a == Api::Vulkan \? "Vulkan" : "Metal";', 'return a == Api::Vulkan ? "Direct3D 9-style (Xenos)" : "Metal";'),
    # Nothing can start a process again here.
    (r"bool restart\(\) \{\n#if defined\(_WIN32\) \|\| TARGET_OS_IPHONE\n", "bool restart() {\n#if 1\n"),
]
# xsdk has no clock of a thread's own CPU time.
EDITS["src/gfx/render_prof.cpp"] = [
    # It times every command unless it is told not to.
    (r'return !e \|\| strcmp\(e, "0"\) != 0;', 'return e && strcmp(e, "0") != 0;'),
    (r"    timespec t\{\};\n    if \(clock_gettime\(CLOCK_THREAD_CPUTIME_ID, &t\)\) return 0;\n    return [^;]*;\n", "    return 0;\n")]

# Byte swaps of upstream's own, past ppc.h's: guest memory is in this CPU's order already, so they go.
SWAPS = ("cemu/cemu_shim.h", "src/hooks/interp_joints.h", "src/mods/guest_mem.cpp")
SWAP = re.compile(r"\b__builtin_bswap(16|32|64)\b")
# Not compiled here, or answered for: ppc.h replaces the macros around upstream's copy.
SWAPS_ALLOWED = ("include/ppc.h", "src/gfx/vulkan/", "src/gfx/metal/", "src/overlay/")

EDITS["cemu/Common/betype.h"] = [(r"constexpr T SwapEndian\(T value\)\n\{\n\tif constexpr",
                                  "constexpr T SwapEndian(T value)\n{\n"
                                  "\tif constexpr (std::endian::native == std::endian::big)\n\t\treturn value;\n"
                                  "\telse if constexpr")]

# ppc.h as the 360 needs it. The game's CPU and this one have the same lfs and stfs, so a float goes between memory and
# a register with them, NaNs included. It must not go by way of an integer and memcpy: GCC 15.3 for -mcpu=cell turns
# some of those into a 64-bit load of the integer (stw N+4(r1), lfd N(r1)), which is another number altogether; and
# each would stop the CPU for a store that a load of the same place waits for.
PPC_EDITS = [
    (r"static inline float u32_as_f32\(uint32_t u\) \{[^\n]*\}\n",
     'static inline float u32_as_f32(uint32_t u) { float f; __asm__("lfs%U1%X1 %0,%1" : "=f"(f) : "m"(u)); return f; }\n'),
    (r"static inline uint32_t f32_as_u32\(float f\) \{[^\n]*\}\n",
     'static inline uint32_t f32_as_u32(float f) { uint32_t u; __asm__("stfs%U0%X0 %1,%0" : "=m"(u) : "f"(f)); return u; }\n'),
    (r"static inline double ldf32\(uint32_t ea\) \{[^\n]*\}\n",
     "static inline __attribute__((always_inline)) double ldf32(uint32_t ea) {\n"
     '    double d; __asm__("lfs%U1%X1 %0,%1" : "=f"(d) : "m"(*(const float*)(uintptr_t)ea)); return d;\n}\n'),
    (r"static inline void stf32\(uint32_t ea, double d\) \{[^\n]*\}\n",
     "static inline __attribute__((always_inline)) void stf32(uint32_t ea, double d) {\n"
     '    __asm__("stfs%U0%X0 %1,%0" : "=m"(*(float*)(uintptr_t)ea) : "f"(d));\n}\n'),
    (r"        \*p0 = u32_as_f32\(ld32\(ea\)\);\n        \*p1 = w \? 1\.0 : \(double\)u32_as_f32\(ld32\(ea \+ 4\)\);\n",
     "        *p0 = ldf32(ea);\n        *p1 = w ? 1.0 : ldf32(ea + 4);\n"),
    (r"        st32\(ea, f32_as_u32\(\(float\)v0\)\);\n        if \(!w\) st32\(ea \+ 4, f32_as_u32\(\(float\)v1\)\);\n",
     "        stf32(ea, v0);\n        if (!w) stf32(ea + 4, v1);\n"),
]


def sources():
    """Each upstream file by its place in the stage."""
    for root, top in ((RECOMP / "runtime", "include"), (RECOMP / "runtime", "src"), (RECOMP / "vendor", "cemu")):
        for source in (root / top).rglob("*"):
            if source.is_file():
                yield source.relative_to(root).as_posix(), source


def edited(relative, text, edits=None):
    if relative in SWAPS:
        text, count = SWAP.subn("", text)
        if not count:
            sys.exit("stage: %s no longer swaps bytes; look at how it reads memory now" % relative)
    for pattern, replacement in edits or EDITS.get(relative, ()):
        text, count = re.subn(pattern, lambda _: replacement, text, flags=re.S)
        if count != 1:
            sys.exit("stage: %s: %d matches, not 1, for %s" % (relative, count, pattern))
    return text


def main():
    stage = pathlib.Path(sys.argv[1]).resolve() if len(sys.argv) > 1 else ROOT / "build/stage"
    marker = stage / ".nsmbu-stage"
    if stage.exists() and any(stage.iterdir()) and not marker.exists():
        sys.exit("stage: %s holds something else; not touching it" % stage)
    upstream = dict(sources())
    missing = [name for name in (*REPLACED, *EDITS, *SWAPS) if name not in upstream]
    if missing:
        sys.exit("stage: upstream no longer has " + ", ".join(missing))
    edits = {name: edited(name, upstream[name].read_text()) for name in {*EDITS, *SWAPS}}
    for name, source in upstream.items():
        if name in edits or name in REPLACED or name.startswith(SWAPS_ALLOWED):
            continue
        if source.suffix in (".c", ".h", ".hpp", ".cpp") and SWAP.search(source.read_text(errors="replace")):
            sys.exit("stage: %s swaps bytes, which is wrong on this CPU; add it to SWAPS after reading it" % name)
    ppc = edited("include/ppc.h", upstream["include/ppc.h"].read_text(), PPC_EDITS)
    written = {**edits, "include/ppc_upstream.h": ppc}
    # A file that comes out as it was keeps its date, so that only what an edit changes is compiled again.
    dates = {name: (stage / name).stat().st_mtime_ns for name, text in written.items()
             if (stage / name).is_file() and (stage / name).read_text() == text}
    shutil.rmtree(stage, ignore_errors=True)
    stage.mkdir(parents=True)
    marker.touch()
    for name, source in upstream.items():
        target = stage / name
        target.parent.mkdir(parents=True, exist_ok=True)
        if name not in edits:
            target.symlink_to(ROOT / REPLACED[name] if name in REPLACED else source)
    for name, text in written.items():
        (stage / name).write_text(text)
        if name in dates:
            os.utime(stage / name, ns=(dates[name], dates[name]))


if __name__ == "__main__":
    main()
