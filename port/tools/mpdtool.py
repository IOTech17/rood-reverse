#!/usr/bin/env python3
"""Room files (MAP/MAPnnn.MPD) to editable files and back.

    mpdtool.py export ZONE/ROOM DIR    split room ZONE/ROOM of your disc into DIR
                                       (geometry as glTF with its textures)
    mpdtool.py export ROOM.MPD DIR [--znd ZONE.ZND]
                                       same from a file (textures from --znd)
    mpdtool.py build DIR ROOM.MPD      rebuild the room file from DIR
    mpdtool.py verify FILES...         export + build each file in a temporary
                                       folder: the result must be identical

Use it on room files of your own disc (vagrantstory --disc-extract
MAP/MAP003.MPD OUT, or data/MAP/); a rebuilt file goes in a mod folder
(vagrantstory --mod DIR, DIR/MAP/MAP003.MPD).

A room file is a 48-byte header (offset and length of its six parts) and the
parts: the room section (24 sections, see src/BATTLE/BATTLE.PRG/mpd.h
MpdRoomSection), the trigger section, the entry script, the triggered
scripts, the spawn list (enemies and objects) and the loot section.

DIR holds:
  room.json      the layout: the parts in file order, the bytes between them
  geometry.gltf  the room's 3D model (+ geometry.bin, textures/*.png): open it in
                 Blender, see mpdgeom.py for what it holds
  spawns.json    the spawn list (MpdEnemy / MpdObjectSpawn), named fields
  doors.json     the room's doors (vs_Warp)
  chests.json    the room's chests (MpdRoomSection13)
  *.bin          every other part and section, unchanged
Decoded entries keep their undecoded bytes ("rest", hex), so an unchanged
export rebuilds the same bytes. Change a value (a door's destination, a
spawn's tile) and build: the sizes stay the same. Adding or removing entries
of a list changes its part's length, which build writes into the headers.
"""
import functools
import json
import os
import struct
import sys
import tempfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import mpdgeom  # noqa: E402

ZONE_VRAM = None  # the zone's textures, for export (set by main)

PARTS = ["room", "trigger", "entryScript", "triggeredScripts", "spawns", "loot"]
SECTIONS = ["geometry", "collisionMap", "tileMap", "doors", "lighting", "section6", "section7", "section8",
            "section9", "sectionA", "sectionB", "textureEffects", "sectionD", "sectionE", "sectionF", "section10",
            "section11", "cloudstones", "chests", "akao", "section15", "section16", "section17", "section18"]
DECODED = {"doors", "chests"}  # room sections written as JSON (spawns is a part)


# --- the parts' entries -----------------------------------------------------

def bits(v, at, n):
    return (v >> at) & ((1 << n) - 1)


def decode_spawn(b):
    """MpdEnemy (src/BATTLE/BATTLE.PRG/zone.h) or MpdObjectSpawn (146C.c)."""
    if b[0] == 0:
        f = struct.unpack_from("<BBBBBBBBHHBBBB", b, 0)
        names = ["type", "index", "hidden", "unk3", "id", "slot", "flagTest", "statTest", "flagValue",
                 "statValue", "x", "direction", "z", "height"]
        e = dict(zip(names, f))
        e["kind"] = "enemy"
        e["rest"] = b[16:].hex()
    else:
        f = struct.unpack_from("<BBBBHBBBBBBBBH", b, 0)
        names = ["type", "unk1", "unk2", "unk3", "flag", "flagMin", "flagMax", "slot", "unk9", "x", "z", "y",
                 "direction", "model"]
        e = dict(zip(names, f))
        e["kind"] = "object"
        e["rest"] = b[16:].hex()
    return e


def encode_spawn(e):
    if e["kind"] == "enemy":
        head = struct.pack("<BBBBBBBBHHBBBB", e["type"], e["index"], e["hidden"], e["unk3"], e["id"], e["slot"],
                           e["flagTest"], e["statTest"], e["flagValue"], e["statValue"], e["x"], e["direction"],
                           e["z"], e["height"])
    else:
        head = struct.pack("<BBBBHBBBBBBBBH", e["type"], e["unk1"], e["unk2"], e["unk3"], e["flag"], e["flagMin"],
                           e["flagMax"], e["slot"], e["unk9"], e["x"], e["z"], e["y"], e["direction"], e["model"])
    out = head + bytes.fromhex(e["rest"])
    assert len(out) == 40, "a spawn entry is 40 bytes"
    return out


