#!/usr/bin/env python3
"""Reads and writes the game's text files, .msbt.

usage: tools/msbt.py FILE.msbt        prints each text's number, label and words.

A text is shown on one line: \\n for a new one, \\r before some of them, and what isn't text, such as a button's picture or a colour, as
<group.type:bytes>, which has to stay as it is.
"""
import re
import struct
import sys

HEADER = 0x20


def sections(data):
    """The header, then each section's name, its unused words and its bytes."""
    assert data[:8] == b"MsgStdBn" and data[8:10] == b"\xfe\xff", "not a big-endian .msbt"
    result, at = [], HEADER
    for _ in range(struct.unpack_from(">H", data, 14)[0]):
        name, size = struct.unpack_from(">4sI", data, at)
        result.append((name, data[at + 8:at + 16], data[at + 16:at + 16 + size]))
        at += (16 + size + 15) & ~15
    assert at == len(data) == struct.unpack_from(">I", data, 18)[0], "a size that isn't the file's"
    return data[:HEADER], result


def decode(raw):
    """A text's UTF-16 bytes, its closing zero left out."""
    out, at = [], 0
    while at < len(raw):
        unit = struct.unpack_from(">H", raw, at)[0]
        at += 2
        if unit == 0x0E:
            group, kind, size = struct.unpack_from(">3H", raw, at)
            out.append("<%d.%d:%s>" % (group, kind, raw[at + 6:at + 6 + size].hex()))
            at += 6 + size
        elif unit == 0x0F:
            out.append("</%s>" % raw[at:at + 4].hex())
            at += 4
        elif unit == 0:
            assert at == len(raw), "a zero inside a text"
        elif unit == 0x0A:
            out.append("\\n")
        elif unit == 0x0D:
            out.append("\\r")
        else:
            assert unit >= 0x20 and chr(unit) not in "<>\\", "%04X in a text" % unit
            out.append(chr(unit))
    return "".join(out)


def encode(text):
    out = b""
    for tag, close, line, letters in re.findall(r"<(\d+\.\d+:[0-9a-f]*)>|</([0-9a-f]{8})>|(\\[nr])|([^<>\\]+)", text):
        if tag:
            head, data = tag.split(":")
            group, kind = map(int, head.split("."))
            out += struct.pack(">4H", 0x0E, group, kind, len(data) // 2) + bytes.fromhex(data)
        elif close:
            out += b"\0\x0f" + bytes.fromhex(close)
        else:
            out += (letters or {"\\n": "\n", "\\r": "\r"}[line]).encode("utf-16-be")
    return out + b"\0\0"


def texts(data):
    body = next(body for name, _, body in sections(data)[1] if name == b"TXT2")
    count = struct.unpack_from(">I", body)[0]
    places = list(struct.unpack_from(">%dI" % count, body, 4)) + [len(body)]
    return [decode(body[a:b]) for a, b in zip(places, places[1:])]


def labels(data):
    body = next(body for name, _, body in sections(data)[1] if name == b"LBL1")
    result = {}
    for i in range(struct.unpack_from(">I", body)[0]):
        count, at = struct.unpack_from(">2I", body, 4 + i * 8)
        for _ in range(count):
            size = body[at]
            result[struct.unpack_from(">I", body, at + 1 + size)[0]] = body[at + 1:at + 1 + size].decode()
            at += 5 + size
    return result


def with_texts(data, new):
    """The file with other texts, as many."""
    header, parts = sections(data)
    out = b""
    for name, unused, body in parts:
        if name == b"TXT2":
            encoded, at = [encode(text) for text in new], 4 + 4 * len(new)
            assert len(new) == struct.unpack_from(">I", body)[0]
            table = b""
            for text in encoded:
                table += struct.pack(">I", at)
                at += len(text)
            body = struct.pack(">I", len(new)) + table + b"".join(encoded)
        out += name + struct.pack(">I", len(body)) + unused + body
        out += b"\xab" * (-len(out) % 16)
    return header[:18] + struct.pack(">I", HEADER + len(out)) + header[22:] + out


if __name__ == "__main__":
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    with open(sys.argv[1], "rb") as file:
        read = file.read()
    names = labels(read)
    for number, text in enumerate(texts(read)):
        print("%d\t%s\t%s" % (number, names.get(number, "?"), text))
