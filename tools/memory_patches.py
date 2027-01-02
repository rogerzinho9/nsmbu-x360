#!/usr/bin/env python3
"""Makes the game reserve less memory than on the Wii U, which gives it 1 GB, and use it by the page; decompile.py runs it.

usage: tools/memory_patches.py FOLDER [BUILD]        FOLDER: recomp.py's output (code_*.c). Running it again changes nothing.
BUILD: the executable's, by its name in nsmbu-recomp/recomp/builds.py. The addresses here are EU_V0's, the first disc's.

The game takes all of MEM2 in one heap and gives fixed parts of it away at boot. Each patch changes the constant one
instruction loads. A cache that turns out too small shows as a null pointer in the world map, not at boot.
"""
import pathlib
import re
import sys

MB = 1 << 20
# The instruction's address: the constant the game has, the one it gets.
PATCHES = {
    # CourseSelectCacheMgr, the world map's cache, whole, then its heaps A and B; what is left, 32 MB, is its actors'. A and B
    # hold the worlds, 134 MB there and 12 MB without what stays in a file (src/world_cache.h).
    0x021AF3AC: (180 * MB, 64 * MB),
    0x021AF404: (112 * MB, 20 * MB),
    0x021AF414: (52 * MB, 12 * MB),
    # CommentMgr, for players' Miiverse comments, a service that is gone: eleven heaps for the models of the characters
    # who wrote them (the constant is 16 KB more than the size), one more (4 KB less), and the room to receive them in.
    0x0297A6F4: (0x130000, 0x10000),
    0x0297A764: (0xE0000, 0xB000),
    0x0297A7C8: (4 * MB, 64 << 10),
    # DynamicTextureAllocator's part of MEM2 (the rest of it is MEM1): some of a course's 1280x720 effect textures, 3.5 MB
    # each. Its other use, saving MEM1 while the HOME menu is up, is one this port doesn't have. The room, then its size.
    0x02983D04: (32 * MB, 8 * MB),
    0x02983D1C: (32 * MB, 8 * MB),
}

# Constants earlier versions of this file put there.
# ActorUnitHeap's 512 parts of 128 KB, one for each actor, were once 112: too few for the world map.
# SoundHeap and the archive player's part of it were once 12 to 78 MB: too few for the music. guest_sound_heap has a say now.
RESTORED = {0x020095E8: (112, 512), 0x02027468: (12 * MB + 0x10000, 0x0F010000), 0x02027554: (12 * MB, 240 * MB)}
EARLIER = {0x021AF3AC: (44 * MB, 80 * MB, 96 * MB), 0x021AF404: (24 * MB, 32 * MB), 0x021AF414: (32 * MB,),
    0x02027468: (72 * MB + 0x10000, 78 * MB + 0x10000), 0x02027554: (72 * MB, 78 * MB)}

# What sead's heaps now do: memory is given to a block's pages as it is handed out (src/guest_memory.c). The address of an
# instruction: what runs before it, in terms of the registers there. A block of an ExpHeap starts with 16 bytes: the
# links of its list, its size at 8 and, at 12, how far past them its bytes start.
BLOCK, COMMIT, RELEASE = "guest_heap_block(c, %s);", "guest_heap_commit(%s);", "guest_heap_release(%s);"
SPARSE = "guest_heap_sparse(c, %d);"
# Calls that ask a heap for a block whose pages get memory later, if at all: the new heap in ExpHeap's, FrameHeap's and
# UnitHeap's create; all that is free, taken and given back only to have the heap around it shrink, twice; the pool of GX2's
# command buffers and DynamicTextureAllocator's, which are only addresses here; and the vertices of the twelve kinds of
# layers a course's tiles are drawn in, 45 MB in the title's alone.
SPARSE_CALLS = [0x029B7ABC, 0x029B948C, 0x029BAB74, 0x02983588, 0x02984A54, 0x029AF75C, 0x02983D10, 0x024EF4D0, 0x024EF550,
    0x024EF5D0, 0x024EF650, 0x024EF6D0, 0x024EF750, 0x024EF7D8, 0x024EF85C, 0x024EF8E4, 0x024EF970, 0x024EF9F8, 0x024EFA80]
