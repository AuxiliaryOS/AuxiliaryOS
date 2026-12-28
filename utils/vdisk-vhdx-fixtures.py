#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-3.0-or-later
"""Generate VHDX fixtures: qemu-img makes none that differ from another disk.

vhdx.txt says what to do with them:
  good FILE SIZE SECTOR DEPTH SHA256
  bad ERRNO OPEN PATCHED OFFSET:HEX...   opening OPEN fails while PATCHED has these bytes
  fuzz FILE COUNT                        any bytes changed, never a crash or a leak

The files are in vhdx.pack, since they are far larger than what is in them. For each:
  u16 length of the name, name, u64 size, u32 pieces
and for each piece, with nothing but zeros between them:
  u64 offset, u32 length, u16 value for all of it, or 256 and the bytes follow
"""

import hashlib
import os
import random
import shutil
import struct
import sys
import uuid
from pathlib import Path

MIB = 1 << 20
PAGE = 4096
NOT_PRESENT, UNDEFINED, ZERO, UNMAPPED, PRESENT, PARTLY = 0, 1, 2, 3, 6, 7
META, BAT = 2 * MIB, 3 * MIB
REGION_BAT = uuid.UUID("2dc27766-f623-4200-9d64-115e9bfd4a08").bytes_le
REGION_META = uuid.UUID("8b7ca206-4790-4b9a-b8fe-575f050f886e").bytes_le
PARAMETERS = uuid.UUID("caa16737-fa36-4d43-b3b6-33f0aa44e76b").bytes_le
DISK_SIZE = uuid.UUID("2fa54224-cd1b-4876-b211-5dbed83bf4b8").bytes_le
LOGICAL = uuid.UUID("8141bf1d-a96f-4709-ba47-f233a8faab5f").bytes_le
PHYSICAL = uuid.UUID("cda348c7-445d-4471-9cc9-e9885251c556").bytes_le
DISK_ID = uuid.UUID("beca12ab-b2e6-4523-93ef-c309e000c746").bytes_le
LOCATOR = uuid.UUID("a8d35f2d-b30b-454d-abf7-d3d84834ab0c").bytes_le
LOCATOR_VHDX = uuid.UUID("b04aefb7-d19e-4a81-b789-25b8e9445913").bytes_le
ITEMS = [PARAMETERS, DISK_SIZE, LOGICAL, PHYSICAL, DISK_ID, LOCATOR]
LOG_GUID = b"\7" * 16

CRC = []
for n in range(256):
    for _ in range(8):
        n = n >> 1 ^ (0x82F63B78 if n & 1 else 0)
    CRC.append(n)


def crc32c(data):
    crc = 0xFFFFFFFF
    for byte in data:
        crc = crc >> 8 ^ CRC[(crc ^ byte) & 0xFF]
    return crc ^ 0xFFFFFFFF


def seal(data):
    data = bytearray(data)
    data[4:8] = bytes(4)
    data[4:8] = struct.pack("<I", crc32c(data))
    return data


def log_entry(sequence, changes, guid, tail, flushed):
    """changes: (offset in the file, 4 KiB for it, or how many zeros)"""
    descriptors, data = b"", b""
    for offset, what in changes:
        if isinstance(what, int):
            descriptors += struct.pack("<4s4xQQQ", b"zero", what, offset, sequence)
            continue
        descriptors += struct.pack("<4s4s8sQQ", b"desc", what[-4:], what[:8], offset, sequence)
        data += struct.pack("<4sI", b"data", sequence >> 32) + what[8:-4] + struct.pack("<I", sequence & 0xFFFFFFFF)
    size = (64 + len(descriptors) + PAGE - 1) // PAGE * PAGE
    raw = struct.pack("<4sIIIQI4x16sQQ", b"loge", 0, size + len(data), tail, sequence, len(changes), guid,
                      flushed, flushed)
    return bytes(seal((raw + descriptors).ljust(size, b"\0") + data))


def reseal(entry, *patches):
    """The entry with other bytes at some places, and a checksum that is right for them."""
    entry = bytearray(entry)
    for at, data in patches:
        entry[at:at + len(data)] = data
    return bytes(seal(entry))


