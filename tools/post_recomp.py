#!/usr/bin/env python3
"""What recomp.py's C needs before the 360 gets it; decompile.py runs it.

usage: tools/post_recomp.py FOLDER        FOLDER: recomp.py's output (code_*.c)

Entries: a function that a jump table enters midway starts with a switch over c->pc. recomp.py puts it before the
locals are loaded from the registers, so those entries ran on whatever the locals held. It goes after them here.

Size: a 360 runs a function of any size, but Xenia translates each one as a whole into a buffer of fixed size. So a
function of over SPLIT_LINES lines, about 8 KB, becomes parts of about PART_LINES, each its own function, and a driver
that calls them (what made X360 Mobile write past that buffer was another thing, tools/tail_branches.py's):
  - the locals live in a structure of the driver's; a part loads them where it's entered and saves them where it's left;
  - a jump into another part, or running on into the next, returns that place's number, and the driver goes there;
  - a return, or a tail call out of the function, is done by the driver.

Floats: recomp.py moves one through an integer (st32(ea, f32_as_u32((float)x))); here it's a stf32 or ldf32, which
tools/stage.py makes the CPU's own stfs and lfs, and tells why.
tests/host/post_recomp_test.py compares the two forms.
"""
import pathlib
import re
import sys

SPLIT_LINES = 800
PART_LINES = 500
DONE, TAIL = "0xFFFFFFFFu", "0xFFFFFFFEu"

ENTRIES = "    if (c->pc != 0x"
HEAD = re.compile(r"^void (f_\w+)\(Cpu\* __restrict c\) \{$")
LOCALS = re.compile(r"^    (uint32_t|uint64_t|uint8_t|int32_t|double|float) (\w+(?: = [^;{}]*)?(?:, \w+(?: = [^;{}]*)?)*);$")
LABEL = re.compile(r"^(L_\w+): ?;")
GOTO = re.compile(r"\bgoto (L_\w+);")
TAIL_CALL = re.compile(r"MUSTTAIL return (\w+)\(c\);")
RETURN = re.compile(r"\breturn;")

FLOAT_MOVES = (
    (re.compile(r"\bst32\(ea, f32_as_u32\(\(float\)((?:c->)?\w[\w.\[\]]*)\)\);"), r"stf32(ea, \1);"),
    (re.compile(r"\buint32_t w = ld32\(ea\); double v = ppc_lfs_value\(w\);"), "uint32_t w = ld32(ea); double v = ldf32(ea);"),
)


def fail(name, why):
    sys.exit("post_recomp: %s: %s" % (name, why))


