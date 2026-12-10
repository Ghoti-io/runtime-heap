#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-3.0-only
# Copyright (C) 2026 Corey Pennycuff
"""Writes the seed corpus of the heap image fuzz harness.

The layout is written out here from the format's description in
src/heap/image.c and include/ghoti.io/runtime-heap/image.h, independently of
the C code. A seed whose first byte is odd is a body: the header and the
sections, with every offset counted from the start of the header; the harness
puts this build's prefix in front and adds its length to those offsets. An
even seed is a whole image, whose producer and build identity are made up, so
it is refused as unsupported once its prefix is read.

The types named are the harness's own (tests/fuzz/fuzz_image.c), laid out for
a 64-bit host. Each seed is written to reach one stage; GRHEAP_FUZZ_TRACE=1 on
the replay prints how far each got.

    python3 tests/fuzz/make_image_seeds.py tests/fuzz/corpus/image
"""

import os
import struct
import sys

UINT, BYTES, PAD = 1, 2, 3
RAW, WORD, WORD_CODEC = 0, 1, 2
EXTERNAL = 4  # added to a slot kind: the target is an external
# The heap's default value codec (grheap_value_codec_default): tag mask, tag
# value, mask, shift, base. A type records the codec its encoded words were
# taken under, and a destination heap must use the same.
DEFAULT_CODEC = struct.pack("<5Q", 0, 0, 0xFFFFFFFFFFFFFFFF, 0, 0)

NODE_LAYOUT = ((24, ((0, 8, UINT), (8, 8, UINT), (16, 8, UINT))), (0, ()))
STR_LAYOUT = ((8, ((0, 4, UINT), (4, 2, UINT), (6, 2, PAD))), (2, ((0, 2, UINT),)))
COUNTED_LAYOUT = ((24, ((0, 4, UINT), (4, 4, PAD), (8, 16, BYTES))), (0, ()))


def layout_bytes(layout):
    (head, head_fields), (element, element_fields) = layout
    out = struct.pack("<QQII", head, element, len(head_fields), len(element_fields))
    for offset, width, kind in head_fields + element_fields:
        out += struct.pack("<IHH", offset, width, kind)
    return out


def body(types, objects, roots, codecs=(), flags=0, pointer_bytes=8, next_id=None,
         externals=()):
    """types: (name, layout or None); objects: dict(type, payload, slots, id,
    extra); slots: (offset, target, kind, codec); roots: (word, target+1);
    externals: names (a subgraph's, flag bit 1)."""
    header = 20 * 8
    strings = b""
    names = []
    for name, _ in types:
        names.append((len(strings), len(name)))
        strings += name.encode() + b"\0"
    external_names = []
    for name in externals:
        external_names.append((len(strings), len(name)))
        strings += name.encode()
    layouts = b""
    placed = []
    for _, layout in types:
        if layout is None:
            placed.append(None)
        else:
            blob = layout_bytes(layout)
            placed.append((len(layouts), len(blob)))
            layouts += blob
    data = b""
    extra = b""
    slot_table = []
    object_records = []
    for o in objects:
        payload = o["payload"]
        slots = o.get("slots", ())
        object_records.append((o["type"], len(slots), len(payload), len(data), o.get("id", 0),
                               len(slot_table), len(extra), len(o.get("extra", b"")),
                               o.get("hash", o.get("id", 0))))
        data += payload
        extra += o.get("extra", b"")
        slot_table.extend(slots)
    types_off = header
    objects_off = types_off + 80 * len(types)
    slots_off = objects_off + 64 * len(objects)
    codecs_off = slots_off + 16 * len(slot_table)
    externals_off = codecs_off + 40 * len(codecs)
    roots_off = externals_off + 16 * len(externals)
    strings_off = roots_off + 56 * len(roots)
    layouts_off = strings_off + len(strings)
    data_off = layouts_off + len(layouts)
    extra_off = data_off + len(data)
    total = extra_off + len(extra)
    if next_id is None:
        next_id = max([o.get("id", 0) for o in objects] + [0])
    out = struct.pack("<20Q", flags, pointer_bytes, next_id, len(objects), len(types),
                      len(roots), len(slot_table), len(codecs), types_off, objects_off,
                      slots_off, codecs_off, roots_off, strings_off, layouts_off, data_off,
                      extra_off, total, len(externals), externals_off)
    for (name_off, name_len), where in zip(names, placed):
        layout_off, layout_len, laid = (0, 0, 0) if where is None else (
            layouts_off + where[0], where[1], 1)
        out += struct.pack("<QQ", strings_off + name_off, name_len) + DEFAULT_CODEC
        out += struct.pack("<QQQ", laid, layout_off, layout_len)
    for r in object_records:
        out += struct.pack("<II7Q", *r)
    for s in slot_table:
        out += struct.pack("<4I", *s)
    for c in codecs:
        out += struct.pack("<5Q", *c)
    for name_off, name_len in external_names:
        out += struct.pack("<QQ", strings_off + name_off, name_len)
    for word, target_plus1 in roots:
        out += struct.pack("<QQ", word, target_plus1) + DEFAULT_CODEC
    out += strings + layouts + data + extra
    assert len(out) == total
    return out


def node(id_):
    return bytes(16) + struct.pack("<Q", id_)


LAID = ("laid-node", NODE_LAYOUT)
PLAIN = ("plain", None)