def noise(size, seed):
    """A few pages at the ends and between have no pattern, each other one has a value of its own."""
    rng = random.Random(seed)
    data = bytearray()
    for page in range((size + PAGE - 1) // PAGE):
        if page in (0, 1, 25, 127, 128, 254, 255):
            data += rng.randbytes(PAGE)
        else:
            data += bytes([1 + (seed * 37 + page * 3) % 255]) * PAGE
    return bytes(data[:size])


def pack(name, data):
    pieces = []
    for at in range(0, len(data), PAGE):
        page = bytes(data[at:at + PAGE])
        value = page[0] if page == page[:1] * len(page) else 256
        if value == 0:
            continue
        last = pieces[-1] if pieces else None
        if last and last[2] == value and last[0] + last[1] == at:
            last[1] += len(page)
            last[3].append(page)
        else:
            pieces.append([at, len(page), value, [page]])
    name = name.encode()
    out = struct.pack("<H", len(name)) + name + struct.pack("<QI", len(data), len(pieces))
    for at, length, value, pages in pieces:
        out += struct.pack("<QIH", at, length, value) + (b"".join(pages) if value == 256 else b"")
    return out


class Vhdx:
    """Blocks: number to (state, data, sectors that are here when only a part is)."""

    def __init__(self, size, blocks, block=MIB, sector=512, parent=None, name=None):
        self.size, self.block, self.sector, self.parent = size, block, sector, parent
        self.guid = uuid.UUID(int=random.Random(repr((size, sorted(blocks), name))).getrandbits(128))
        d = self.data = bytearray(4 * MIB)
        d[:8] = b"vhdxfile"
        for i, at in enumerate((0x10000, 0x20000)):
            d[at:at + 4096] = self.header(i, 7 + i)
        table = bytearray(65536)
        struct.pack_into("<4sII", table, 0, b"regi", 0, 2)
        struct.pack_into("<16sQII", table, 16, REGION_BAT, BAT, MIB, 1)
        struct.pack_into("<16sQII", table, 48, REGION_META, META, MIB, 1)
        d[0x30000:0x40000] = d[0x40000:0x50000] = seal(table)
        items = [struct.pack("<II", block, 2 if parent else 0), struct.pack("<Q", size),
                 struct.pack("<I", sector), struct.pack("<I", 4096), self.guid.bytes_le]
        if parent:
            items.append(self.locator(name))
        struct.pack_into("<8sHH", d, META, b"metadata", 0, len(items))
        at = 65536
        self.item = []
        for i, value in enumerate(items):
            flags = 6 if 0 < i < 5 else 4
            struct.pack_into("<16sIII", d, META + 32 + i * 32, ITEMS[i], at, len(value), flags)
            d[META + at:META + at + len(value)] = value
            self.item.append(META + at)
            at += (len(value) + 7) // 8 * 8
        self.per_chunk = (1 << 23) * sector // block
        self.place = {}
        maps = {}
        for n, (state, data, here) in sorted(blocks.items()):
            where = 0
            if state in (PRESENT, PARTLY):
                where = self.place[n] = len(d)
                d += data.ljust(block, b"\0")
            if state == PARTLY:
                bits = maps.setdefault(n // self.per_chunk, bytearray(MIB))
                first = n % self.per_chunk * (block // sector)
                for s in here:
                    bits[(first + s) // 8] |= 1 << (first + s) % 8
            struct.pack_into("<Q", d, self.entry(n), where | state)
        for chunk, bits in maps.items():
            struct.pack_into("<Q", d, self.bitmap_entry(chunk), len(d) | PRESENT)
            d += bits
        content = bytearray(parent.content if parent else bytes(size))
        for n, (state, data, here) in blocks.items():
            at, end = n * block, min((n + 1) * block, size)
            data = data.ljust(block, b"\0")
            if state == PARTLY:
                for s in here:
                    if at + s * sector < end:
                        content[at + s * sector:at + (s + 1) * sector] = data[s * sector:(s + 1) * sector]
            elif state != NOT_PRESENT:
                content[at:end] = data[:end - at] if state == PRESENT else bytes(end - at)
        self.content = bytes(content)

    def header(self, i, sequence, guid=None, log=bytes(16), version=1, log_version=0, log_length=MIB):
        raw = bytearray(4096)
        guid = (guid or self.guid).bytes_le
        struct.pack_into("<4sIQ16s16s16sHHIQ", raw, 0, b"head", 0, sequence, guid, guid, log,
                         log_version, version, log_length, MIB)
        return seal(raw)

    def headers(self, **change):
        return [(0x10000 << i, self.header(i, 7 + i, **change)) for i in range(2)]

    def page(self, at):
        return bytes(self.data[at:at + PAGE])

    def write_log(self, at, *entries):
        """Entries behind each other in the log, which goes round. Where the next one goes."""
        for byte_at in range(0, sum(map(len, entries)), PAGE):
            where = MIB + (at + byte_at) % MIB
            self.data[where:where + PAGE] = b"".join(entries)[byte_at:byte_at + PAGE]
        return (at + sum(map(len, entries))) % MIB

    def entry(self, n):
        return BAT + (n + n // self.per_chunk) * 8

    def bitmap_entry(self, chunk):
        return BAT + (chunk * (self.per_chunk + 1) + self.per_chunk) * 8

    def locator(self, name=None, link=None, second=None, keys=None, kind=LOCATOR_VHDX):
        pairs = [("parent_linkage", link or "{%s}" % self.parent.guid),
                 ("absolute_win32_path", "\\\\?\\C:\\disks\\base.vhdx"),
                 ("relative_path", name if name is not None else self.name),
                 ("parent_linkage2", second or "{%s}" % uuid.UUID(int=0))]
        if name is not None and not hasattr(self, "name"):
            self.name = name
        if keys:
            pairs = [(keys.get(k, k), v) for k, v in pairs]
        table, text = b"", b""
        for key, value in pairs:
            key = key.encode("utf-16-le")
            value = value if isinstance(value, bytes) else value.encode("utf-16-le")
            at = 20 + 12 * len(pairs) + len(text)
            table += struct.pack("<IIHH", at, at + len(key), len(key), len(value))
            text += key + value
        return kind + struct.pack("<HH", 0, len(pairs)) + table + text

    def relocate(self, **change):
        raw = self.locator(**change)
        return [(self.item[5], raw), (META + 32 + 5 * 32 + 20, struct.pack("<I", len(raw)))]


def cut_off(d, start, sequence, bitmap=0):
    """The power went: the tables in their places are half written, and right with the log alone, which begins at start.

    bitmap: where one of two pages is, the second of them all zeros."""
    end, junk = len(d.data), noise(PAGE, 99)
    items = META + 65536
    tables = [items, BAT] + ([bitmap] if bitmap else [])
    right = [(at, d.page(at)) for at in tables]
    # What the last time round and another log left, and an entry that is not whole.
    for at, number, guid in (40, 3, LOG_GUID), (60, sequence + 9, b"\x09" * 16):
        at = (start + at * PAGE) % MIB
        d.write_log(at, log_entry(number, [(BAT, junk)], guid, at, end))
    first = [(items, junk), (BAT, PAGE)] + ([(bitmap, MIB)] if bitmap else [])
    at = d.write_log(start,
                     log_entry(sequence, first, LOG_GUID, start, end),
                     log_entry(sequence + 1, [(BAT, junk), right[0]], LOG_GUID, start, end),
                     log_entry(sequence + 2, right[1:], LOG_GUID, start, end))
    torn = bytearray(log_entry(sequence + 3, [(BAT, junk)], LOG_GUID, start, end))
    torn[PAGE + 100] ^= 1
    d.write_log(at, bytes(torn))
    for at in tables + ([bitmap + PAGE] if bitmap else []):
        d.data[at:at + PAGE] = junk
    for at, raw in d.headers(log=LOG_GUID):
        d.data[at:at + PAGE] = raw


def sparse(at, data):
    """Patches for what of data is not zero."""
    out, pages = [], [data[i:i + PAGE] for i in range(0, len(data), PAGE)]
    for i, page in enumerate(pages):
        head, tail = page[:512].rstrip(b"\0"), page[-4:]
        assert not any(page[512:-4])
        out += [(at + i * PAGE, head)] if head else []
        out += [(at + (i + 1) * PAGE - 4, tail)] if any(tail) else []
    return out


def region(d, i, **change):
    """Region i of the first table with something else in it."""
    table = bytearray(d.data[0x30000:0x40000])
    at = 16 + i * 32
    guid, offset, length, required = struct.unpack_from("<16sQII", table, at)
    struct.pack_into("<16sQII", table, at, change.get("guid", guid), change.get("offset", offset),
                     change.get("length", length), required)
    return [(0x30000, bytes(seal(table)[:16 + 64]))]


def main():
    if len(sys.argv) != 2:
        raise SystemExit("usage: vdisk-vhdx-fixtures.py <output-dir>")
    out = Path(sys.argv[1]).resolve()
    if out.exists():
        shutil.rmtree(out)
    out.mkdir(parents=True)
    lines, packed = [], []

    def good(name, disk, depth=0):
        packed.append(pack(name, disk.data))
        lines.append(f"good {name} {disk.size} {disk.sector} {depth} {hashlib.sha256(disk.content).hexdigest()}")

    def bad(errno, opened, patched, *patches):
        lines.append(" ".join([f"bad {errno} {opened} {patched}"] +
                              [f"{at}:{bytes(data).hex()}" for at, data in patches]))

    # Every state, blocks out of order, and an end within a block.
    single = Vhdx(5 * MIB + 1536, {
        0: (PRESENT, noise(MIB, 1), None), 1: (ZERO, b"", None), 3: (UNMAPPED, b"", None),
        4: (UNDEFINED, b"", None), 5: (PRESENT, noise(1536, 2), None)}, name="single")
    good("single.vhdx", single)
    # Parts of blocks that go over a page of the bitmap (32768 sectors), which is where block 16 starts.
    base = Vhdx(18 * MIB, {n: (PRESENT, noise(MIB, 10 + n), None) for n in (0, 2, 15, 16)}, name="base")
    good("base.avhdx", base)
    middle = Vhdx(18 * MIB, {
        0: (PARTLY, noise(MIB, 30), [0, 1, 7, 8, 9, *range(64, 200), 2047]),
        2: (ZERO, b"", None), 3: (PRESENT, noise(MIB, 31), None),
        15: (PARTLY, noise(MIB, 32), list(range(1500, 2048))),
        16: (PARTLY, noise(MIB, 33), list(range(0, 700)))}, parent=base, name=".\\base.avhdx")
    good("\u5feb\u7167.avhdx", middle, 1)
    top = Vhdx(18 * MIB, {
        0: (PARTLY, noise(MIB, 40), [1, 100, *range(150, 160)]), 1: (PRESENT, noise(MIB, 41), None),
        17: (PARTLY, noise(MIB, 42), [2046])}, parent=middle, name=".\\\u5feb\u7167.avhdx")
    good("top.vhdx", top, 2)
    below4k = Vhdx(2 * MIB, {0: (PRESENT, noise(MIB, 50), None)}, sector=4096, name="4k")
    good("below4k.avhdx", below4k)
    top4k = Vhdx(2 * MIB, {0: (PARTLY, noise(MIB, 51), [0, 5, *range(8, 40), 255]),
                           1: (PARTLY, noise(MIB, 52), [3])}, sector=4096, parent=below4k, name="below4k.avhdx")
    good("top4k.vhdx", top4k, 1)
    # Not closed. The log goes round its end, and its numbers go over 32 bits.
    logged = Vhdx(5 * MIB, {0: (PRESENT, noise(MIB, 60), None), 1: (PRESENT, noise(MIB, 61), None),
                            3: (ZERO, b"", None), 4: (PRESENT, noise(MIB, 62), None)}, name="logged")
    cut_off(logged, MIB - 2 * PAGE, (1 << 32) - 1)
    good("logged.vhdx", logged)
    child = Vhdx(18 * MIB, {0: (PARTLY, noise(MIB, 63), [0, 9, *range(500, 900)]), 5: (PRESENT, noise(MIB, 64), None),
                            16: (PARTLY, noise(MIB, 65), [])}, parent=base, name=".\\base.avhdx")
    cut_off(child, 0, 1, bitmap=len(child.data) - MIB)
    good("loggedchild.vhdx", child, 1)
    # A log that nothing was written to yet, and one of which the first entry was cut off.
    for name, torn in ("newlog.vhdx", False), ("tornlog.vhdx", True):
        disk = Vhdx(2 * MIB, {1: (PRESENT, noise(MIB, 66), None)}, name=name)
        for at, raw in disk.headers(log=LOG_GUID):
            disk.data[at:at + PAGE] = raw
        if torn:
            raw = bytearray(log_entry(1, [(BAT, noise(PAGE, 99))], LOG_GUID, 0, len(disk.data)))
            raw[PAGE + 100] ^= 1
            disk.write_log(0, bytes(raw))
        good(name, disk)
    os.symlink("below4k.avhdx", out / "link.avhdx")
    (out / "folder.avhdx").mkdir()

    u32, u64 = lambda v: struct.pack("<I", v), lambda v: struct.pack("<Q", v)
    s, one = single, "single.vhdx"
    for errno, patches in [
        ("EINVAL", [(0, b"vhdxfilf")]),
        ("EUCLEAN", [(0x10004, b"\1\2\3\4"), (0x20004, b"\1\2\3\4")]),
        ("EUCLEAN", s.headers(version=2)),
        ("ENOTSUP", s.headers(log=LOG_GUID, log_version=1)),
        ("EUCLEAN", s.headers(log=LOG_GUID, log_length=0)),
        ("EUCLEAN", [(0x30010, b"\0"), (0x40010, b"\0")]),
        ("ENOTSUP", region(s, 0, guid=b"\5" * 16)),
        ("EUCLEAN", region(s, 0, guid=REGION_META)),
        ("EUCLEAN", region(s, 0, offset=META)),
        ("EUCLEAN", region(s, 0, offset=MIB)),                # the log
        ("EUCLEAN", region(s, 0, offset=0)),
        ("EUCLEAN", region(s, 0, offset=len(s.data))),
        ("EUCLEAN", region(s, 0, offset=(1 << 64) - MIB)),
        ("EUCLEAN", region(s, 0, offset=BAT + 4096)),
        ("EUCLEAN", region(s, 1, length=0)),
        ("EUCLEAN", region(s, 1, length=0xFFF00000)),
        ("EUCLEAN", [(META, b"metadatb")]),
        ("EUCLEAN", [(META + 10, struct.pack("<H", 0))]),
        ("EUCLEAN", [(META + 10, struct.pack("<H", 2048))]),
        ("EUCLEAN", [(META + 10, struct.pack("<H", 2))]),     # no sector size
        ("ENOTSUP", [(META + 32 + 4 * 32, b"\5")]),           # one that has to be known
        ("EUCLEAN", [(META + 32 + 3 * 32, LOGICAL)]),
        ("EUCLEAN", [(META + 32 + 16, u32(65535))]),
        ("EUCLEAN", [(META + 32 + 16, u32(MIB - 4))]),
        ("EUCLEAN", [(META + 32 + 16, u32(0xFFFFFFF8))]),
        ("EUCLEAN", [(META + 32 + 20, u32(9))]),              # into the next one
        ("EUCLEAN", [(META + 32 + 20, u32(4))]),
        ("EUCLEAN", [(s.item[0], u32(3 * MIB))]),
        ("EUCLEAN", [(s.item[0], u32(MIB // 2))]),
        ("EUCLEAN", [(s.item[0], u32(512 * MIB))]),
        ("EUCLEAN", [(s.item[0] + 4, u32(2))]),               # a parent, but not where
        ("EUCLEAN", [(s.item[1], u64(0))]),
        ("EUCLEAN", [(s.item[1], u64(5 * MIB + 100))]),
        ("EFBIG", [(s.item[1], u64((64 << 40) + 512))]),
        ("EFBIG", [(s.item[1], u64(1 << 40))]),
        ("EUCLEAN", [(s.item[1], u64(512 << 30))]),           # more entries than the region has
        ("EUCLEAN", [(s.item[2], u32(1024))]),
        ("EUCLEAN", [(s.item[3], u32(2048))]),
        ("EUCLEAN", [(s.entry(0), u64(PRESENT))]),
        ("EUCLEAN", [(s.entry(0), u64(len(s.data) | PRESENT))]),
        ("EUCLEAN", [(s.entry(0), u64((1 << 64) - MIB | PRESENT))]),
        ("EUCLEAN", [(s.entry(0), u64(s.place[5] | PRESENT))]),
        ("EUCLEAN", [(s.entry(0), u64(META | PRESENT))]),
        ("EUCLEAN", [(s.entry(0), u64(s.place[0] | 8 | PRESENT))]),
        ("EUCLEAN", [(s.entry(2), u64(4))]),
        ("EUCLEAN", [(s.entry(2), u64(5))]),
        ("EUCLEAN", [(s.entry(0), u64(s.place[0] | PARTLY))]),
    ]:
        bad(errno, one, one, *patches)
    # A log of one entry or two, all with a checksum that is right but for the first. The last ones change what no log may.
    end = len(s.data)
    zeros = log_entry(5, [(BAT, PAGE)], LOG_GUID, 0, end)
    data = log_entry(5, [(BAT, bytes(PAGE))], LOG_GUID, 0, end)
    for log in [
        b"".join(zeros[:4] + b"\1\2\3\4" + zeros[8:] for _ in range(2)),
        log_entry(5, [(BAT, PAGE)], LOG_GUID, 8 * PAGE, end),
        log_entry(5, [(BAT, PAGE)], LOG_GUID, 0, end + MIB),
        reseal(zeros, (8, u32(0))),
        reseal(zeros, (8, u32(100))),
        reseal(zeros, (8, u32(2 * MIB))),
        reseal(zeros, (12, u32(MIB))),
        reseal(zeros, (12, u32(1))),
        reseal(zeros, (16, u64(0))),
        reseal(zeros, (24, u32(0xFFFFFFFF))),
        reseal(zeros, (24, u32(2))),                          # the second one is empty
        reseal(zeros, (64, b"zerp")),
        reseal(zeros, (64, b"desc")),                         # without data
        reseal(zeros, (64 + 8, u64(0))),
        reseal(zeros, (64 + 8, u64(100))),
        reseal(zeros, (64 + 8, u64((1 << 64) - PAGE))),
        reseal(zeros, (64 + 16, u64(BAT + 512))),
        reseal(zeros, (64 + 16, u64(end))),
        reseal(zeros, (64 + 16, u64((1 << 64) - PAGE))),
        reseal(zeros, (64 + 24, u64(4))),
        reseal(data, (PAGE, b"date")),
        reseal(data, (PAGE + 4, u32(1))),
        reseal(data, (2 * PAGE - 4, u32(6))),
        log_entry(5, [(0x10000, PAGE)], LOG_GUID, 0, end),
        log_entry(5, [(0x30000, PAGE)], LOG_GUID, 0, end),
        log_entry(5, [(MIB + 512 * 1024, PAGE)], LOG_GUID, 0, end),
        log_entry(5, [(META, 2 * MIB)], LOG_GUID, 0, end),
        log_entry(5, [(s.place[0], PAGE)], LOG_GUID, 0, end),
        log_entry(5, [(s.place[5] + MIB - PAGE, PAGE)], LOG_GUID, 0, end),
    ]:
        bad("EUCLEAN", one, one, *s.headers(log=LOG_GUID), *sparse(MIB, log))
    t, child = top4k, "top4k.vhdx"
    for errno, patches in [
        ("ESTALE", t.relocate(link="{%s}" % uuid.UUID(int=5))),
        ("EUCLEAN", t.relocate(link=str(uuid.UUID(int=5)) + "{}")),
        ("EUCLEAN", t.relocate(link="{%s}" % ("g" * 36))),
        ("ENOTSUP", t.relocate(second="{%s}" % uuid.UUID(int=5))),
        ("ENOTSUP", t.relocate(kind=b"\5" * 16)),
        ("EUCLEAN", t.relocate(keys={"relative_path": "relative_pat"})),
        ("EUCLEAN", t.relocate(keys={"parent_linkage": "parent_linkag"})),
        ("EUCLEAN", t.relocate(keys={"absolute_win32_path": "relative_path"})),
        ("EUCLEAN", t.relocate(name=b"\0\xd8a\0")),
        ("EUCLEAN", t.relocate(name=b"a\0\0\xdc")),
        ("EUCLEAN", t.relocate(name=b"a\0\0\xd8")),
        ("EUCLEAN", t.relocate(name=b"a\0\0\0b\0")),
        ("EUCLEAN", t.relocate(name=b"abc")),
        ("EUCLEAN", t.relocate(name=".\\")),
        ("EUCLEAN", t.relocate(name="x" * 1100)),
        ("EINVAL", t.relocate(name="x" * 256)),
        ("EINVAL", t.relocate(name="..\\vhdx\\below4k.avhdx")),
        ("EINVAL", t.relocate(name="../vhdx/below4k.avhdx")),
        ("EINVAL", t.relocate(name="/vdisk-fixtures/vhdx/below4k.avhdx")),
        ("EINVAL", t.relocate(name=".\\folder.avhdx\\..\\below4k.avhdx")),
        ("EINVAL", t.relocate(name="..")),
        ("EINVAL", t.relocate(name="folder.avhdx")),
        ("EINVAL", t.relocate(name="link.avhdx")),
        ("ENOENT", t.relocate(name="missing.avhdx")),
        ("EUCLEAN", t.relocate(name=child)),                  # itself
        ("EINVAL", t.relocate(name="base.avhdx")),            # it is larger
        ("EINVAL", t.relocate(name="vhdx.txt")),
        ("EUCLEAN", [(t.item[5] + 18, struct.pack("<H", 0xFFFF))]),
        ("EUCLEAN", [(t.item[5] + 20, u32(0xFFFFFFFE))]),
        ("EUCLEAN", [(t.item[5] + 24, u32(0xFFFFFFFE))]),
        ("EFBIG", [(META + 32 + 5 * 32 + 20, u32(65537))]),
        ("EUCLEAN", [(META + 32 + 5 * 32 + 20, u32(19))]),
        ("EUCLEAN", [(t.item[0] + 4, u32(0))]),
        ("EUCLEAN", [(t.bitmap_entry(0), u64(0))]),
        ("EUCLEAN", [(t.bitmap_entry(0), u64(t.place[0] | PRESENT))]),
        ("EUCLEAN", [(t.bitmap_entry(0), u64(t.place[0] | PARTLY))]),
    ]:
        bad(errno, child, child, *patches)
    # What happens to the parent alone.
    b = below4k
    bad("ESTALE", child, "below4k.avhdx", *b.headers(guid=uuid.UUID(int=9)))
    bad("ENOTSUP", child, "below4k.avhdx", *b.headers(log=LOG_GUID, log_version=1))
    bad("EUCLEAN", child, "below4k.avhdx", (b.item[1], u64(2 * MIB - 4096)))
    bad("EUCLEAN", child, "below4k.avhdx", (b.item[2], u32(512)))
    lines.append("fuzz single.vhdx 100")
    lines.append("fuzz top4k.vhdx 200")
    lines.append("fuzz loggedchild.vhdx 200")
    (out / "vhdx.pack").write_bytes(b"".join(packed))
    (out / "vhdx.txt").write_text("\n".join(lines) + "\n", encoding="utf-8")


if __name__ == "__main__":
    main()
