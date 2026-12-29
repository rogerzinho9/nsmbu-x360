#!/usr/bin/env python3
"""Runs functions as recomp.py leaves them and as tools/lean_calls.py does, on this computer, and compares them.

usage: tests/host/lean_calls_test.py GEN [FILES [RUNS]]        FILES: every how many of GEN's files one is tried (8)

As post_recomp_test.py: the same random registers and memory, and a stand-in for what is called, except for the short
functions that lean_calls.py writes into their callers. The return address may differ, as those don't get theirs.
"""
import os
import pathlib
import re
import subprocess
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parents[2]
sys.path[:0] = [str(ROOT / "tools"), str(ROOT / "tests/host")]
import lean_calls  # noqa: E402
import post_recomp_test  # noqa: E402

# What tools/memory_patches.py puts in calls this project's functions.
PATCHED = re.compile(r"\b(?:x360_|guest_memory|world_|sound_|streamed_|text_run|yaz0|course_menu|site_|hook_)\w*\(")
GIVEN = re.compile(r"(?<!\w)(g_\w+)\(c")
STUBBED = re.compile(r"\b(f_\w+|imp_\w+|ppc_dispatch)\(c\)")

MACROS = """
#undef MUSTTAIL
#define MUSTTAIL
#define ldf32(ea) ppc_lfs_value(ld32(ea))
#define stf32(ea, x) st32(ea, f32_as_u32((float)(x)))
#undef PPC_LOOP
#define PPC_LOOP() step()
#define PPC_LOOP_CHECK(c) step()
void stub_ppc_dispatch(Cpu* c);
static void ppc_dispatch_to(Cpu* c, uint32_t address) { if (c->pc != address) g_trace++; stub_ppc_dispatch(c); }
"""


def main():
    gen = pathlib.Path(sys.argv[1])
    every, runs = (int(sys.argv[i]) if len(sys.argv) > i else default for i, default in ((2, 8), (3, 40)))
    paths = sorted(gen.glob("code_*.c"))
    files = {path: lean_calls.read(path) for path in paths}
    functions = {item.name: item for items in files.values() for item in items if isinstance(item, lean_calls.Function)}
    lean = lean_calls.Lean(functions)
    free, inline = lean.free, {name: functions[name] for name in lean.inline}
    for name in free:
        for target in functions[name].goes_on_to or ():
            assert target in free or functions[target].checked, "%s goes on to %s" % (name, target)
    used, called, given, code, tests = set(), set(), set(), [], []
    for path in paths[every // 2::every]:
        for item in files[path]:
            if not isinstance(item, lean_calls.Function) or not item.checked or PATCHED.search("\n".join(item.body)):
                continue
            made = lean_calls.lean_function(item, lean, used)
            if made[1:-1] in (item.body, item.body[1:]):
                continue
            for name, lines in (("whole", ["void %s(Cpu* __restrict c) {" % item.name, *item.body, "}"]), ("lean", made)):
                called.update(call for line in lines for call in STUBBED.findall(line) if call not in inline)
                given.update(call for line in lines for call in GIVEN.findall(line))
                lines = [STUBBED.sub(lambda m: m[0] if m[1] in inline else "stub_%s(c)" % m[1], line) for line in lines]
                own = "own_g" + item.name[1:]
                lines = [re.sub(r"\bg_(\w+)\(c", lambda m: ("stub_g_%s(c" if index else "g_%s(c") % m[1], line)
                         for index, line in enumerate(lines)]
                # Its own name at its head, and where it's called from the last line.
                lines = [line.replace("g%s(Cpu" % item.name[1:], own + "(Cpu").replace("%s(Cpu* __restrict c) {" % item.name,
                         "%s_%s(Cpu* __restrict c) {" % (name, item.name)) for line in lines]
                if len(lines) and lines[-1].startswith("void "):
                    lines[-1] = lines[-1].replace("stub_g%s(" % item.name[1:], own + "(")
                code += [("static " if line.endswith("{") and line[0] not in " L" or line.startswith("void ") else "") + line
                         for line in lines]
            used.update(call for line in item.body for call in STUBBED.findall(line) if call in inline)
            entry = re.search(r"\((0x\w+)u\)", item.body[0])[1]
            tests.append('{"%s", whole_%s, lean_%s, (const uint32_t[]){%s}, 1},' % (item.name, item.name, item.name, entry))
    leaves = []
    for name in sorted(used):
        body = inline[name].body[1:]
        leaves += ["static __attribute__((noinline)) void %s(Cpu* __restrict c) {" % name, *body, "}",
                   "static inline __attribute__((always_inline)) void i%s(Cpu* __restrict c) {" % name, *body, "}"]
    # What is given must be what is in memory.
    helpers = []
    for name in sorted(given):
        whole = "f" + name[1:]
        checks = " ".join("if (a%d != c->r[%d]) g_trace++;" % (register, register) for register in lean.arguments[whole])
        helpers.append("%s { %s called(c, NUMBER_%s); %s}" % (
            lean.head(whole).replace(" g%s(" % whole[1:], " stub_g%s(" % whole[1:]), checks, whole,
            "return c->r[3]; " if whole in lean.gives_back else ""))
        called.add(whole)
    harness = post_recomp_test.HARNESS.replace("g_trace = hash(g_trace, c, offsetof(Cpu, thread));",
                                               "c->lr = 0; g_trace = hash(g_trace, c, offsetof(Cpu, thread));")
    main_code = post_recomp_test.MAIN.replace("g_trace = hash(g_trace, &c,", "c.lr = 0; g_trace = hash(g_trace, &c,") \
        .replace("        printf(\"%s: %s, %u runs", "        if (differ) printf(\"%s: %s, %u runs")
    numbers = {name: number for number, name in enumerate(sorted(called | {"ppc_dispatch"}), 1)}
    helpers = [re.sub(r"NUMBER_(\w+)", lambda m: str(numbers[m[1]]), line) for line in helpers]
    with tempfile.TemporaryDirectory() as folder:
        source = pathlib.Path(folder) / "test.c"
        stubs = ["void stub_%s(Cpu* c) { called(c, %d); }" % item for item in numbers.items()] + helpers
        source.write_text("\n".join(
            ["#define _GNU_SOURCE", "#include <stddef.h>", '#include "ppc.h"', "#define RUNS %d" % runs, harness, MACROS]
            + stubs + leaves + code
            + ["static const struct { const char* name; PpcFunc whole, split; const uint32_t* pcs; unsigned count; } tests[] = {"]
            + tests + ["};", main_code]))
        program = source.with_suffix("")
        print("%d functions, %d short ones written into them" % (len(tests), len(used)), flush=True)
        subprocess.run([os.environ.get("CC", "clang"), "-std=gnu11", "-O1", "-w", "-fno-strict-aliasing", "-I",
                        post_recomp_test.RUNTIME, source, "-o", program, "-lm"], check=True)
        sys.exit(subprocess.run([program]).returncode)


if __name__ == "__main__":
    main()