def seeds():
    yield "empty", body([], [], [])
    yield "laid-chain", body([LAID], [
        {"type": 0, "payload": node(1), "slots": [(0, 1, RAW, 0)], "id": 1},
        {"type": 0, "payload": node(2), "slots": [(0, 2, RAW, 0), (8, 0, RAW, 0)], "id": 2},
        {"type": 0, "payload": node(3), "id": 3},
    ], [(0, 1), (0, 3)])
    yield "plain-cycle", body([PLAIN], [
        {"type": 0, "payload": node(7), "slots": [(0, 1, RAW, 0)]},
        {"type": 0, "payload": node(8), "slots": [(8, 0, RAW, 0)]},
    ], [(0, 1)])
    yield "plain-big-endian", body([PLAIN], [{"type": 0, "payload": node(7)}], [(0, 1)], flags=1)
    yield "laid-big-endian", body([LAID], [{"type": 0, "payload": node(7)}], [(0, 1)], flags=1)
    yield "four-byte-pointers", body([LAID], [{"type": 0, "payload": node(7)}], [(0, 1)],
                                     pointer_bytes=4)
    yield "strings", body([("str", STR_LAYOUT), LAID], [
        {"type": 0, "payload": struct.pack("<IHH3H", 3, 0x0102, 0, 0x41, 0xE9, 0x4E2D)},
        {"type": 0, "payload": struct.pack("<IHH", 0, 0, 0)},
        {"type": 1, "payload": node(5), "slots": [(0, 0, RAW, 0), (8, 1, RAW, 0)], "id": 5},
    ], [(0, 3)])
    yield "counted-good", body([("counted", COUNTED_LAYOUT)], [
        {"type": 0, "payload": struct.pack("<II", 5, 0) + b"hello".ljust(16, b"\0")},
    ], [(0, 1)])
    yield "counted-planted-length", body([("counted", COUNTED_LAYOUT)], [
        {"type": 0, "payload": struct.pack("<II", 200, 0) + bytes(16)},
    ], [(0, 1)])
    yield "leaf-and-unknown-type", body([("leaf", None), ("nobody", None)], [
        {"type": 0, "payload": bytes(16), "id": 9},
        {"type": 1, "payload": bytes(4)},
    ], [(0, 1), (0, 2)])
    yield "weak-cell", body([("wcell", None), LAID], [
        {"type": 0, "payload": bytes(8), "slots": [(0, 1, RAW, 0)]},
        {"type": 1, "payload": node(4)},
    ], [(0, 1), (0, 2)])
    yield "codec-slot", body([LAID], [
        {"type": 0, "payload": node(1), "slots": [(0, 0, WORD_CODEC, 0)]},
    ], [(0, 1)], codecs=[(0, 0, 0xFFFFFFFFFFFFFFFF, 0, 0)])
    yield "extra-without-restore", body([LAID], [
        {"type": 0, "payload": node(1), "extra": b"\x01\x02\x03"},
    ], [(0, 1)])
    yield "repeated-id", body([LAID], [
        {"type": 0, "payload": node(1), "id": 4},
        {"type": 0, "payload": node(2), "id": 4},
    ], [(0, 1), (0, 2)])
    yield "root-words", body([LAID], [{"type": 0, "payload": node(1)}],
                             [(0x123456789, 0), (0, 1), (8, 0)])
    # Subgraphs (flag bit 1): a node naming the external "x" strongly and a
    # weak cell naming it weakly; one naming a name nobody resolves; an object
    # whose hash is not its ID; and an external index past the table.
    yield "subgraph-external", body([LAID, ("wcell", None)], [
        {"type": 0, "payload": node(1), "slots": [(0, 0, RAW | EXTERNAL, 0), (8, 1, RAW, 0)],
         "id": 1, "hash": 40},
        {"type": 1, "payload": bytes(8), "slots": [(0, 0, RAW | EXTERNAL, 0)]},
    ], [(0, 1), (0, 2)], flags=2, externals=["x"])
    yield "subgraph-unresolved", body([LAID], [
        {"type": 0, "payload": node(1), "slots": [(0, 0, RAW | EXTERNAL, 0)]},
    ], [(0, 1)], flags=2, externals=["nobody"])
    yield "subgraph-external-past-table", body([LAID], [
        {"type": 0, "payload": node(1), "slots": [(0, 1, RAW | EXTERNAL, 0)]},
    ], [(0, 1)], flags=2, externals=["x"])
    yield "layout-mismatch", body([("laid-node", ((24, ((0, 8, UINT), (8, 8, UINT),
                                                         (16, 4, UINT), (20, 4, UINT))), (0, ())))],
                                  [{"type": 0, "payload": node(1)}], [(0, 1)])


def whole(b):
    producer = b"another producer"
    identity = b"0" * 64
    return (b"GRHIMAG\x01" + struct.pack("<HH", 1, 1) + bytes([len(producer)]) + producer +
            bytes([len(identity)]) + identity + b)


def main():
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    out = sys.argv[1]
    os.makedirs(out, exist_ok=True)
    for name, b in seeds():
        with open(os.path.join(out, "body-" + name), "wb") as f:
            f.write(b"\x01" + b)
    # Whole images: another producer's, and this format's prefix cut short.
    _, empty = next(seeds())
    with open(os.path.join(out, "whole-another-producer"), "wb") as f:
        f.write(b"\x00" + whole(empty))
    with open(os.path.join(out, "whole-truncated-prefix"), "wb") as f:
        f.write(b"\x00" + whole(empty)[:20])


if __name__ == "__main__":
    main()