def decode_door(b):
    """vs_Warp (src/SLUS_010.40/zoneState.h): 12 bytes, bitfields low bit first."""
    zone, room, tile, w1, w2, door = struct.unpack_from("<BBHHHB", b, 0)
    return {
        "toZone": zone, "toRoom": room,
        "triggerX": bits(tile, 0, 5), "triggerZ": bits(tile, 5, 5), "triggerSurface": bits(tile, 10, 3),
        "arrivalSurface": bits(tile, 13, 3),
        "unlockValue": bits(w1, 0, 8), "arrivalX": bits(w1, 8, 5), "facing": bits(w1, 13, 2),
        "walkForward": bits(w1, 15, 1),
        "unlockFlag": bits(w2, 0, 10), "arrivalZ": bits(w2, 10, 5), "faceCamera": bits(w2, 15, 1),
        "doorId": door, "rest": b[9:].hex(),
    }


def encode_door(d):
    tile = d["triggerX"] | d["triggerZ"] << 5 | d["triggerSurface"] << 10 | d["arrivalSurface"] << 13
    w1 = d["unlockValue"] | d["arrivalX"] << 8 | d["facing"] << 13 | d["walkForward"] << 15
    w2 = d["unlockFlag"] | d["arrivalZ"] << 10 | d["faceCamera"] << 15
    out = struct.pack("<BBHHHB", d["toZone"], d["toRoom"], tile, w1, w2, d["doorId"]) + bytes.fromhex(d["rest"])
    assert len(out) == 12, "a door is 12 bytes"
    return out


def decode_chest(b):
    """MpdRoomSection13 (mpd.h): the tile (unk0, unk2), 8 more shorts, the loot."""
    f = struct.unpack_from("<10h", b, 0)
    return {"tileX": f[0], "tileZ": f[1], "shorts": list(f[2:]), "loot": b[20:].hex()}


def encode_chest(c):
    return struct.pack("<10h", c["tileX"], c["tileZ"], *c["shorts"]) + bytes.fromhex(c["loot"])


ENTRY = {"spawns": (40, decode_spawn, encode_spawn), "doors": (12, decode_door, encode_door)}


def decode_list(name, data, size=None):
    n, dec, enc = ENTRY[name] if name in ENTRY else (size, decode_chest, encode_chest)
    entries = [dec(data[i:i + n]) for i in range(0, len(data) - len(data) % n, n)]
    tail = data[len(data) - len(data) % n:]
    return {"entries": entries, "tail": tail.hex()}


def encode_list(name, j):
    enc = ENTRY[name][2] if name in ENTRY else encode_chest
    return b"".join(enc(e) for e in j["entries"]) + bytes.fromhex(j["tail"])


def chest_size():
    # sizeof(MpdRoomSection13): 20 bytes of shorts + vs_Loot (loot.h). The
    # loot's size is not needed here: a chest's bytes are its section's
    # length divided by the header's chest count... which the file does not
    # hold, so chests are split by the size the game uses (see room.cpp).
    return CHEST_BYTES


CHEST_BYTES = None  # set from the first file that has chests (see export)


# --- the file ----------------------------------------------------------------

def parse(data):
    """The parts in file order: [(name, offset, length, lenField)], and the
    raw header. The room/trigger/script lengths are u_short in MpdHeader;
    the upper halfwords are kept with the header. The game never reads the
    room part's: 13 rooms (and a mod's) are over 64 KB, with the low 16 bits
    there; the 24 section lengths inside tell the rest."""
    v = struct.unpack_from("<12i", data, 0)
    parts = []
    for i, name in enumerate(PARTS):
        off, ln = v[i * 2], v[i * 2 + 1]
        if i < 4:
            ln &= 0xFFFF
        if i == 0 and off + 0x60 <= len(data):
            least = 0x60 + sum(struct.unpack_from("<24I", data, off))
            more = (least - ln + 0xFFFF) & ~0xFFFF if ln < least else 0
            if off + ln + more <= min([o for o, n in zip(v[2::2], v[3::2]) if o > off and n] + [len(data)]):
                ln += more
        parts.append((name, off, ln))
    return parts


