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
}

CONSTANTS = {
    "kMem2Start": "X360_MEM2_BASE",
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
                          (r"    memset\(ptr\(start\), 0, size\);\n",
                           "    guest_heap_commit(start, size);\n    memset(ptr(start), 0, size);\n"),
                          (r"constexpr uint32_t kTextSize = 0x01000000;", "constexpr uint32_t kTextSize = X360_GUEST_TEXT_BYTES;"),
                          (r'#include "core/runtime\.h"\n', '#include "core/runtime.h"\n#include "guest_memory.h"\n')],
    "src/core/threads.cpp": [(r'#include "core/runtime\.h"\n', '#include "core/runtime.h"\n#include "x360_math.h"\n'),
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
     '''static std::vector<uint32> g_q_gathered;
static std::mutex g_q_gathered_mutex;
static uint32 g_q_last = OP_NOP;
constexpr size_t kGatheredWords = 1024;

static void enqueue(Op op, const uint32* payload, uint32 n) {
    static std::once_flag once;
    std::call_once(once, [] { std::thread(render_thread_main).detach(); });
    std::lock_guard<std::mutex> gathered(g_q_gathered_mutex);
    g_q_last = op;
    g_q_gathered.push_back(op | (n << 8));
    g_q_gathered.insert(g_q_gathered.end(), payload, payload + n);
    const bool waits = op == OP_FLUSH || op == OP_DRAW_DONE || op == OP_SWAP || op == OP_FENCE || op == OP_COPY_TO_SCAN;
    if (!waits && g_q_gathered.size() < kGatheredWords) return;
    std::unique_lock<std::mutex> lk(g_q_mutex);
    g_q_space_cv.wait(lk, [] { return g_q_pending.size() <= kQResumeWords; });
    g_q_pending.insert(g_q_pending.end(), g_q_gathered.begin(), g_q_gathered.end());
    g_q_gathered.clear();
    g_swaps_queued += op == OP_SWAP;
    if (g_q_waiting) g_q_cv.notify_one();
}
'''),
    (r"        if \(render::deferred_present_due\(\) && render::g_backend && render::g_backend->repeat_present\)\n"
     r"            render::g_backend->repeat_present\(\);\n        execute_one\(op, &words\[i \+ 1\], n\);\n",
     '''        if (op == OP_SET_REGS && n) {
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
    std::lock_guard<std::mutex> gathered(g_q_gathered_mutex);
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
                                       "kMem2Start": "X360_MEM2_BASE",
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
    (r'#include "core/runtime\.h"\n', '#include "core/runtime.h"\n#include "guest_memory.h"\n#include "save_x360.h"\n'),
    # The kernel fails a read into pages without memory. In MEM2 they have it by now; elsewhere it comes as it is touched.
    (r"    if \(host::file_seek\(f, pos, SEEK_SET\) != 0\) return 0;\n    size_t n;\n",
     "    if (host::file_seek(f, pos, SEEK_SET) != 0) return 0;\n"
     "    if (dst < mem::kMem2Start) guest_heap_commit(dst, size * count);\n    size_t n;\n"),
    (r"    FILE\* f = file\(arg\(c, 5\)\);\n    if \(!f \|\| size == 0\) \{ ret\(c, 0\); return; \}\n    size_t n;\n    \{\n        BlockingScope b;\n\n",
     "    FILE* f = file(arg(c, 5));\n    if (!f || size == 0) { ret(c, 0); return; }\n"
     "    if (dst < mem::kMem2Start) guest_heap_commit(dst, size * count);\n    size_t n;\n    {\n        BlockingScope b;\n\n"),
    (r"HLE\(nn_save, SAVEFlushQuota\) \{ ret\(c, 0\); \}", "HLE(nn_save, SAVEFlushQuota) { save_flush(); ret(c, 0); }")]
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

# How long the render thread has nothing to do, for the panel (src/render/debug_panel.h).
EDITS["src/gx2/gx2_core.cpp"] += [
    (r'#include "vsync_pacing\.h"\n', '#include "vsync_pacing.h"\n#include "debug_panel.h"\n'),
    (r"(                    g_q_cv\.wait\(lk, \[\] \{ return !g_q_pending\.empty\(\); \}\);\n)",
     r"""                    const uint64_t slept = rprof::now_ns();
                    g_q_cv.wait(lk, [] { return !g_q_pending.empty(); });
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
