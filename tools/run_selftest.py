#!/usr/bin/env python3
"""Runs src/selftest.c in a PowerPC emulator on the PC.

usage: tools/run_selftest.py        needs: devkitPPC; pip install unicorn pyelftools

Unicorn refuses PowerPC's 64-bit instructions, which xsdk's compiler always uses to save registers. So this builds the
same source with devkitPPC, for a 32-bit big-endian PowerPC. It covers the CPU header and the renderer's,
controller's and audio's translations; memory placement, the kernel and the GPU need the console (docs/ROADMAP.md,
stage 0).
"""
import os
import pathlib
import subprocess
import sys
import tempfile

from elftools.elf.elffile import ELFFile
from unicorn import UC_ARCH_PPC, UC_MODE_BIG_ENDIAN, UC_MODE_PPC32, Uc, UcError
from unicorn.ppc_const import UC_PPC_REG_1, UC_PPC_REG_3, UC_PPC_REG_LR, UC_PPC_REG_PC

ROOT = pathlib.Path(__file__).resolve().parent.parent
GCC = pathlib.Path(os.environ.get("DEVKITPPC", "/opt/devkitpro/devkitPPC")) / "bin/powerpc-eabi-gcc"
XSDK = pathlib.Path(os.environ.get("XSDK_ROOT", ROOT.parent.parent / "tools/xsdk"))
CODE, SCRATCH, STACK, RETURN = 0x01000000, 0x10000000, 0x20000000, 0x30000000
MTMSR_R3 = bytes.fromhex("7c600124")
MSR_FP = 0x2000
MB = 1 << 20
SOURCES = ("selftest.c", "render/d3d9_state.c", "render/latte_state.c", "platform/pad_map.c",
           "platform/audio_ring.c")


def build(output, stage):
    subprocess.run([sys.executable, ROOT / "tools/stage.py", stage], check=True)
    # newlib's sqrtf sets errno, which its own version keeps in a thread's state.
    errno_stub = stage / "errno.c"
    errno_stub.write_text("int *__errno(void) { static int value; return &value; }\n")
    subprocess.run([GCC, "-mcpu=750", "-O2", "-std=gnu17", "-w",
                    "-ffp-contract=off", "-fno-strict-aliasing", "-fno-delete-null-pointer-checks",
                    "-I", stage / "include", "-I", ROOT / "include", "-I", ROOT / "src", "-I", XSDK / "include",
                    *(ROOT / "src" / name for name in SOURCES), stage / "src/core/espresso_fp.c", errno_stub,
                    "-nostdlib", "-static", "-Wl,-e,selftest_run,-Ttext-segment=0x%X" % CODE, "-lc", "-lm", "-lgcc",
                    "-o", output], check=True)


def run(path):
    """The mask selftest_run returns."""
    uc = Uc(UC_ARCH_PPC, UC_MODE_PPC32 | UC_MODE_BIG_ENDIAN)
    for address in (CODE, SCRATCH, STACK, RETURN):
        uc.mem_map(address, MB)
    with open(path, "rb") as f:
        elf = ELFFile(f)
        entry = elf.header["e_entry"]
        for segment in elf.iter_segments():
            if segment["p_type"] == "PT_LOAD":
                uc.mem_write(segment["p_vaddr"], segment.data())
    uc.mem_write(RETURN, MTMSR_R3)
    uc.reg_write(UC_PPC_REG_3, MSR_FP)
    uc.emu_start(RETURN, RETURN + len(MTMSR_R3))
    uc.reg_write(UC_PPC_REG_1, STACK + MB // 2)
    uc.reg_write(UC_PPC_REG_3, SCRATCH)
    uc.reg_write(UC_PPC_REG_LR, RETURN)
    try:
        uc.emu_start(entry, RETURN, count=1_000_000)
    except UcError as error:
        sys.exit("selftest: %s at %08X" % (error, uc.reg_read(UC_PPC_REG_PC)))
    if uc.reg_read(UC_PPC_REG_PC) != RETURN:
        sys.exit("selftest: didn't return")
    return uc.reg_read(UC_PPC_REG_3)


def main():
    with tempfile.TemporaryDirectory() as folder:
        elf = pathlib.Path(folder) / "selftest"
        build(elf, pathlib.Path(folder) / "stage")
        failed = run(elf)
    if failed:
        print("selftest: FAILED, mask %03X (bit n is names[n] in src/selftest.c)" % failed)
        return 1
    print("selftest: passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