def export(src, out):
    data = open(src, "rb").read()
    os.makedirs(out, exist_ok=True)
    parts = parse(data)
    layout = {"file": os.path.basename(src), "size": len(data), "header": data[:48].hex(), "parts": []}
    order = sorted([p for p in parts if p[2] > 0], key=lambda p: p[1])
    pos = 48
    for name, off, ln in order:
        gap = data[pos:off] if off >= pos else b""
        layout["parts"].append({"name": name, "gap": gap.hex()})
        body = data[off:off + ln]
        if name == "spawns":
            json.dump(decode_list("spawns", body), open(os.path.join(out, "spawns.json"), "w"), indent=1)
        elif name == "room" and room_splits(body):
            export_room(body, out, layout)
        else:
            open(os.path.join(out, name + ".bin"), "wb").write(body)
        pos = off + ln
    layout["end"] = data[pos:].hex()
    json.dump(layout, open(os.path.join(out, "room.json"), "w"), indent=1)


def room_splits(body):
    """A room section with its 24 lengths (a few files hold less: kept whole)."""
    return len(body) >= 0x60 and sum(struct.unpack_from("<24I", body, 0)) <= len(body) - 0x60


def export_room(body, out, layout):
    lens = struct.unpack_from("<24I", body, 0)
    pos = 0x60
    room = {"sections": []}
    for name, ln in zip(SECTIONS, lens):
        s = body[pos:pos + ln]
        if name == "doors" and ln % 12 == 0:
            json.dump(decode_list("doors", s), open(os.path.join(out, "doors.json"), "w"), indent=1)
            room["sections"].append({"name": name, "as": "json"})
        elif name == "chests" and ln and CHEST_BYTES and ln % CHEST_BYTES == 0:
            json.dump(decode_list("chests", s, CHEST_BYTES), open(os.path.join(out, "chests.json"), "w"), indent=1)
            room["sections"].append({"name": name, "as": "json"})
        elif name == "geometry" and ln and geometry_exact(s):
            mpdgeom.to_gltf(mpdgeom.parse(s), out, "geometry", ZONE_VRAM)
            room["sections"].append({"name": name, "as": "gltf"})
        else:
            if ln:
                open(os.path.join(out, "room." + name + ".bin"), "wb").write(s)
            room["sections"].append({"name": name, "as": "bin" if ln else "empty"})
        pos += ln
    room["tail"] = body[pos:].hex()
    layout["room"] = room


def geometry_exact(s):
    """The geometry section decodes and encodes back to the same bytes."""
    try:
        return mpdgeom.encode(mpdgeom.parse(s)) == s
    except (struct.error, ValueError, IndexError):
        return False


def build_room(d, layout):
    secs = []
    for s in layout["room"]["sections"]:
        if s["as"] == "gltf":
            path = os.path.join(d, "geometry.gltf")
            if not os.path.exists(path) and os.path.exists(os.path.join(d, "geometry.glb")):
                path = os.path.join(d, "geometry.glb")
            secs.append(mpdgeom.encode(mpdgeom.from_gltf(path)))
        elif s["as"] == "json":
            secs.append(encode_list(s["name"], json.load(open(os.path.join(d, s["name"] + ".json")))))
        elif s["as"] == "bin":
            secs.append(open(os.path.join(d, "room." + s["name"] + ".bin"), "rb").read())
        else:
            secs.append(b"")
    return struct.pack("<24I", *[len(s) for s in secs]) + b"".join(secs) + bytes.fromhex(layout["room"]["tail"])


def build(d, dst):
    layout = json.load(open(os.path.join(d, "room.json")))
    header = bytearray(bytes.fromhex(layout["header"]))
    out = bytearray(header)
    for p in layout["parts"]:
        name = p["name"]
        out += bytes.fromhex(p["gap"])
        if name == "spawns":
            body = encode_list("spawns", json.load(open(os.path.join(d, "spawns.json"))))
        elif name == "room" and "room" in layout:
            body = build_room(d, layout)
        else:
            body = open(os.path.join(d, name + ".bin"), "rb").read()
        i = PARTS.index(name)
        struct.pack_into("<i", header, i * 8, len(out))
        if i < 4:  # u_short length: keep the upper halfword as it was
            old = struct.unpack_from("<I", header, i * 8 + 4)[0]
            struct.pack_into("<I", header, i * 8 + 4, (old & 0xFFFF0000) | len(body))
        else:
            struct.pack_into("<i", header, i * 8 + 4, len(body))
        out += body
    out += bytes.fromhex(layout["end"])
    out[:48] = header
    os.makedirs(os.path.dirname(os.path.abspath(dst)), exist_ok=True)
    open(dst, "wb").write(out)


