#!/usr/bin/env python3
"""Runs each function that post_recomp.py splits in both forms, on this computer, and compares them.

usage: tests/host/post_recomp_test.py GEN [RUNS]        GEN: recomp.py's output, before post_recomp.py

Both get the same random registers and memory. What the function calls is a stand-in that adds the registers to a trace
and changes them; so the trace, the registers and the memory must come out equal.
"""
import os
import pathlib
import re
import subprocess
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools"))
import post_recomp  # noqa: E402

RUNTIME = pathlib.Path(os.environ.get("NSMBU_RECOMP_DIR", ROOT.parent / "nsmbu-recomp")) / "runtime/include"
CALL = re.compile(r"\b(f_\w+|imp_\w+|ppc_dispatch|site_\w+)\(c\)")

HARNESS = r"""
#include <setjmp.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#define WINDOW (1u << 20)
static uint8_t* g_window;
static uint64_t g_trace, g_random; static unsigned g_steps; static jmp_buf g_stop;
int g_ppc_trace; volatile int g_core_preempt[3];
static uint64_t rnd(void) { g_random ^= g_random << 13; g_random ^= g_random >> 7; g_random ^= g_random << 17; return g_random; }
static uint64_t hash(uint64_t h, const void* p, size_t n) {
    const uint8_t* b = p; while (n--) h = (h ^ *b++) * 0x100000001B3ull; return h; }
static void step(void) { if (++g_steps > 4000) longjmp(g_stop, 1); }
static void scramble(Cpu* c, int all) {
    for (int i = 0; i < 32; i++) if (all || i == 0 || (i > 2 && i < 13)) c->r[i] = (rnd() & 3) ? (uint32_t)rnd() : (uint32_t)(rnd() & 7);
    for (int i = 0; i < 32; i++) if (all || i < 14) { c->f[i].ps0 = (float)((int)rnd() % 1000) / 8; c->f[i].ps1 = (float)((int)rnd() % 1000) / 8; }
    for (int i = 0; i < 32; i++) c->cr[i] = rnd() & 1;
    c->ctr = (rnd() & 1) ? (uint32_t)(rnd() & 15) + 1 : (uint32_t)rnd(); c->xer_ca = rnd() & 1; }
static void called(Cpu* c, uint64_t id) { g_trace = hash(g_trace, &id, 8); g_trace = hash(g_trace, c, offsetof(Cpu, thread));
    g_random = g_trace | 1; scramble(c, 0); step(); }
void ppc_trace_enter(uint32_t a) {} void ppc_preempt(Cpu* c) {}
void ppc_unimplemented(Cpu* c, uint32_t a, uint32_t i) { called(c, a); } void ppc_trap(Cpu* c, uint32_t a) { called(c, a); }
uint64_t ppc_timebase(void) { return rnd(); } double ppc_fres(double x) { return 1 / x; } double ppc_frsqrte(double x) { return x; }
"""

MAIN = r"""
static uint64_t run(PpcFunc f, uint64_t seed, uint32_t pc, int* stopped, unsigned* steps) {
    static Cpu c; memset(&c, 0, sizeof c); g_random = seed; g_trace = seed; g_steps = 0;
    for (unsigned i = 0; i < WINDOW; i += 8) { uint64_t v = rnd(); if (v & 0x30) v &= 0x0000000700000003ull; memcpy(g_window + i, &v, 8); }
    scramble(&c, 1); c.pc = pc; *stopped = setjmp(g_stop); if (!*stopped) { f(&c); g_trace = hash(g_trace, &c, offsetof(Cpu, thread)); }
    *steps = g_steps; return hash(g_trace, g_window, WINDOW); }
int main(void) {
    int fd = memfd_create("guest", 0); if (ftruncate(fd, WINDOW)) return 2;
    for (uint64_t a = 0; a <= 1ull << 32; a += WINDOW)
        if (mmap(PPC_MEM_BASE + a, WINDOW, 3, MAP_SHARED | MAP_FIXED, fd, 0) == MAP_FAILED) return 2;
    g_window = PPC_MEM_BASE; int bad = 0, stopped = 0; unsigned total = 0, n = 0;
    for (unsigned t = 0; t < sizeof tests / sizeof *tests; t++) {
        unsigned differ = 0, calls = 0, ended = 0;
        for (unsigned i = 0; i < RUNS + tests[t].count; i++) {
            int s1, s2; unsigned n1, n2; uint64_t seed = 0x9E3779B97F4A7C15ull * (i + 1);
            uint32_t pc = i < tests[t].count ? tests[t].pcs[i] : tests[t].pcs[0];
            uint64_t a = run(tests[t].whole, seed, pc, &s1, &n1), b = run(tests[t].split, seed, pc, &s2, &n2);
            differ += a != b || s1 != s2 || n1 != n2; calls += n1; ended += !s1; n++; }
        printf("%s: %s, %u runs, %u ended, %u calls and loops\n", tests[t].name, differ ? "FAIL" : "PASS",
               (unsigned)RUNS + tests[t].count, ended, calls); bad += differ != 0; }
    printf("%s: %u runs\n", bad ? "FAIL" : "PASS", n); return bad != 0; }
"""


def main():
    gen, runs = pathlib.Path(sys.argv[1]), sys.argv[2] if len(sys.argv) > 2 else "200"
    code, tests, called = [], [], set()
    for path in sorted(gen.glob("code_*.c")):
        lines = path.read_text().split("\n")
        post_recomp.load_before_entries(lines)
        for at, line in enumerate(lines):
            head = post_recomp.HEAD.match(line)
            if not head:
                continue
            end = lines.index("}", at)
            if end - at <= post_recomp.SPLIT_LINES:
                continue
            name, body = head[1], lines[at + 1:end]
            for text in body:
                called.update(CALL.findall(text))
            body = [CALL.sub(r"stub_\1(c)", text) for text in body]
            entry = re.search(r"PPC_ENTER\((0x\w+)\)", body[0])[1]
            pcs = [entry] + sorted(set(re.findall(r"case (0x\w+): goto", next(
                (text for text in body if text.startswith(post_recomp.ENTRIES)), ""))))
            code += ["static void whole_%s(Cpu* __restrict c) {" % name] + body + ["}"]
            code += post_recomp.split_function(name, body)
            code.append("static const uint32_t pcs_%s[] = {%s};" % (name, ", ".join(pcs)))
            tests.append('{"%s", whole_%s, %s, pcs_%s, %d},' % (name, name, name, name, len(pcs)))
    if not tests:
        sys.exit("post_recomp_test: no function of over %d lines in %s" % (post_recomp.SPLIT_LINES, gen))
    with tempfile.TemporaryDirectory() as folder:
        source = pathlib.Path(folder) / "test.c"
        stubs = ["void stub_%s(Cpu* c) { called(c, %d); }" % (name, number) for number, name in enumerate(sorted(called), 1)]
        source.write_text("\n".join(
            ["#define _GNU_SOURCE", "#include <stddef.h>", '#include "ppc.h"', "#define RUNS %s" % runs, HARNESS,
             "#undef PPC_LOOP", "#define PPC_LOOP() step()"] + stubs + code
            + ["static const struct { const char* name; PpcFunc whole, split; const uint32_t* pcs; unsigned count; } tests[] = {"]
            + tests + ["};", MAIN]))
        program = source.with_suffix("")
        subprocess.run([os.environ.get("CC", "clang"), "-std=gnu11", "-O1", "-w", "-fno-strict-aliasing", "-I", RUNTIME,
                        source, "-o", program, "-lm"], check=True)
        sys.exit(subprocess.run([program]).returncode)


if __name__ == "__main__":
    main()
