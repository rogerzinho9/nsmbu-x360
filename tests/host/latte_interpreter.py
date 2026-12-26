"""Runs a Latte (R700) shader's microcode for one vertex or pixel: the reference latte_shader_test.py holds the
translator to. Registers hold bits, so integers and floats are what the GPU has, not what the translator makes of them.
Semantics: nsmbu-recomp/vendor/cemu/Cafe/HW/Latte/LegacyShaderDecompiler."""
import math
import struct

INTEGER_OPS = {0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3A, 0x3B, 0x3C, 0x3D, 0x3E, 0x3F, 0x42, 0x43, 0x44, 0x45, 0x46, 0x47,
               0x48, 0x49, 0x18, 0x6C, 0x6D, 0x70, 0x71, 0x72, 0x73, 0x75}
TRANSCENDENTAL = set(range(0x61, 0x70)) | {0x73, 0x75, 0x79}
MAX_STEPS = 200000


def bits(x):
    if math.isnan(x):
        return 0x7FC00000
    if abs(x) > 3.4028234663852886e38:
        x = math.copysign(math.inf, x)
    return struct.unpack("<I", struct.pack("<f", x))[0]


def number(b):
    return struct.unpack("<f", struct.pack("<I", b & 0xFFFFFFFF))[0]


def flushed(b):
    return 0.0 if b & 0x7F800000 == 0 else number(b)


def exported(b):
    """An integer leaves the translated shader as the float of its value: Xenos registers hold no integers."""
    return float(signed(b)) if b & 0x7FFFFF and b >> 23 & 255 in (0, 255) else number(b)


def signed(b):
    return b - (1 << 32) if b >> 31 else b


class Unknown(Exception):
    """A NaN, infinity or value past what a float holds exactly: hardware differs there, so the case says nothing."""


def finite(x):
    if math.isnan(x) or math.isinf(x) or abs(x) > 1e30:
        raise Unknown()
    return x