def verify(files, scratch):
    bad = 0
    for f in files:
        d = os.path.join(scratch, os.path.basename(f))
        export(f, d)
        rebuilt = os.path.join(d, "rebuilt.mpd")
        build(d, rebuilt)
        if open(f, "rb").read() != open(rebuilt, "rb").read():
            bad += 1
            print("DIFFERENT:", f)
    print("%d files, %d rebuilt identical, %d different" % (len(files), len(files) - bad, bad))
    return bad == 0


class Disc:
    """Files of the player's disc image (raw 2352-byte sectors, ISO 9660)."""

    def __init__(self, path):
        self.f = open(path, "rb")
        pvd = self.sector(16)
        root = self.listdir(struct.unpack_from("<I", pvd, 158)[0], struct.unpack_from("<I", pvd, 166)[0])
        self.root = root
        self.map = self.listdir(*root["MAP"])

    def sector(self, n):
        self.f.seek(n * 2352 + 24)
        return self.f.read(2048)

    def listdir(self, lba, size):
        out = {}
        for k in range((size + 2047) // 2048):
            d = self.sector(lba + k)
            p = 0
            while p < 2048 and d[p]:
                n = d[p + 32]
                name = d[p + 33:p + 33 + n].decode("latin1").split(";")[0]
                out[name] = (struct.unpack_from("<I", d, p + 2)[0], struct.unpack_from("<I", d, p + 10)[0])
                p += d[p]
        return out

    def has_media(self, kind, number):
        """Whether the disc has that music, effect or sound file."""
        folder, name = {"music": ("MUSIC", "MUSIC%03d.DAT"), "effect": ("EFFECT", "E%03d.P"),
                        "file": ("SE", "SEP%05d.DAT")}[kind]
        return name % number in self.listdir(*self.root[folder])

    @functools.lru_cache(maxsize=None)
    def folder(self, name):
        return self.listdir(*self.root[name])

    def read(self, lba, size):
        return b"".join(self.sector(lba + k) for k in range((size + 2047) // 2048))[:size]

    def room(self, zone, room):
        """(MPD file name, MPD bytes, ZND bytes) of room zone/room."""
        znd = self.read(*self.map["ZONE%03d.ZND" % zone])
        off, ln = struct.unpack_from("<II", znd, 0)
        if not 0 <= room < ln // 8:
            raise SystemExit("zone %d has rooms 0-%d" % (zone, ln // 8 - 1))
        lba = struct.unpack_from("<I", znd, off + room * 8)[0]
        name = next(k for k, v in self.map.items() if v[0] == lba)
        return name, self.read(*self.map[name]), znd


def main(argv):
    global CHEST_BYTES, ZONE_VRAM
    disc_path = os.path.join(os.path.dirname(os.path.abspath(__file__)), "../../disks/SLUS-01040.bin")
    if "--disc" in argv:
        i = argv.index("--disc")
        disc_path = argv[i + 1]
        del argv[i:i + 2]
    if "--znd" in argv:
        i = argv.index("--znd")
        ZONE_VRAM = mpdgeom.zone_vram(open(argv[i + 1], "rb").read())
        del argv[i:i + 2]
    if len(argv) >= 3 and argv[0] == "export" and "/" in argv[1] and not os.path.exists(argv[1]):
        zone, room = (int(x) for x in argv[1].split("/"))
        name, mpd, znd = Disc(disc_path).room(zone, room)
        ZONE_VRAM = mpdgeom.zone_vram(znd)
        os.makedirs(argv[2], exist_ok=True)
        src = os.path.join(argv[2], name)
        open(src, "wb").write(mpd)  # the original, kept next to the export
        export(src, argv[2])
        print("room %d/%d = MAP/%s -> %s (build it to %s/MAP/%s)" % (zone, room, name, argv[2], "MODDIR", name))
        return 0
    # sizeof(MpdRoomSection13) = 20 + sizeof(vs_Loot); vs_Loot ends with
    # misc[3] at 0x214 (loot.h), 4 bytes each (vs_LootedMisc).
    CHEST_BYTES = 20 + 0x214 + 3 * 4
    if len(argv) >= 3 and argv[0] == "export":
        export(argv[1], argv[2])
    elif len(argv) >= 3 and argv[0] == "build":
        build(argv[1], argv[2])
    elif len(argv) >= 2 and argv[0] == "verify":
        with tempfile.TemporaryDirectory(dir=os.environ.get("MPDTOOL_SCRATCH")) as t:
            return 0 if verify(argv[1:], t) else 1
    else:
        print(__doc__)
        return 2
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