HOOKS = {
    # SoundHeap's size and its archive player's, as large as there are addresses for.
    0x0202746C: "r3 = guest_sound_heap(r3);",
    0x02027558: "r0 = guest_sound_heap(r0);",
    # CourseSelectCacheMgr's heap and SoundHeap, made at boot and kept, go below MEM2, or above it, and leave its addresses to the
    # courses. ExpHeap's create, about to ask the parent for the block; then the search for the heap an address is in, which
    # goes down from the root heap, as a parent holds its children's addresses.
    0x021AF3D0: "guest_heap_low_next(c);",
    0x021AF3D4: "guest_heap_low_made();",
    0x020274A0: "guest_heap_low_next(c);",
    0x020274A4: "guest_heap_low_made();",
    0x029B7AB8: "if ((r6 = guest_heap_low(c, r28)) != 0u) goto L_029B7AE8;",
    0x029BA694: "r3 = guest_heap_low_of(r27, r3);",
    # A wave's file in a group of sounds, as a player of it looks it up (src/platform/sound_stream.h).
    0x02A91AC8: "sound_stream_wave(r3);",
    0x02A91AFC: "sound_stream_wave(r3);",
    # Where ExpHeap, FrameHeap and UnitHeap give no block, for the log: the heap, and the bytes asked for.
    0x029B8968: "guest_heap_failed(r27, r28);",
    0x029B9A1C: "guest_heap_failed(r29, r27);",
    0x029BAE5C: "guest_heap_failed(r29, 0u);",
    # ExpHeap: a block from the start of a free one, the same aligned, from its end, and the same aligned. What is left
    # of the free one may be too small to be a block; then it is all taken.
    0x029B8174: BLOCK % "r31, r9, r30",
    0x029B8318: BLOCK % "r31, 16u + r9, r28",
    0x029B84E8: BLOCK % "r31, 16u, r29",
    0x029B8538: BLOCK % "r30, 16u + ld32(r30 + 12u), ld32(r30 + 8u)",
    0x029B86F8: BLOCK % "r31, 16u, r11",
    0x029B8744: BLOCK % "r30, 16u + ld32(r30 + 12u), r8",
    0x029B8B94: RELEASE % "r31 + 16u, r9",
    # Shrinking a block from its start, by little and by enough to leave a block, and from its end.
    0x029B8CD4: COMMIT % "r7 + 12u, 4u",
    0x029B8D18: COMMIT % "r24, 16u" + " " + RELEASE % "r31 + 16u, r25 - 16u",
    0x029B8EB4: COMMIT % "r4, 16u" + " " + RELEASE % "r4 + 16u, r7 - 16u",
    # The one free block of an empty heap, whose space grows up or down.
    0x029B7970: COMMIT % "r4, 16u" + " " + RELEASE % "r4 + 16u, ld32(r31 + 28u) - 0xC4u",
    0x029B79AC: COMMIT % "r4, 16u" + " " + RELEASE % "r4 + 16u, ld32(r31 + 28u) - 0xC4u",
    # Any heap's object.
    0x029B9F94: COMMIT % "r31, 0xC4u",
    # FrameHeap: from its start, from its end, and freeing everything.
    0x029B9998: BLOCK % "r31, 0u, r27",
    0x029B9A44: BLOCK % "r31, 0u, r27",
    0x029B9AE0: RELEASE % "ld32(r31 + 0x90u), r3 - ld32(r31 + 0x90u)",
    # UnitHeap: the list of its units, which goes through them, then a unit taken and given back.
    0x029BA9AC: COMMIT % "r6 + r7, 4u",
    0x029BA9C8: COMMIT % "r10 + r12, 4u",
    0x029BAE84: BLOCK % "r31, 0u, ld32(r29 + 0x90u)",
    0x029BAF28: RELEASE % "r31 + 4u, ld32(r30 + 0x90u) - 4u",
    # A quad put among a layer's.
    0x024F0ECC: COMMIT % "r11 + r24, 0x88u",
    # A layer as it is made: every quad there is room for set to 0, which gave memory to all of it (on the console alone; the
    # emulator lets writes without memory pass). The game copies a whole quad there before it draws it.
    0x024EFB00: "guest_heap_zero(ld32(r30 + 0x3B4u), r10 * 0x88u); goto L_024EFBF8;",
    # The world map's cache, loading its next entry at boot; and an archive looked up by its name.
    0x021AF508: "if (world_cache_skips(r30)) goto L_021AF6AC;",
    0x02982B60: "world_cache_want(c, r3, r4, 0x101AC2F8u);",
    # An archive just unpacked, about to be flushed from the CPU's cache.
    0x029816A0: "world_cache_unpacked(r3, r4);",
    # The game's two unpackers (src/yaz0.h): of an archive that comes in pieces, past the header's; and of a whole one.
    0x029BFF9C: "r3 = (uint32_t)yaz0_unpack((Yaz0 *)(uintptr_t)r30, (const uint8_t *)(uintptr_t)r6, r31); goto L_029C01AC;",
    0x029BFC20: "r0 = yaz0_unpack_whole((uint8_t *)(uintptr_t)r3, (const uint8_t *)(uintptr_t)r4); goto L_029BFD68;",
    # A compressed file's reader, with the size of its buffer, 10 MB for most: what is shorter is read whole and unpacked with
    # all of it still there, 9 MB more than a course coming in after the world map has. By 1 MB the game unpacks as it reads.
    0x029C027C: "if (!ld32(r25 + 0x54u) && ld32(r25 + 0x50u) > 0x100000u) st32(r25 + 0x50u, 0x100000u);",
    # The notice at the start, of the Wii Remote and the GamePad, stays 180 frames at least. The loading alone counts now.
    0x0293186C: "r0 = 180u;",
    # The sounds a player has, gone through as a scene opens. Until the sounds' archive is open there is no player, and this
    # read what is at a null pointer.
    0x0296843C: "if (r3 < 0x10000u) goto L_029684F4;",
    # The choice between Wii Remote and GamePad before the number of players: it doesn't open, which leaves the first, the
    # one the game puts there itself. Going back from the next page, and from the characters', goes to the page before it.
    0x0293CD70: "r0 = 0u; st8(r3 + 0x3960u, r0); st8(r3 + 0x3961u, r0);",
    0x0293CEF8: "goto L_0293CF28;",
    0x0293D144: "r4 -= 0x20u;",
    # The sound driver, made by the first thread that asks for it (src/platform/sound_driver.h).
    0x02A890E0: "r0 = sound_driver_made(c);",
    0x02A890FC: "sound_driver_done();",
    # The six buffers agl's renderer records its commands in, 4 MB each: the title uses 0.3 of all of them.
    0x02A0DAE4: "if (r28 > 0x100000u) r28 = 0x100000u;",
}
# The steps in which the game's menus wait for a choice, the pause menu's among them (src/platform/course_menu.h).
for step in (0x02515644, 0x025160E8, 0x0251F66C, 0x0253E5C8, 0x0253EC34, 0x02562F50, 0x02565864, 0x025CF1B8, 0x025D1C5C, 0x025D49B0,
             0x025D9128):
    HOOKS[step] = "course_menu_waits();"