def split_function(name, body):
    """The driver and parts, as text, of the function whose lines between { and } are `body`."""
    first = 1 if body[0].startswith("    PPC_ENTER(") else fail(name, "doesn't start with PPC_ENTER")
    fields = []  # (type, name)
    while LOCALS.match(body[first]):
        kind, names = LOCALS.match(body[first]).groups()
        fields += [(kind, item.split(" = ")[0]) for item in re.split(r", (?=\w+(?: = |,|$))", names)]
        first += 1
    code = body[first:]
    if any(LOCALS.match(line) for line in code):
        fail(name, "declares a local after its first instruction")

    # Cut where no statement is open.
    parts, depth = [[]], 0
    for line in code:
        if depth == 0 and len(parts[-1]) >= PART_LINES:
            parts.append([])
        parts[-1].append(line)
        depth += line.count("{") - line.count("}")
        if depth < 0:
            fail(name, "has unbalanced braces")
    if depth:
        fail(name, "has unbalanced braces")

    where = {LABEL.match(line)[1]: index for index, part in enumerate(parts) for line in part if LABEL.match(line)}
    entries = [[] for _ in parts]  # each part's labels that others jump to; entry 0 is its start
    for index, part in enumerate(parts):
        for line in part:
            for label in GOTO.findall(line):
                if label not in where:
                    fail(name, "jumps to %s, which it doesn't have" % label)
                if where[label] != index and label not in entries[where[label]]:
                    entries[where[label]].append(label)

    save = " ".join("s->%s = %s;" % (field, field) for _, field in fields)
    output = ["struct %s_locals { %s PpcFunc tail; };" % (name, " ".join("%s %s;" % field for field in fields))]
    for index, part in enumerate(parts):
        output.append("static __attribute__((noinline)) uint32_t %s_part%d(Cpu* __restrict c, struct %s_locals* __restrict s, "
                      "uint32_t entry) {" % (name, index, name))
        output += ["    %s %s = s->%s;" % (kind, field, field) for kind, field in fields]
        if entries[index]:
            output.append("    switch (entry) { %s }" % " ".join(
                "case %du: goto %s;" % (number, label) for number, label in enumerate(entries[index], 1)))

        def jump(match):
            label = match[1]
            if where[label] == index:
                return match[0]
            return "{ SAVE_LOCALS; return 0x%Xu; }" % (where[label] << 16 | entries[where[label]].index(label) + 1)

        output.append("#define SAVE_LOCALS %s" % (save or "(void)0"))
        for line in part:
            code_only = line.split("/*")[0]
            if "return" in RETURN.sub("", TAIL_CALL.sub("", code_only)):
                fail(name, "returns in a way post_recomp.py doesn't know: %s" % line.strip()[:120])
            line = GOTO.sub(jump, line)
            line = RETURN.sub("return %s;" % DONE, line)
            output.append(TAIL_CALL.sub(r"{ s->tail = \1; return %s; }" % TAIL, line))
        if index + 1 < len(parts):
            output.append("    SAVE_LOCALS; return 0x%Xu;" % (index + 1 << 16))
        else:
            output.append("    return %s;" % DONE)
        output += ["#undef SAVE_LOCALS", "}"]

    # The structure is in a function of its own: a tail call can't be made with its address handed out.
    output += ["static __attribute__((noinline)) PpcFunc %s_run(Cpu* __restrict c) {" % name,
               "    struct %s_locals s;" % name]
    for line in body[1:first]:  # the values the locals start with
        kind, names = LOCALS.match(line).groups()
        output += ["    s.%s;" % item for item in re.split(r", (?=\w+(?: = |,|$))", names) if " = " in item]
    output += ["    uint32_t next = 0;", "    while (next < %s) {" % TAIL, "        switch (next >> 16) {"]
    output += ["        case %d: next = %s_part%d(c, &s, next & 0xFFFFu); break;" % (index, name, index)
               for index in range(len(parts))]
    output += ["        }", "    }", "    return next == %s ? s.tail : 0;" % TAIL, "}",
               "void %s(Cpu* __restrict c) {" % name, body[0], "    PpcFunc tail = %s_run(c);" % name,
               "    if (tail) { MUSTTAIL return tail(c); }", "}"]
    return output


def load_before_entries(lines):
    """Moves each switch over c->pc after the locals; returns how many moved."""
    moved = 0
    for at, line in enumerate(lines):
        if line.startswith(ENTRIES):
            end = at + 1
            while LOCALS.match(lines[end]):
                end += 1
            if end > at + 1:
                lines[at:end] = lines[at + 1:end] + [line]
                moved += 1
    return moved


def post_process(text):
    """`text` as the 360 needs it, how many entry switches moved, and the names of the functions split."""
    lines, output, names, at = text.split("\n"), [], [], 0
    moved = load_before_entries(lines)
    while at < len(lines):
        head = HEAD.match(lines[at])
        if head:
            end = lines.index("}", at)
            if end - at > SPLIT_LINES:
                output += split_function(head[1], lines[at + 1:end])
                names.append(head[1])
                at = end + 1
                continue
        output.append(lines[at])
        at += 1
    return "\n".join(output), moved, names


def process_folder(folder):
    """Rewrites the folder's code; to be run once on recomp.py's output."""
    moved, total = 0, []
    for path in sorted(pathlib.Path(folder).glob("code_*.c")):
        before = path.read_text()
        text, count, names = post_process(before)
        for pattern, replacement in FLOAT_MOVES:
            text = pattern.sub(replacement, text)
        if text != before:
            path.write_text(text)
            moved += count
            total += names
    print("post_recomp: %d functions load their registers before a midway entry; %d split: %s"
          % (moved, len(total), " ".join(total)))


if __name__ == "__main__":
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    process_folder(sys.argv[1])
