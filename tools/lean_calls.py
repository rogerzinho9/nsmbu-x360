#!/usr/bin/env python3
"""Makes the game's calls cheaper: a copy of the recompiled C, which the build compiles in its place.

usage: tools/lean_calls.py GEN OUT        GEN: recomp.py's output after post_recomp.py and memory_patches.py

recomp.py starts each of 81 thousand functions with PPC_ENTER, which lets a more important thread have the core. It was a
quarter of the code, and a function of three instructions had a stack frame for it. Then a call passes its registers
through memory, and the console's CPU stops for some 40 cycles when it reads what it has just written. So here:

  - a function that calls nothing has no check, nor one that only goes on to another (unless that would close a circle of
    functions without checks);
  - a short function that calls nothing is written into its callers, where the compiler sees that what is read is what was
    written. Its return address isn't kept: nothing reads it;
  - a loop that calls such functions checks when it goes round, as they did for it;
  - the arguments r3 to r8 that a function reads, and the stack's r1, go to it in the console's registers as well, and r3 comes back in one. They
    are still written to memory: what is given is always what is there, so who reads it where doesn't matter;
  - after a call, what the called function is shown to keep isn't read again;
  - a call by address gives that in a register too.

tests/host/lean_calls_test.py compares the two forms.
"""
import pathlib
import re
import sys

INLINE_INSTRUCTIONS = 20
# With the CPU's structure, the eight the console passes in registers.
ARGUMENTS = (1, *range(3, 9))

HEAD = re.compile(r"^void (f_\w+)\(Cpu\* __restrict c\) \{$")
PART = re.compile(r"^static __attribute__\(\(noinline\)\) (?:uint32_t|PpcFunc) (f_\w+)_(?:part\d+|run)\(")
ENTER = re.compile(r"^    PPC_ENTER\(0x[0-9A-F]+u\);$")
CALL = re.compile(r"\b(\w+)\(c\)")
NOT_CALLS = {"ppc_mfcr"}
DEAD_END = re.compile(r"^    (?:return;|\{ (?:c->\S+ = \S+; )*return; \}) /\*")
FALL_ON = re.compile(r"^    (?:c->\S+ = \S+; )*\s*MUSTTAIL return \w+\(c\);$")
TAIL = re.compile(r"MUSTTAIL return (f_\w+)\(c\);")
LABEL = re.compile(r"^(L_\w+): ?;")
LOOP = re.compile(r"PPC_LOOP\(\);(?: goto (L_\w+);)?")
# c->lr = N; then the call, with registers put down between them.
DIRECT = re.compile(r"(c->lr = 0x[0-9A-F]+u; )(\{?)((?:[^;{}]*; )*?)\s*(f_\w+)\(c\);((?: \w+ = c->[^;{}]*;)*)")
BY_ADDRESS = re.compile(r"(\{ uint32_t t = [^;]+; c->lr = 0x[0-9A-F]+u; c->pc = t; [^/]*?)\bppc_dispatch\(c\);((?: \w+ = c->[^;{}]*;)*)")
TAKEN_UP = re.compile(r" r(\d+) = c->r\[(\d+)\];")
RETURNS = re.compile(r"\breturn;")


class Function:
    def __init__(self, name, body):
        self.name = name
        if len(body) > 2 and DEAD_END.match(body[-2]) and FALL_ON.match(body[-1]):
            body = body[:-1]  # what follows in memory, after a return
        self.body = body
        text = "\n".join(body)
        self.calls = [call for call in CALL.findall(text) if call not in NOT_CALLS]
        self.instructions = sum("; /* 0" in line or "} /* 0" in line for line in body)
        self.checked = bool(ENTER.match(body[0])) if body else False
        self.leaf = self.checked and not self.calls and "ppc_unimplemented" not in text and "ppc_trap" not in text
        # Entered midway, or reads its return address.
        self.inline = self.leaf and self.instructions <= INLINE_INSTRUCTIONS and "c->pc" not in text and \
            "c->lr" not in text and "PPC_LOOP" not in text
        self.goes_on_to = None
        if self.checked and self.calls and "ppc_dispatch" not in self.calls:
            tails = TAIL.findall(text)
            if len(tails) == len(self.calls):
                self.goes_on_to = tails