for call in SPARSE_CALLS:
    HOOKS[call], HOOKS[call + 4] = SPARSE % 1, SPARSE % 0

# The disc with New Super Luigi U too: how far each of the addresses above is from there on. Where both executables have the same
# function, as in all but the last dozen, its instructions were compared; those others were read side by side.
NSLU_SHIFTS = (
    (0x0202746C, 0x1F84), (0x02027558, 0x1FE0), (0x021AF3AC, 0x65F4), (0x024EF4D0, 0x198B8), (0x02515644, 0x1B7D0), (0x025160E8, 0x1B81C),
    (0x0251F66C, 0x1D088), (0x0253E5C8, 0x1DB58), (0x0253EC34, 0x1DB68), (0x02562F50, 0x1E65C), (0x02565864, 0x1E664), (0x025CF1B8, 0x24CE0),
    (0x025D49B0, 0x33DB8), (0x025D9128, 0x35C14), (0x0293186C, 0x659AC), (0x0293CD70, 0x65A30), (0x0296843C, 0x6B270), (0x0297A6F4, 0x6C4E4),
    (0x0297A7C8, 0x6C4DC), (0x029816A0, 0x71110), (0x02983588, 0x713A4), (0x02984A54, 0x713AC), (0x029AF75C, 0x72A7C), (0x029B948C, 0x72AFC),
    (0x029BFC20, 0x75620), (0x02A0DAE4, 0x75E24), (0x02A890C8, 0xC55B8))
