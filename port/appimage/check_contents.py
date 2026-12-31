"""Looks for data of the game's disc in an AppDir (or a folder of builds).

    python3 check_contents.py APPDIR DISC.bin

Every 32-byte block of each bundled file that is not near-empty is looked up
in every file of the disc (sound and movie streams aside), at any 4-byte
step: a shared run of 64 bytes or more cannot be missed. The decompiled
game's own code tables and texts are in this repository and show up as
matches in the program; anything else must be explained.
"""
import collections
import os
import sys

app, disc_path = sys.argv[1], sys.argv[2]
blocks = {}
total = 0
print("Files of the AppDir:")
for d, _, names in sorted(os.walk(app)):
    for n in sorted(names):
        p = os.path.join(d, n)
        rel = os.path.relpath(p, app)
        if os.path.islink(p):
            continue
        data = open(p, "rb").read()
        total += len(data)
        if not rel.startswith("usr/python/lib"):
            print("%10d  %s" % (len(data), rel))
        for i in range(0, len(data) - 31, 4 if rel.endswith("game/vagrantstory") else 32):
            b = data[i:i + 32]
            if len(set(b)) >= 8:
                blocks.setdefault(b, (rel, i))
print("%10d  in all (usr/python/lib: the standard library, not listed)" % total)


RAW = 2352
image = open(disc_path, "rb")


def sectors(lba, count):
    """Their 2048 data bytes; sound and movie sectors (form 2) left out."""
    image.seek(lba * RAW)
    raw = image.read(count * RAW)
    return b"".join(raw[i + 24:i + 2072] for i in range(0, len(raw), RAW) if not raw[i + 18] & 0x20)


def files(lba, size, path=""):
    data = sectors(lba, (size + 2047) // 2048)
    at = 0
    while at < len(data):
        n = data[at]
        if n == 0:  # the rest of the sector is empty
            at = (at // 2048 + 1) * 2048
            continue
        name = data[at + 33:at + 33 + data[at + 32]].decode("latin-1").split(";")[0]
        where, length = (int.from_bytes(data[at + o:at + o + 4], "little") for o in (2, 10))
        if name not in ("\x00", "\x01"):
            if data[at + 25] & 2:
                yield from files(where, length, path + name + "/")
            else:
                yield path + name, where, length
        at += n


root = sectors(16, 1)[156:190]
found = collections.defaultdict(list)
count = read = 0
for name, lba, size in files(int.from_bytes(root[2:6], "little"), int.from_bytes(root[10:14], "little")):
    data = sectors(lba, (size + 2047) // 2048)[:size]
    count += 1
    read += len(data)
    at = 0
    while at <= len(data) - 32:
        hit = blocks.get(data[at:at + 32])
        if hit is None:
            at += 4
            continue
        found[(hit[0], name)].append((hit[1], at))
        at += 32
print("\nDisc: %d files, %d MB of data searched." % (count, read >> 20))
print("Shared with the disc (bundled file, disc file, bytes, first place in each):")
for (rel, name), hits in sorted(found.items()):
    print("  %-28s %-16s %7d  0x%X 0x%X" % (rel, name, 32 * len(hits), hits[0][0], hits[0][1]))
print("  none" if not found else "")