# What a function keeps: the convention says r1 and r14 to r31, and here it's shown that it does.
STEP = re.compile(
    r"\{ uint32_t ea = r1 \+ (0x[0-9A-F]+)u; st32\(ea, r1\); r1 = ea; \}"   # 1: the frame
    r"|\br1 = r1 \+ (0x[0-9A-F]+)u;"                                         # 2
    r"|\bst32\(r1 \+ (0x[0-9A-F]+)u, r(\d+)\);"                              # 3, 4: put away
    r"|\br(\d+) = ld32\(r1 \+ (0x[0-9A-F]+)u\);"                             # 5, 6: taken back
    r"|\br(\d+) = c->r\[(\d+)\];"                                            # 7, 8: after a call
    r"|(?<![=!<>] )(?<!\w)r(\d+) = "                                         # 9: anything else
    r"|\bgoto (L_\w+);"                                                      # 10
    r"|\b(return)\b")                                                        # 11
KEPT = frozenset([1, *range(14, 32)])


MANY = re.compile(r"\{ uint32_t ea = r1 \+ (0x[0-9A-F]+)u; ((?:st32\(ea \+ \d+, r\d+\); |r\d+ = ld32\(ea \+ \d+\); )+)\}")


def one_by_one(match):
    return re.sub(r"\(ea \+ (\d+)", lambda each: "(r1 + 0x%Xu" % ((int(match[1], 16) + int(each[1])) & 0xFFFFFFFF), match[2])


def not_kept(body):
    """The registers of KEPT that may come out changed, by the function's own doing."""
    if not re.search(r"(?<!\w)r(?:1|1[4-9]|2\d|3[01]) = ", "\n".join(body[2:])):
        return frozenset()
    labels = {LABEL.match(line)[1]: index for index, line in enumerate(body) if LABEL.match(line)}
    # Before a line: r1's distance from where it was, the registers that aren't theirs, and what is in the frame.
    entry = (0, frozenset(), frozenset())
    at, work, bad = {0: entry}, [0], set()

    def flow(index, state):
        old = at.get(index)
        if old is None:
            at[index] = state
        else:
            merged = (old[0] if old[0] == state[0] else None, old[1] | state[1], old[2] & state[2])
            if merged == old:
                return
            at[index] = merged
        work.append(index)

    start = next((index for index, line in enumerate(body) if index and not re.match(r"    (?:uint\d+_t|double|float) ", line)), 0)
    at = {start: entry}
    work = [start]
    while work:
        index = work.pop()
        frame, changed, away = at[index]
        ends = False
        while True:
            line = MANY.sub(one_by_one, body[index]) if "ea = r1 + " in body[index] else body[index]
            switch = "switch (" in line
            conditional = line.lstrip().startswith("if (") or switch
            for step in STEP.finditer(line):
                if step[1]:
                    frame = None if frame is None else (frame + int(step[1], 16)) & 0xFFFFFFFF
                elif step[2]:
                    frame = None if frame is None else (frame + int(step[2], 16)) & 0xFFFFFFFF
                elif step[3]:
                    if frame is not None:
                        slot, register = (frame + int(step[3], 16)) & 0xFFFFFFFF, int(step[4])
                        away = frozenset(item for item in away if item[0] != slot)
                        if register in KEPT and register not in changed:
                            away |= {(slot, register)}
                elif step[5]:
                    register = int(step[5])
                    if register == 1:
                        frame = None
                    elif register in KEPT:
                        slot = None if frame is None else (frame + int(step[6], 16)) & 0xFFFFFFFF
                        changed = changed - {register} if (slot, register) in away else changed | {register}
                elif step[7]:
                    if step[7] != step[8]:
                        changed = changed | {int(step[7])}
                elif step[9]:
                    register = int(step[9])
                    if register == 1:
                        frame = None
                    elif register in KEPT:
                        changed = changed | {register}
                elif step[10]:
                    if step[10] not in labels:
                        return KEPT
                    flow(labels[step[10]], (frame, changed, away))
                    ends = ends or not conditional
                elif step[11] and switch:
                    ends = True  # past a table's end: never reached
                elif step[11]:
                    bad |= changed
                    if frame != 0:
                        bad.add(1)
                    ends = ends or not conditional
            index += 1
            if ends or index == len(body):
                break
            if index in at:  # a join
                flow(index, (frame, changed, away))
                break
            if LABEL.match(body[index]):
                flow(index, (frame, changed, away))
                break
    return frozenset(bad)