# What isn't the same there: the constants of CommentMgr, whose heaps are made larger; the page before the choice of players, 16
# bytes further on; and the world map's cache's variable.
NSLU_PATCHES = {
    0x0297A6F4: (21 << 16, 0xC000),
    0x0297A764: (17 << 16, 0x17000),
}
NSLU_HOOKS = {
    0x0293CD70: "r0 = 0u; st8(r3 + 0x3970u, r0); st8(r3 + 0x3971u, r0);",
    0x02982B60: "world_cache_want(c, r3, r4, 0x101D6AE0u);",
}
# Only there, at its own addresses. The extra films: nothing here decodes H.264, and the scene that plays one waited for the first
# picture on a black screen for good. Each counts as begun and over, so the game goes back to the list.
NSLU_OWN_HOOKS = {
    0x029A9908: "r3 = 1u;",
    0x029A9988: "r3 = 1u;",
    # And their button in the menu of saves is gone: the sixth of the parts whose names were just gone through there is looked up
    # as the game does, and its pane's first flag is whether it is seen. The cursor, going down from the coin battle or right from
    # SpotPass, stops at SpotPass.
    0x02643910: "{ c->r[1] = r1; c->r[3] = r31 + 0x2EA0u; c->r[4] = r26 + 0x28u; c->lr = 0x02643910u; f_02672410(c); "
                "uint32_t pane = c->r[3] ? ld32(c->r[3] + 0xCu) : 0u; if (pane) st8(pane + 0x44u, ld8(pane + 0x44u) & 0xFEu); }",
    0x0264541C: "r12 = 7u;",
    0x02645474: "r0 = 7u;",
}
BUILDS = ("EU_V0", "NSMBU_NSLU_EU")
HOOK_LABEL = re.compile(r"\bL_([0-9A-F]{8})\b")


def for_build(build):
    """The constants and the hooks at that executable's addresses."""
    if build not in BUILDS:
        sys.exit("memory_patches: not a build this knows: %s" % build)
    if build == "EU_V0":
        return {**PATCHES, **RESTORED}, HOOKS

    def shift(address):
        return next(by for start, by in reversed(NSLU_SHIFTS) if start <= address)
    hooks = {address + shift(address): HOOK_LABEL.sub(lambda m: "L_%08X" % (int(m[1], 16) + shift(address)), code)
             for address, code in {**HOOKS, **NSLU_HOOKS}.items()}
    hooks.update(NSLU_OWN_HOOKS)
    return {address + shift(address): value for address, value in {**PATCHES, **NSLU_PATCHES}.items()}, hooks


HOOK_MARK = "/* tools/memory_patches.py */"
DECLARATIONS = "".join("#include \"%s\" %s\n" % (name, HOOK_MARK) for name in ("guest_memory.h", "platform/sound_stream.h", "world_cache.h",
                                                                               "yaz0.h", "platform/course_menu.h", "platform/sound_driver.h", "text_run.h"))