class Shader:
    def __init__(self, microcode):
        self.words = struct.unpack("<%dI" % (len(microcode) // 4), microcode[:len(microcode) // 4 * 4])

    def flow(self):
        at = 0
        while True:
            low, high = self.words[at * 2], self.words[at * 2 + 1]
            yield at, low, high
            at += 1
            if not high >> 29 & 1 and high >> 21 & 1:
                return

    def group(self, at):
        """The instructions of an ALU group, its literals, and where the next one is."""
        group, literals, last = [], 0, False
        while not last:
            low, high = self.words[at], self.words[at + 1]
            at += 2
            last = low >> 31
            three = (high >> 13 & 31) >= 8
            sources = [(low & 511, low >> 10 & 3, low >> 9 & 1, low >> 12 & 1, 0 if three else high & 1),
                       (low >> 13 & 511, low >> 23 & 3, low >> 22 & 1, low >> 25 & 1, 0 if three else high >> 1 & 1)]
            if three:
                sources.append((high & 511, high >> 10 & 3, high >> 9 & 1, high >> 12 & 1, 0))
            literals = max([literals] + [s[1] + 1 for s in sources if s[0] == 253])
            group.append(dict(three=three, op=high >> 13 & 31 if three else high >> 7 & 0x7FF, sources=sources,
                              gpr=high >> 21 & 127, channel=high >> 29 & 3, clamp=high >> 31, index=low >> 26 & 7,
                              predicate=low >> 29 & 3, omod=0 if three else high >> 5 & 3,
                              write=1 if three else high >> 4 & 1, mask=0 if three else high >> 2 & 1,
                              sets=0 if three else high >> 3 & 1))
        used = set()
        for each in group:
            unit = 4 if not each["three"] and each["op"] in TRANSCENDENTAL else each["channel"]
            each["unit"] = 4 if unit in used else unit
            used.add(each["unit"])
        values = self.words[at:at + literals]
        return group, values, at + (literals + 1) // 2 * 2

    def integer_constants(self):
        """The constants an integer operation reads: ("block", bank, index) or ("register", index), and channel."""
        found = set()
        for _, low, high in self.flow():
            if not high >> 29 & 1:
                continue
            at, end = (low & 0x3FFFFF) * 2, ((low & 0x3FFFFF) + (high >> 18 & 127) + 1) * 2
            while at < end:
                group, _, at = self.group(at)
                for each in group:
                    if (each["op"] in INTEGER_OPS and not each["three"]) or (each["three"] and each["op"] >= 0x1C):
                        for source in each["sources"][:1 if each["three"] else 2]:
                            place = self.constant(source[0], low, high)
                            if place:
                                found.add((place, source[1]))
        return found

    @staticmethod
    def constant(select, low, high):
        if 128 <= select < 192:
            half = (select - 128) >> 5
            bank, base = (low >> 26 & 15, high >> 10 & 255) if half else (low >> 22 & 15, high >> 2 & 255)
            return "block", bank, base * 16 + (select & 31)
        return ("register", select - 256) if select >= 256 else None

    def run(self, registers, constants, sample, sizes):
        """constants(place) and sample(unit, coordinates, level) give four values: bits, and floats."""
        self.r = {k: list(v) for k, v in registers.items()}
        self.constants, self.sample, self.sizes = constants, sample, sizes
        self.exports, self.killed, self.address, self.last = {}, False, [0] * 4, [0] * 5
        self.predicate = True
        # stack: (what was active before the push); active: this pixel runs.
        active, stack, loops, at, steps = True, [], [], 0, 0
        while True:
            steps += 1
            if steps > MAX_STEPS:
                raise Unknown()
            low, high = self.words[at * 2], self.words[at * 2 + 1]
            following = at + 1
            if high >> 29 & 1:
                kind = high >> 26 & 15
                if kind == 9:
                    stack.append([active, True])
                if active:
                    result = self.alu(low, high)
                    if result is not None:
                        if kind == 14:
                            if result:
                                loops[-1][1] = active = False
                        else:
                            stack[-1][1] = result
                            active = result
                if kind in (10, 11):
                    for _ in range(kind - 9):
                        active = stack.pop()[0] and (not loops or loops[-1][1])
                elif kind == 15:
                    active = self.other(stack, loops)
            else:
                op = high >> 23 & 127
                if op == 1 and active:
                    for i in range((high >> 10 & 7) + (high >> 19 & 1) * 8 + 1):
                        self.fetch(*self.words[low * 2 + i * 4:low * 2 + i * 4 + 3])
                elif op in (6, 7):
                    loops.append([following, True, active])
                elif op == 5:
                    if active:
                        following = loops[-1][0]
                    else:
                        active = loops.pop()[2]
                elif op == 13:
                    active = self.other(stack, loops)
                elif op == 14:
                    for _ in range(high & 7):
                        active = stack.pop()[0] and (not loops or loops[-1][1])
                elif op in (0x27, 0x28) and active:
                    self.export(low, high)
                if high >> 21 & 1:
                    return self
            at = following

    @staticmethod
    def other(stack, loops):
        stack[-1][1] = not stack[-1][1]
        return stack[-1][0] and stack[-1][1] and (not loops or loops[-1][1])

    def reg(self, gpr):
        return self.r.setdefault(gpr, [0] * 4)

    def export(self, low, high):
        kind, base, gpr = low >> 13 & 3, low & 0x1FFF, low >> 15 & 127
        for i in range((high >> 17 & 15) + 1):
            picks = [high >> 3 * c & 7 for c in range(4)]
            self.exports[kind, base + i] = [exported(self.reg(gpr + i)[p]) if p < 4 else float(p == 5) for p in picks]

    def fetch(self, w0, w1, w2):
        op, unit, source = w0 & 31, w0 >> 8 & 255, self.reg(w0 >> 16 & 127)
        picks = [w1 >> 9 + 3 * c & 7 for c in range(4)]
        coordinates = [w2 >> 20 + 3 * c & 7 for c in range(4)]
        at = [source[p] if p < 4 else bits(float(p == 5)) for p in coordinates]
        if op == 14:
            return
        if op == 0:
            value = self.constants(("block", unit - 128, signed(source[w0 >> 24 & 3])))
        elif op == 4:
            width, height, slices, levels, deep = self.sizes(unit)
            value = [width, height, slices if deep else 0, levels]
        else:
            width, height, *_ = self.sizes(unit)
            at = [finite(flushed(b)) for b in at] if op != 3 else [signed(b) for b in at]
            for axis, size in ((0, width), (1, height)):
                offset = w2 >> 5 * axis & 31
                offset -= 32 if offset & 16 else 0
                if op == 3:
                    at[axis] = (at[axis] + 0.5) / size
                else:
                    at[axis] += offset / 2 / size
            level = {0x11: at[3], 0x19: at[3], 3: 0.0, 0x13: 0.0, 0x1B: 0.0, 0xF: 0.0}.get(op)
            if op == 0xF:
                corners = [(0.5, -0.5), (-0.5, 0.5), (0.5, 0.5), (-0.5, -0.5)]
                value = [bits(self.sample(unit, [at[0] + x / width, at[1] + y / height, at[2]], level)[0]) for x, y in corners]
            else:
                value = [bits(x) for x in self.sample(unit, at, level)]
                if 0x18 <= op <= 0x1B:
                    value = [bits(float((at[2] if op == 0x19 else at[3]) <= number(value[0])))] * 4
        to = self.reg(w1 & 127)
        for channel, pick in enumerate(picks):
            if pick != 7:
                to[channel] = value[pick] if pick < 4 else bits(float(pick == 5))

    def alu(self, low, high):
        """Runs a clause; the last predicate that updates the mask, or None."""
        result = None
        at, end = (low & 0x3FFFFF) * 2, ((low & 0x3FFFFF) + (high >> 18 & 127) + 1) * 2
        while at < end:
            group, literals, at = self.group(at)
            inputs = [[self.source(each, source, low, high, literals) for source in each["sources"]] for each in group]
            outputs, reduced, address = [], None, list(self.address)
            lanes = {each["unit"]: values for each, values in zip(group, inputs) if each["unit"] < 4}
            for each, values in zip(group, inputs):
                op, value = each["op"], None
                if not each["three"] and op in (0x50, 0x51):
                    total = sum(flushed(lanes[i][0]) * flushed(lanes[i][1]) for i in range(4))
                    value = bits(finite(total))
                elif not each["three"] and op == 0x52:
                    x, y, z = flushed(lanes[1][1]), flushed(lanes[0][1]), flushed(lanes[0][0])
                    if abs(z) >= abs(x) and abs(z) >= abs(y):
                        reduced = [-y, -x if z < 0 else x, z * 2, 5.0 if z < 0 else 4.0]
                    elif abs(y) >= abs(x):
                        reduced = [-z if y < 0 else z, x, y * 2, 3.0 if y < 0 else 2.0]
                    else:
                        reduced = [-y, z if x < 0 else -z, x * 2, 1.0 if x < 0 else 0.0]
                    value = bits(reduced[each["unit"]])
                elif not each["three"] and op in (0x16, 0x18):
                    address[each["channel"]] = math.floor(finite(flushed(values[0]))) if op == 0x16 else signed(values[0])
                elif not each["three"] and (0x20 <= op <= 0x23 or 0x42 <= op <= 0x45):
                    truth = self.test(op & 3 if op < 0x40 else op - 0x42, values, op >= 0x42)
                    if each["sets"]:
                        self.predicate = truth
                    if each["mask"]:
                        result = truth
                elif not each["three"] and (0x2C <= op <= 0x2F or 0x46 <= op <= 0x49):
                    self.killed = self.killed or self.test(op & 3 if op < 0x40 else op - 0x46, values, op >= 0x46)
                elif op != 0x1A or each["three"]:
                    value = self.operate(each, values)
                if value is not None and (each["omod"] or each["clamp"]):
                    x = flushed(value) * (1, 2, 4, 0.5)[each["omod"]]
                    value = bits(min(max(x, 0.0), 1.0) if each["clamp"] else x)
                outputs.append(value)
            for each, value in zip(group, outputs):
                self.last[each["unit"]] = value or 0
                on = each["predicate"] == 0 or (self.predicate if each["predicate"] == 3 else not self.predicate)
                if value is not None and each["write"] and on:
                    self.reg(each["gpr"])[each["channel"]] = value
            self.address = address
        return result

    @staticmethod
    def test(which, values, integer):
        a, b = (signed(v) for v in values) if integer else (finite(flushed(v)) for v in values)
        if not integer and a != b and abs(a - b) < 1e-4 * max(abs(a), abs(b), 1e-3):
            raise Unknown()  # too close to call after rounding
        return (a == b, a > b, a >= b, a != b)[which]

    def source(self, each, source, low, high, literals):
        select, channel, relative, negate, absolute = source
        if select < 128:
            value = self.reg(select)[channel]
        elif select < 192 or select >= 256:
            place = self.constant(select, low, high)
            if relative:
                place = place[:-1] + (place[-1] + self.address[each["index"]],)
            value = self.constants(place)[channel]
        else:
            value = {248: 0, 249: bits(1.0), 250: 1, 251: 0xFFFFFFFF, 252: bits(0.5)}.get(select)
            if select == 253:
                value = literals[channel]
            elif select >= 254:
                value = self.last[channel if select == 254 else 4]
        if absolute:
            value &= 0x7FFFFFFF
        return value ^ (negate << 31)

    def operate(self, each, values):
        op = each["op"]
        f = [flushed(v) for v in values]
        if each["three"]:
            if op in (0x10, 0x11, 0x12, 0x13, 0x14):
                return bits(finite((f[0] * f[1] + f[2]) * {0x11: 2, 0x12: 4, 0x13: 0.5}.get(op, 1)))
            integer = op >= 0x1C
            a = signed(values[0]) if integer else finite(f[0])
            if not integer and a and abs(a) < 1e-5:
                raise Unknown()
            return values[1] if (a == 0, a > 0, a >= 0)[op & 3] else values[2]
        a, b = values
        if op in (0, 1, 2, 3, 4, 5, 6):
            return bits(finite((f[0] + f[1], f[0] * f[1], f[0] * f[1], max(f[:2]), min(f[:2]), max(f[:2]), min(f[:2]))[op]))
        if 8 <= op <= 0xF:
            truth = self.test(op & 3, values, False)
            return (0xFFFFFFFF if truth else 0) if op >= 0xC else bits(float(truth))
        if op in (0x10, 0x11, 0x13, 0x14):
            x = finite(f[0])
            near = abs(x - round(x))
            if x != round(x) and near < 1e-4 * max(1, abs(x)):
                raise Unknown()
            return bits({0x10: x - math.floor(x), 0x11: math.trunc(x), 0x13: math.floor(x + 0.5), 0x14: math.floor(x)}[op])
        if op == 0x19:
            return a
        if op in (0x30, 0x31, 0x32):
            return (a & b, a | b, a ^ b)[op - 0x30]
        if op == 0x33:
            return ~a & 0xFFFFFFFF
        sa, sb = signed(a), signed(b)
        if op in (0x34, 0x35, 0x73, 0x75):
            exact = {0x34: sa + sb, 0x35: sa - sb}.get(op, sa * sb)
            if abs(exact) >= 1 << 24:
                raise Unknown()
            return exact & 0xFFFFFFFF
        if 0x36 <= op <= 0x39:
            return (max(sa, sb), min(sa, sb), max(a, b), min(a, b))[op - 0x36] & 0xFFFFFFFF
        if 0x3A <= op <= 0x3D:
            return 0xFFFFFFFF if (sa == sb, sa > sb, sa >= sb, sa != sb)[op - 0x3A] else 0
        if op in (0x3E, 0x3F):
            return 0xFFFFFFFF if (a > b, a >= b)[op - 0x3E] else 0
        if op in (0x6C, 0x6D):
            return bits(float(sa if op == 0x6C else a))
        if op in (0x70, 0x71, 0x72):
            return ((sa >> (b & 31)) if op == 0x70 else a >> (b & 31) if op == 0x71 else a << (b & 31)) & 0xFFFFFFFF
        x = finite(f[0])
        if op == 0x61:
            return bits(finite(2.0 ** x if x < 200 else math.inf))
        if op in (0x62, 0x63):
            return bits(math.log2(x) if x > 0 else finite(math.inf))
        if op in (0x64, 0x65, 0x66):
            return bits(1 / x if x else finite(math.inf))
        if op in (0x67, 0x68, 0x69):
            return bits(1 / math.sqrt(x) if x > 0 else finite(math.inf))
        if op == 0x6A:
            return bits(math.sqrt(x) if x >= 0 else finite(math.inf))
        if op in (0x6E, 0x6F):
            return bits((math.sin if op == 0x6E else math.cos)(x * 2 * math.pi))
        if op in (0x6B, 0x79):
            if x != round(x) and abs(x - round(x)) < 1e-4:
                raise Unknown()
            return math.trunc(x) & 0xFFFFFFFF
        raise NotImplementedError("opcode 0x%x" % op)