class Lean:
    """What is known of all functions together."""

    def __init__(self, functions):
        self.functions = functions
        self.free = without_checks(functions)
        self.inline = {name for name, function in functions.items() if function.inline}
        # The helpers that make a frame for others, and what a compiler made with them.
        self.loses = {name for name, function in functions.items() if function.checked and not_kept(function.body)}
        self.loses |= {name for name, function in functions.items() if self.loses.intersection(function.calls)}
        called = {match[4] for function in functions.values() for line in function.body if "c->lr = " in line
                  for match in DIRECT.finditer(line)}
        self.arguments, self.gives_back = {}, set()
        for name in called - self.inline:
            function = functions.get(name)
            if function is None or not function.checked:
                continue
            arguments, gives_back = signature(function)
            if arguments or gives_back:
                self.arguments[name] = arguments
                if gives_back:
                    self.gives_back.add(name)

    def keeps_all(self, calls):
        return not self.loses.intersection(calls)

    def head(self, name):
        return "%s g%s(Cpu* __restrict c%s)" % ("uint32_t" if name in self.gives_back else "void", name[1:],
                                                "".join(", uint32_t a%d" % register for register in self.arguments[name]))


def loaded_first(function):
    """The registers loaded into locals at the start, and the line after that."""
    loaded, first = set(), 1
    while first < len(function.body) and re.match(r"    (?:uint\d+_t|double|float) ", function.body[first]):
        loaded |= {int(register) for register in re.findall(r"\br(\d+) = c->r\[\1\]", function.body[first])}
        first += 1
    return loaded, first


def signature(function):
    """The arguments it reads first and then maybe writes, and whether each return has put r3 down."""
    loaded, first = loaded_first(function)
    text = "\n".join(function.body[first:])
    arguments = []
    for register in ARGUMENTS:
        if register not in loaded:
            continue
        use = re.search(r"(?<![\w.])r%d\b(?! = c->r\[)" % register, text)
        # Written before it's read, as far as the text goes. If not on all ways, it's read from memory, as it was.
        if use and not re.match(r" = (?!.*?\br%d\b)" % register, text[use.end():].split(";", 1)[0]):
            arguments.append(register)
    returns = [line for line in function.body for _ in RETURNS.findall(line)]
    gives_back = bool(returns) and "MUSTTAIL" not in text and "ppc_unimplemented" not in text and \
        all(re.search(r"\bc->r\[3\] = r3; (?:c->\S+ = \S+; )*return;", line) and len(RETURNS.findall(line)) == 1 for line in returns)
    return arguments, gives_back


def read(path):
    """The file as a list of lines and Functions."""
    items, name, body = [], None, None
    for line in path.read_text().split("\n"):
        if name is None:
            head = HEAD.match(line)
            if head:
                name, body = head[1], []
            else:
                items.append(line)
        elif line == "}":
            items.append(Function(name, body))
            name = None
        else:
            body.append(line)
    if name is not None:
        sys.exit("lean_calls: %s: %s doesn't end" % (path, name))
    return items


def without_checks(functions):
    free = {name for name, function in functions.items() if function.leaf}
    grew = True
    while grew:
        grew = False
        for name, function in functions.items():
            # In rounds, so that what it goes on to was free before it: no circle can come of it.
            if name not in free and function.goes_on_to and all(
                    target in free or (target in functions and functions[target].checked and not functions[target].goes_on_to)
                    for target in function.goes_on_to):
                free.add(name)
                grew = True
    return free


def unchecked_call(lines, free):
    return any(call in free or call == "ppc_dispatch" for line in lines for call in CALL.findall(line))


def lean_body(function, lean, used):
    body = list(function.body)
    labels = {LABEL.match(line)[1]: index for index, line in enumerate(body) if LABEL.match(line)}
    any_call = None

    def loop(match, index):
        nonlocal any_call
        if match[1] in labels:
            check = unchecked_call(body[labels[match[1]]:index + 1], lean.free)
        else:
            if any_call is None:
                any_call = unchecked_call(body, lean.free)
            check = any_call
        return match[0].replace("PPC_LOOP()", "PPC_LOOP_CHECK(c)") if check else match[0]

    out = [LOOP.sub(lambda match, index=index: loop(match, index), line) if "PPC_LOOP" in line else line
           for index, line in enumerate(body)]
    # One that isn't loaded at the start holds nothing before the first call.
    kept = KEPT & loaded_first(function)[0] if lean.keeps_all(function.calls) else frozenset()
    out = [lean_line(line, lean, used, kept) for line in out]
    if function.name in lean.arguments:
        for register in lean.arguments[function.name]:
            for index in range(1, len(out)):
                if re.search(r"\br%d = c->r\[%d\]" % (register, register), out[index]):
                    out[index] = out[index].replace("r%d = c->r[%d]" % (register, register), "r%d = a%d" % (register, register), 1)
                    break
        if function.name in lean.gives_back:
            out = [RETURNS.sub("return r3;", line) for line in out]
    return out[1:] if function.name in lean.free else out