# The game's loop that measures a text, by its instructions: length + 1; more than the limit?; place + 1; if so, out; the byte
# there; is it 0?; if not, again. At its beginning it skips what isn't the end (src/text_run.h), and then goes on as it was.
INSTRUCTION = re.compile(r"^.*/\* ([0-9A-F]{8}): ([0-9A-F]{8}) \*/.*$", re.M)
TEXT_RUN = "if (ld8(r%d + 1u)) { uint32_t run = text_run(ppc_ptr(r%d), (int32_t)(r%d - r%d)); r%d += run; r%d += run; }"
TEXT_LOOPS_LEAST = 600


def add_text_runs(text):
    found = [(line.start(), int(line[1], 16), int(line[2], 16)) for line in INSTRUCTION.finditer(text)]
    places = []
    for loop in zip(*(found[i:] for i in range(7))):
        add, compare, step, out, load, test, again = (code for _, _, code in loop)
        length, place, byte = add >> 21 & 31, step >> 21 & 31, load >> 21 & 31
        limit = compare >> 11 & 31
        if (again == 0x4082FFE8 and add == 0x38000001 | length << 21 | length << 16 and step == 0x38000001 | place << 21 | place << 16 and
                compare == 0x7C000000 | length << 16 | limit << 11 and out >> 16 == 0x4181 and
                load == 0x88000000 | byte << 21 | place << 16 and test == 0x2C000000 | byte << 16 and
                len({length, place, limit}) == 3 and length and place and byte not in (length, place, limit) and
                [address for _, address, _ in loop] == list(range(loop[0][1], loop[0][1] + 28, 4))):
            places.append((loop[0][0], TEXT_RUN % (place, place, limit, length, length, place)))
    for start, code in reversed(places):
        text = text[:start] + "    " + code + " " + HOOK_MARK + "\n" + text[start:]
    return text, len(places)


def add_hooks(text, hooks, left):
    text = "".join(line for line in text.splitlines(True) if HOOK_MARK not in line)
    added = False
    for address, code in hooks.items():
        at = text.find("/* %08X: " % address)
        if at < 0:
            continue
        start = text.rfind("\n", 0, at) + 1
        text = text[:start] + "    " + code + " " + HOOK_MARK + "\n" + text[start:]
        left.discard(address)
        added = True
    text, runs = add_text_runs(text)
    left.text_runs += runs
    added |= runs > 0
    if added:
        # Before the first function, or the first part of a split one.
        at = min(place for place in (text.find("\nvoid "), text.find("\nstatic ")) if place >= 0) + 1
        text = text[:at] + DECLARATIONS + text[at:]
    return text


class HooksLeft(set):
    text_runs = 0


def process_folder(folder, build="EU_V0"):
    patches, hooks = for_build(build)
    left, hooks_left = dict(patches), HooksLeft(hooks)
    for path in sorted(folder.glob("code_*.c")):
        text = new = path.read_text()
        for address, (old, value) in patches.items():
            line = re.compile(r"= 0u \+ 0x([0-9A-F]{8})u;( /\* %08X:)" % address)
            found = line.search(new)
            if not found:
                continue
            if int(found[1], 16) not in (old, value, *EARLIER.get(address, ())):
                sys.exit("memory_patches: %08X loads %s, not %08X: another version of the game?" % (address, found[1], old))
            new = line.sub(lambda m: "= 0u + 0x%08Xu;%s" % (value, m[2]), new)
            del left[address]
        new = add_hooks(new, hooks, hooks_left)
        if new != text:
            path.write_text(new)
    if left:
        sys.exit("memory_patches: no instruction at " + ", ".join("%08X" % a for a in left))
    if hooks_left:
        sys.exit("memory_patches: no instruction at " + ", ".join("%08X" % a for a in sorted(hooks_left)))
    if hooks_left.text_runs < TEXT_LOOPS_LEAST:
        sys.exit("memory_patches: only %d of the loops that measure a text" % hooks_left.text_runs)
    print("memory_patches: %d constants, %d calls from the heaps, %d texts measured" % (len(PATCHES), len(hooks), hooks_left.text_runs))


if __name__ == "__main__":
    process_folder(pathlib.Path(sys.argv[1]), *sys.argv[2:3])