def lean_line(line, lean, used, kept):
    """`kept`: the registers that needn't be read again after a call."""
    def take_up(text, gone=()):
        return TAKEN_UP.sub(lambda each: "" if each[1] == each[2] and (int(each[1]) in gone or int(each[1]) in kept)
                            else each[0], text)

    def direct(match):
        put_down, name = match[3], match[4]
        if name in lean.inline:
            used.add(name)
            return "%s%s i%s(c);%s" % (match[2], put_down, name, take_up(match[5]))
        if name not in lean.arguments:
            return "%s%s%s %s(c);%s" % (match[1], match[2], put_down, name, take_up(match[5]))
        given = "".join(", r%d" % register if register in kept or "c->r[%d] = r%d;" % (register, register) in put_down
                        else ", c->r[%d]" % register
                        for register in lean.arguments[name])
        gone, back = (), ""
        if name in lean.gives_back and " r3 = c->r[3];" in match[5]:
            gone, back = (3,), "r3 = "
        return "%s%s%s %sg%s(c%s);%s" % (match[1], match[2], put_down, back, name[1:], given, take_up(match[5], gone))

    if "(c);" in line and "c->lr = " in line:
        line = DIRECT.sub(direct, line)
        line = BY_ADDRESS.sub(lambda match: match[1] + "ppc_dispatch_to(c, t);" + take_up(match[2]), line)
    return line


def lean_function(function, lean, used):
    """Its lines, with those that others call it by."""
    body = lean_body(function, lean, used)
    if function.name not in lean.arguments:
        return ["void %s(Cpu* __restrict c) {" % function.name, *body, "}"]
    arguments = "".join(", c->r[%d]" % register for register in lean.arguments[function.name])
    return [lean.head(function.name) + " {", *body, "}",
            "void %s(Cpu* __restrict c) { g%s(c%s); }" % (function.name, function.name[1:], arguments)]


def lean_folder(gen, out):
    """Parts of split functions take everything up again, as their locals come from a structure."""
    out.mkdir(parents=True, exist_ok=True)
    files = {path.name: read(path) for path in sorted(gen.glob("code_*.c"))}
    functions = {item.name: item for items in files.values() for item in items if isinstance(item, Function)}
    lean = Lean(functions)
    changed = write(out / "lean.h", "\n".join(lean.head(name) + ";" for name in sorted(lean.arguments)) + "\n")
    for name, items in files.items():
        used, lines, first = set(), [], None
        for item in items:
            if isinstance(item, Function):
                first = len(lines) if first is None else first
                lines += lean_function(item, lean, used)
            else:
                # The parts of a split function: a loop may go from one to another.
                if PART.match(item):
                    first = len(lines) if first is None else first
                item = item.replace("PPC_LOOP()", "PPC_LOOP_CHECK(c)")
                lines.append(lean_line(item, lean, used, frozenset()))
        # Before the first function, or what of a split one comes before it: after the file's includes.
        place = max((index for index, line in enumerate(lines[:first]) if line.startswith("#include")), default=-1) + 1
        copies = ['#include "lean.h"']
        for target in sorted(used):
            copies += ["static inline __attribute__((always_inline)) void i%s(Cpu* __restrict c) {" % target,
                       *functions[target].body[1:], "}"]
        changed += write(out / name, "\n".join(lines[:place] + copies + lines[place:]))
    for path in out.glob("code_*.c"):
        if path.name not in files:
            path.unlink()
    print("lean_calls: %d functions, %d without a check, %d written into callers, %d given arguments, %d keep no registers, "
          "%d files changed" % (len(functions), len(lean.free), len(lean.inline), len(lean.arguments), len(lean.loses), changed))


def write(path, text):
    if path.exists() and path.read_text() == text:
        return 0
    path.write_text(text)
    return 1


if __name__ == "__main__":
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    lean_folder(pathlib.Path(sys.argv[1]), pathlib.Path(sys.argv[2]))
