#!/usr/bin/env python3
"""Builds a mod from a recipe and the player's own disc.

    modbuild.py build MOD.json OUTDIR [--disc PATH]
                                   write the changed game files into OUTDIR
                                   (run the game with --mod OUTDIR)
    modbuild.py objects ZONE/ROOM [--disc PATH]
                                   list a room's 3D objects, to pick some

A recipe holds no game data, only what to do with it, so a mod can be
shared: whoever plays it builds it from their own disc. MOD.json:

    {"name": "My mod",
     "rooms": [
       {"room": "3/0",
        "remove": [5],
        "add": [{"from": "9/0", "objects": [3, 4], "offset": [256, 0, -128]}]}
     ]}

- "remove": objects of the room to empty (they keep their number, which the
  room's culling lists and scripts use);
- "add": objects of any room ({"from": "9/0", "objects": [...]}) or a
  model of your own ({"gltf": "statue.glb"}, a path next to MOD.json; see
  gltfimport.py), placed after the room's own and moved by "offset"
  (game units: 128 = one floor tile; y points down), or with "at": [x, y, z]
  put with their bottom centre at that point (plus "offset" if given).
  "collision": "surface" (default: Ashley stands on their tops, their
  walls block up to their height; a blocked tile fully covered by their
  floor becomes walkable), "solid" (their whole footprint is wall) or
  "none" (only seen). "turn": 90, 180 or 270 turns the piece (degrees,
  about the vertical axis) before it is placed.
- "clear": [i]: as remove, and the floor and walls the object most likely
  made (heights equal to its top) take the height of the floor around it.
- "paint": {"walls": [[sx, sz]], "floors": [[sx, sz, y]]}: the walk map
  by hand, per sub-cell of 32 units (sx = x // 32): walls, or floor at
  world height y. Applied after the pieces' collision.
- "spawns": {"remove": [i], "copy": [{"index": i, "x": tx, "z": tz,
  "from": "Z/R"}]}: enemies and objects (crates, ...) of the room's spawn
  list, removed or copied to tile tx, tz (both for the same i: moved; a
  crate standing on a removed one stays in the air) (from another room with "from":
  enemies from any zone, objects from the same zone only). An enemy from
  another zone is always there: the story conditions of its own room are
  dropped. Enemies of the room's scenes cannot be changed. A room that
  cannot hold its enemies is refused (enemies.py).
- "doors": [{"index": i, "to": "Z/R", "via": "Z/R"}]: door i of the room
  leads into room Z/R, arriving where the game's own door from room "via"
  (default: the first one found) arrives. The door keeps its place, lock
  and model.
- "chests": [{"index": i, "lock": "none"|"key"|"magic"|"locked", "key":
  item, "items": [[id, count], ...]}]: up to 3 items (the misc slots; the
  chest's equipment stays unless "equipment" is given).
  "equipment": {"weapon": {"from": "Z/R", "chest": i, "slot": "weapon"},
  "shield": "empty", ...}: slots weapon, blade, grip, shield, armor1,
  armor2, accessory, gem, each copied whole from a chest of the game
  ("slot" defaults to the same; armor1/armor2 take either) or emptied.
- "scripts": settings and texts of the room's scripts (scripttool.py dump
  Z/R lists them; "script" is "entry" or the triggered script's number):
  {"script": 0, "at": 34, "command": "playSound", "set": {"sound": 5}}
  changes settings of the command at that offset; {"script": 0, "text": 2,
  "to": "My words"} replaces a text (the number after the last one adds a
  text). {"script": 0, "at": 34, "command": "playSound", "remove": true}
  removes a command, {"script": 0, "before": 34, "add": "playSound",
  "set": {...}} adds one, {"script": 3, "new": true} makes an empty script
  (its end is at 16). Places are always those of the game's own script.
- "triggers": {"remove": i} removes a trigger of the room; {"when":
  "step"|"interact", "run": 3, "once": true, "if": [...]} adds one
  (conditions: scripttool.py encode_condition).
A recipe may also hold "events": [{"event": 11, "scripts": [...]}]: changes
to an event file (EVENT/0011.EVT, scripttool.py dump event/11), in the form
of a room's "scripts" without "script": the file has only one.
It may also hold "zones": [{"zone": 50, "music": 43}]: the music
the zone plays (the number of a music of the game; 0 none). Objects from
  another zone bring their textures: the tool copies the texels and
  palettes they use into free space of this zone's textures and adds them
  to its zone file (MAP/ZONEnnn.ZND).
"""
import copy
import json
import os
import struct
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import enemies  # noqa: E402
import mpdgeom  # noqa: E402
import mpdtool  # noqa: E402
import gltfimport  # noqa: E402
import scripttool  # noqa: E402

GEOMETRY = mpdtool.SECTIONS.index("geometry")
COLLISION = mpdtool.SECTIONS.index("collisionMap")
TILE_MAP = mpdtool.SECTIONS.index("tileMap")
TEXTURE_EFFECTS = mpdtool.SECTIONS.index("textureEffects")
PAL_ROWS = (224, 225, 226)  # row 227 is shaded by the game (func_80099960)
RESERVED_PALETTES = {(226, 3)}  # cloudstone palette swap (setCloudstonePalette)
PRIM_WARN = 1500  # polygons per room above which the drawing buffer may run short


# --- room file ---------------------------------------------------------------

def room_body(mpd):
    off, ln = mpdtool.parse(mpd)[0][1:]
    body = mpd[off:off + ln]
    if not mpdtool.room_splits(body):
        raise ValueError("this room file has no room sections")
    return body


def sections(body):
    lens = struct.unpack_from("<24I", body, 0)
    out, pos = [], 0x60
    for ln in lens:
        out.append(body[pos:pos + ln])
        pos += ln
    return out, body[pos:]


def geometry(mpd):
    return sections(room_body(mpd))[0][GEOMETRY]


def replace_sections(mpd, new):
    """The room file with sections replaced ({index: bytes}); later parts
    move."""
    secs, tail = sections(room_body(mpd))
    for i, data in new.items():
        secs[i] = data
    body = struct.pack("<24I", *[len(s) for s in secs]) + b"".join(secs) + tail
    header = bytearray(mpd[:48])
    parts = mpdtool.parse(mpd)
    order = sorted([(off, i, ln) for i, (_, off, ln) in enumerate(parts) if ln > 0])
    out = bytearray(header)
    pos = 48
    for off, i, ln in order:
        out += mpd[pos:off] if off >= pos else b""
        data = body if i == 0 else mpd[off:off + ln]
        struct.pack_into("<i", header, i * 8, len(out))
        if i < 4:
            old = struct.unpack_from("<I", header, i * 8 + 4)[0]
            struct.pack_into("<I", header, i * 8 + 4, (old & 0xFFFF0000) | (len(data) & 0xFFFF))  # mpdtool.parse
        else:
            struct.pack_into("<i", header, i * 8 + 4, len(data))
        out += data
        pos = off + ln
    out += mpd[pos:]
    out[:48] = header
    return bytes(out)


# --- collision ---------------------------------------------------------------
#
# collisionMap (2EA3C.c func_80099514): width, height (tiles), unk4, unk6;
# then per layer (2) a u16 per tile: block index (low 11 bits) + base
# (top 5 bits, x4); then 16-byte blocks of 4x4 signed heights (32-unit
# sub-cells). Height h (0..127, bit 0x80 a flag kept as is) is world
# y = (unk4 - 2h) * 8: walls and the space outside are h 127 (y -2032).
# tileMap: a u32 per tile, shape in bits 10-12 (5 = blocked, as walls).

class Collision:
    def __init__(self, data, tiles):
        self.w, self.h, self.unk4, self.unk6 = struct.unpack_from("<4h", data, 0)
        n = self.w * self.h
        self.cells = list(struct.unpack_from("<%dH" % (2 * n), data, 8))
        raw = data[8 + 4 * n:]
        self.blocks = [bytes(raw[i:i + 16]) for i in range(0, len(raw) - 15, 16)]
        self.tail = raw[len(self.blocks) * 16:]
        self.tiles = bytearray(tiles)
        self.changed = {}  # (tx, tz) -> 16 heights with flags (0..255)
        self.marked = False

    def sub(self, tx, tz):
        """The 16 heights (h | flag) of a tile of layer 0."""
        if (tx, tz) in self.changed:
            return self.changed[(tx, tz)]
        cell = self.cells[tz * self.w + tx]
        base = (cell & 0xF800) >> 9
        b = self.blocks[cell & 0x7FF]
        out = []
        for k in range(16):
            v = b[k] - 256 if b[k] > 127 else b[k]
            out.append(((v + base) & 0x7F) | (b[k] & 0x80))
        return out

    def h_of(self, y):
        return max(0, min(127, int(round((self.unk4 * 8 - y) / 16.0))))

    def shape(self, tx, tz):
        if len(self.tiles) < (tz * self.w + tx + 1) * 4:
            return 0
        return (struct.unpack_from("<I", self.tiles, (tz * self.w + tx) * 4)[0] >> 10) & 7

    def set_shape(self, tx, tz, shape):
        if len(self.tiles) >= (tz * self.w + tx + 1) * 4:
            v = struct.unpack_from("<I", self.tiles, (tz * self.w + tx) * 4)[0]
            struct.pack_into("<I", self.tiles, (tz * self.w + tx) * 4, (v & ~(7 << 10)) | (shape << 10))

    def mark_steps(self, tiles):
        """The game looks for step triggers on marked tiles only."""
        for tx, tz in sorted(tiles):
            at = (tz * self.w + tx) * 4
            if tx >= self.w or tz >= self.h or at + 4 > len(self.tiles):
                raise ValueError("a \"step\" trigger's tile %d, %d is outside the room (%d by %d)"
                                 % (tx, tz, self.w, self.h))
            if self.shape(tx, tz) == 5:
                print("note: the \"step\" trigger's tile %d, %d is a wall" % (tx, tz))
            v = struct.unpack_from("<I", self.tiles, at)[0]
            struct.pack_into("<I", self.tiles, at, v | scripttool.STEP_TILE)
            self.marked = True

    def add(self, objects, mode):
        """Raises the floor under objects: "surface" = their top surfaces
        (walls up to their top), "solid" = all of their footprint becomes
        wall. A blocked tile fully covered by a surface becomes floor."""
        tops, walls = {}, {}  # sub-cell (sx, sz) -> highest y (most negative)
        for o in objects:
            ox, oy, oz = o["pos"]
            for p in o["polys"]:
                vs = [(x + ox, y + oy, z + oz) for x, y, z in p["verts"]]
                tris = [vs[:3]] + ([[vs[1], vs[3], vs[2]]] if p["quad"] else [])
                for t in tris:
                    rasterize(t, tops, walls)
        out = 0
        for key in tops:  # walls reach one sub-cell past their footprint: not counted
            sx, sz = key
            tx, tz = sx // 4, sz // 4
            if not (0 <= tx < self.w and 0 <= tz < self.h):
                out += 1
        cover = {}
        for (sx, sz) in set(tops) | set(walls):
            tx, tz = sx // 4, sz // 4
            if 0 <= tx < self.w and 0 <= tz < self.h:
                cover.setdefault((tx, tz), set()).add((sx & 3) + 4 * (sz & 3))
        for (tx, tz), subs in cover.items():
            hs = list(self.sub(tx, tz))
            if mode == "solid":
                for k in subs:
                    hs[k] = 127 | (hs[k] & 0x80)
                if len(subs) == 16:
                    self.set_shape(tx, tz, 5)
            else:
                floor_tile = self.shape(tx, tz) == 5 and all(
                    (tx * 4 + k % 4, tz * 4 + k // 4) in tops for k in range(16))
                for k in subs:
                    key = (tx * 4 + k % 4, tz * 4 + k // 4)
                    y = min(tops.get(key, 99999), walls.get(key, 99999))
                    nh = self.h_of(y)
                    if floor_tile or nh > (hs[k] & 0x7F):
                        hs[k] = nh | (hs[k] & 0x80)
                if floor_tile:
                    self.set_shape(tx, tz, 0)
            self.changed[(tx, tz)] = hs
        return out

    def clear(self, objects):
        """Undoes what objects (being removed) most likely made: each
        sub-cell under them whose height is their top there (within one
        step of 16 units) takes the height of the nearest sub-cell outside
        their footprint; a blocked tile freed whole becomes floor. Returns
        the number of sub-cells changed."""
        tops, walls = {}, {}
        for o in objects:
            ox, oy, oz = o["pos"]
            for p in o["polys"]:
                vs = [(x + ox, y + oy, z + oz) for x, y, z in p["verts"]]
                for t in [vs[:3]] + ([[vs[1], vs[3], vs[2]]] if p["quad"] else []):
                    rasterize(t, tops, walls)
        made = {}
        for key in set(tops) | set(walls):
            sx, sz = key
            tx, tz = sx // 4, sz // 4
            if not (0 <= tx < self.w and 0 <= tz < self.h):
                continue
            y = min(tops.get(key, 99999), walls.get(key, 99999))
            h = self.sub(tx, tz)[(sx & 3) + 4 * (sz & 3)] & 0x7F
            if abs(h - self.h_of(y)) <= 1 or (h == 127 and key in walls):
                made[key] = h
        if not made:
            return 0

        def height(key):
            sx, sz = key
            tx, tz = sx // 4, sz // 4
            if not (0 <= tx < self.w and 0 <= tz < self.h):
                return None
            return self.sub(tx, tz)[(sx & 3) + 4 * (sz & 3)]

        # breadth-first from the floor around the footprint
        floor = {}
        frontier = []
        for sx, sz in made:
            for d in ((1, 0), (-1, 0), (0, 1), (0, -1)):
                n = (sx + d[0], sz + d[1])
                if n not in made and n not in floor:
                    v = height(n)
                    if v is not None and (v & 0x7F) != 127:
                        floor[n] = v & 0x7F
                        frontier.append(n)
        if not frontier:
            return 0
        fill = {}
        while frontier:
            nxt = []
            for sx, sz in frontier:
                v = floor.get((sx, sz), fill.get((sx, sz)))
                for d in ((1, 0), (-1, 0), (0, 1), (0, -1)):
                    n = (sx + d[0], sz + d[1])
                    if n in made and n not in fill:
                        fill[n] = v
                        nxt.append(n)
            frontier = nxt
        fill = {k: v for k, v in fill.items() if v != made[k]}
        tiles = {}
        for (sx, sz), v in fill.items():
            tx, tz = sx // 4, sz // 4
            hs = tiles.setdefault((tx, tz), list(self.sub(tx, tz)))
            k = (sx & 3) + 4 * (sz & 3)
            hs[k] = v | (hs[k] & 0x80)
        for (tx, tz), hs in tiles.items():
            self.changed[(tx, tz)] = hs
            if self.shape(tx, tz) == 5:  # the walls left keep blocking by their height
                self.set_shape(tx, tz, 0)
        return len(fill)

    def paint(self, walls, floors):
        """Sets sub-cells (32 units, room coordinates / 32) by hand: walls,
        and floors [sx, sz, world y]. A blocked tile with a floor painted in
        it becomes open (its walls keep blocking by height); a tile painted
        all wall becomes blocked."""
        touched = {}
        for item, wall in [(w, True) for w in walls] + [(f, False) for f in floors]:
            sx, sz = int(item[0]), int(item[1])
            tx, tz = sx // 4, sz // 4
            if not (0 <= tx < self.w and 0 <= tz < self.h):
                raise ValueError("painted sub-cell %d, %d is outside the room's map (%d x %d tiles)"
                                 % (sx, sz, self.w, self.h))
            hs = touched.setdefault((tx, tz), list(self.sub(tx, tz)))
            k = (sx & 3) + 4 * (sz & 3)
            hs[k] = (127 if wall else self.h_of(int(item[2]))) | (hs[k] & 0x80)
        for (tx, tz), hs in touched.items():
            self.changed[(tx, tz)] = hs
            walled = sum(1 for h in hs if (h & 0x7F) == 127)
            if walled == 16:
                self.set_shape(tx, tz, 5)
            elif self.shape(tx, tz) == 5:
                self.set_shape(tx, tz, 0)

    def encode(self):
        cells = list(self.cells)
        blocks = list(self.blocks)
        index = {b: i for i, b in reversed(list(enumerate(blocks)))}
        for (tx, tz), hs in self.changed.items():
            b = bytes(hs)  # base 0: each height stored whole, flag in bit 7
            if b not in index:
                if len(blocks) >= 2048:
                    raise ValueError("the room's collision map has no room for more height blocks")
                index[b] = len(blocks)
                blocks.append(b)
            cells[tz * self.w + tx] = index[b]
        head = struct.pack("<4h", self.w, self.h, self.unk4, self.unk6)
        return head + struct.pack("<%dH" % len(cells), *cells) + b"".join(blocks) + self.tail, bytes(self.tiles)


def rasterize(t, tops, walls):
    """Sub-cells (32 units) under a triangle: the surface height at each
    sub-cell centre, or for a (near) vertical triangle, its top along its
    footprint."""
    (ax, ay, az), (bx, by, bz), (cx, cy, cz) = t
    area = (bx - ax) * (cz - az) - (cx - ax) * (bz - az)
    lo_x, hi_x = int(min(ax, bx, cx)) // 32, int(max(ax, bx, cx)) // 32
    lo_z, hi_z = int(min(az, bz, cz)) // 32, int(max(az, bz, cz)) // 32
    top = min(ay, by, cy)
    if abs(area) < 32 * 32 / 4:  # standing up: a wall along its footprint
        pts = [(ax, az), (bx, bz), (cx, cz)]
        for sx in range(lo_x - 1, hi_x + 2):
            for sz in range(lo_z - 1, hi_z + 2):
                px, pz = sx * 32 + 16, sz * 32 + 16
                for i in range(3):
                    (x0, z0), (x1, z1) = pts[i], pts[(i + 1) % 3]
                    dx, dz = x1 - x0, z1 - z0
                    l2 = dx * dx + dz * dz
                    f = 0 if l2 == 0 else max(0.0, min(1.0, ((px - x0) * dx + (pz - z0) * dz) / l2))
                    if (px - x0 - f * dx) ** 2 + (pz - z0 - f * dz) ** 2 <= 16 * 16:
                        walls[(sx, sz)] = min(walls.get((sx, sz), 99999), top)
                        break
        return
    for sx in range(lo_x, hi_x + 1):
        for sz in range(lo_z, hi_z + 1):
            px, pz = sx * 32 + 16, sz * 32 + 16
            w0 = ((bx - px) * (cz - pz) - (cx - px) * (bz - pz)) / area
            w1 = ((cx - px) * (az - pz) - (ax - px) * (cz - pz)) / area
            w2 = 1 - w0 - w1
            if min(w0, w1, w2) < -1e-6:
                continue
            y = w0 * ay + w1 * by + w2 * cy
            tops[(sx, sz)] = min(tops.get((sx, sz), 99999), y)


# --- spawns (enemies and objects) ---------------------------------------------
#
# Same rules as the editor's spawn edits (port/editor/spawns.cpp): an
# enemy with a fixed slot is a scene actor, never removed nor copied; a
# removed enemy is hidden, a removed object gets a spawn condition that
# never holds (the game keeps per-room state by list index); copies are
# added after the room's own entries.

SPAWNS = mpdtool.PARTS.index("spawns")


def part(mpd, i):
    _, off, ln = mpdtool.parse(mpd)[i]
    return mpd[off:off + ln]


def replace_part(mpd, idx, data):
    """The file with part idx (not the room part) replaced; later parts move."""
    header = bytearray(mpd[:48])
    parts = mpdtool.parse(mpd)
    order = sorted([(off, i, ln) for i, (_, off, ln) in enumerate(parts) if ln > 0 or i == idx])
    out = bytearray(header)
    pos = 48
    for off, i, ln in order:
        out += mpd[pos:off] if off >= pos else b""
        body = data if i == idx else mpd[off:off + ln]
        struct.pack_into("<i", header, i * 8, len(out))
        if i < 4:
            old = struct.unpack_from("<I", header, i * 8 + 4)[0]
            struct.pack_into("<I", header, i * 8 + 4, (old & 0xFFFF0000) | (len(body) & 0xFFFF))
        else:
            struct.pack_into("<i", header, i * 8 + 4, len(body))
        out += body
        pos = max(pos, off + ln)
    out += mpd[pos:]
    out[:48] = header
    return bytes(out)


def edit_spawns(data, edits, zone, spaces, label):
    """The spawn list with "remove": [i] and "copy": [{"index", "x", "z",
    "from": "Z/R"}] applied. spaces: zone number -> its ZoneSpace."""
    lst = mpdtool.decode_list("spawns", data)
    entries = lst["entries"]
    own = len(entries)
    asis = copy.deepcopy(entries)  # a copy of a removed entry is a move
    for i in edits.get("remove", []):
        if not 0 <= i < own:
            raise ValueError("room %s has spawns 0-%d (remove %d)" % (label, own - 1, i))
        e = entries[i]
        if e["kind"] == "enemy":
            if e["slot"] != 0:
                raise ValueError("room %s spawn %d is an actor of the room's scenes: it cannot be removed" % (label, i))
            # Hidden, and a visibility test that holds while Ashley lives
            # (statTest 1: hidden when statValue < his HP; 146C.c): the room's
            # remembered enemy state (vs_main_zoneEnemyCache, also in saves)
            # restores "hidden", not the test.
            e["hidden"], e["statTest"], e["statValue"] = 1, 1, 0
        else:
            e["flagMin"], e["flagMax"] = 255, 0
    used = {0, 1} | {e["slot"] for e in entries if e["kind"] == "object"} | \
        {e["slot"] for e in entries if e["kind"] == "enemy"}
    for c in edits.get("copy", []):
        src = asis
        if "from" in c:
            fz, fr = parse_room(c["from"])
            src = mpdtool.decode_list("spawns", part(spaces(fz).room_file(fr)[1], SPAWNS))["entries"]
        else:
            fz = zone
        i = c["index"]
        if not 0 <= i < len(src):
            raise ValueError("room %s: no spawn %d to copy" % (c.get("from", label), i))
        e = copy.deepcopy(src[i])
        if not (0 <= c["x"] < 256 and 0 <= c["z"] < 256):
            raise ValueError("room %s: a spawn's tile is 0-255" % label)
        if e["kind"] == "enemy":
            if e["slot"] != 0:
                raise ValueError("room %s: spawn %d is a scene actor: it cannot be copied" % (label, i))
            e["hidden"] = 0
            e["index"] = len(entries)  # the game remembers its state by its place in the list
            e["rest"] = enemies.own_number(e["rest"], [o["rest"] for o in entries if o["kind"] == "enemy"],
                                           "from" in c and c["from"] != label)
            if fz != zone:
                e["flagTest"] = e["statTest"] = e["flagValue"] = e["statValue"] = 0
                e["rest"] = e["rest"][:-2] + "00"  # sceneTest
                kinds = spaces(fz).enemies
                if e["id"] >= len(kinds):
                    raise ValueError("room %s: spawn %d is not an enemy of its zone" % (c["from"], i))
                e["id"] = enemies.import_enemy(spaces(zone).enemies, kinds[e["id"]])
        elif fz != zone:
            raise ValueError("room %s: objects can be copied from rooms of zone %d only (enemies from any zone)"
                             % (label, zone))
        else:
            slot = next((s for s in range(15, 1, -1) if s not in used), None)
            if slot is None:
                raise ValueError("room %s: no free object slot for another copy" % label)
            used.add(slot)
            e["slot"] = slot
        e["x"], e["z"] = c["x"], c["z"]
        entries.append(e)
    return mpdtool.encode_list("spawns", lst)


# --- doors ---------------------------------------------------------------------
#
# A door (vs_Warp, part 6) keeps what belongs to the room it is in: its
# trigger tile, its unlock flag and value, its door model (doorId: the
# room's door objects, 146C.c getDoorId). Its destination (zone, room,
# arrival tile, surface, facing, walk/face flags) is copied from a door
# of the game that already leads into the target room: a known arrival.

DOORS = mpdtool.SECTIONS.index("doors")
ARRIVAL = ("toZone", "toRoom", "arrivalX", "arrivalZ", "arrivalSurface", "facing", "walkForward", "faceCamera")


def zone_room_files(disc, z):
    name = "ZONE%03d.ZND" % z
    if name not in disc.map:
        return []
    znd = disc.read(*disc.map[name])
    off, n = struct.unpack_from("<II", znd, 0)
    out = []
    for r in range(n // 8):
        lba = struct.unpack_from("<I", znd, off + r * 8)[0]
        out.append(next((k for k, v in disc.map.items() if v[0] == lba), None))
    return out


def entrances(disc, target):
    """Doors of the game leading into room target (zone, room): [(from, door)]."""
    found = []
    for z in range(256):
        for r, name in enumerate(zone_room_files(disc, z)):
            if name is None:
                continue
            try:
                data = sections(room_body(disc.read(*disc.map[name])))[0][DOORS]
            except (ValueError, struct.error):
                continue
            for d in mpdtool.decode_list("doors", data)["entries"]:
                if (d["toZone"], d["toRoom"]) == target:
                    found.append(((z, r), d))
    return found


def edit_doors(data, edits, disc, label):
    lst = mpdtool.decode_list("doors", data)
    for e in edits:
        i = e["index"]
        if not 0 <= i < len(lst["entries"]):
            raise ValueError("room %s has doors 0-%d (door %d)" % (label, len(lst["entries"]) - 1, i))
        target = parse_room(e["to"])
        ways = entrances(disc, target)
        if "via" in e:
            via = parse_room(e["via"])
            ways = [w for w in ways if w[0] == via]
        if not ways:
            raise ValueError("room %s door %d: no door of the game leads into room %s%s, so there is no "
                             "known place to arrive" % (label, i, e["to"],
                                                        " from " + e["via"] if "via" in e else ""))
        src = ways[0][1]
        for k in ARRIVAL:
            lst["entries"][i][k] = src[k]
    return mpdtool.encode_list("doors", lst)


# --- chests --------------------------------------------------------------------
#
# MpdRoomSection13 (mpd.h): 564 bytes; shorts tile x, z at 0, 2, lock at
# 12 (0 none, 1 key, 2 bound by magic, 3 locked), key item at 14, opened
# flag at 16; vs_Loot at 20, its three misc slots {u16 id, difficulty
# flags, count} at 20 + 0x214. Difficulty flags 3: given on every
# difficulty (as the editor's Room window sets them).

# The room file's "loot" part (a vs_Loot) is copied over chest 0's loot
# when the room loads (146C.c loadMpdLootSection): chest 0's items go
# there as well.
CHESTS = mpdtool.SECTIONS.index("chests")
LOOT = mpdtool.PARTS.index("loot")
CHEST = 564
LOCKS = {"none": 0, "key": 1, "magic": 2, "locked": 3}


def set_items(buf, at, items):
    if len(items) > 3:
        raise ValueError("a chest holds 3 items (and its equipment) at most")
    for k in range(3):
        item_id, n = (list(items[k]) + [1])[:2] if k < len(items) else (0, 0)
        if not (0 <= item_id < 65536 and 0 <= n < 128):
            raise ValueError("an item is [id, count]: id 0-65535, count 0-127")
        struct.pack_into("<HBB", buf, at + 0x214 + 4 * k, item_id, 3 if item_id else 0, n)


# Equipment slots of a vs_Loot (loot.h; offsets from the type database):
# name -> (offset, size, id offset in the slot, id bytes). Each starts with
# its difficulty flags (0: never given).
SLOTS = {"weapon": (0, 172, 4, 1), "blade": (172, 48, 4, 1), "grip": (220, 20, 4, 2),
         "shield": (240, 128, 4, 1), "armor1": (368, 44, 4, 1), "armor2": (412, 44, 4, 1),
         "accessory": (456, 44, 4, 1), "gem": (500, 32, 4, 2)}


def slot_kind(name):
    return "armor" if name.startswith("armor") else name


def chest_loots(disc, z, r):
    """[(chest index, vs_Loot bytes as the game sees them)] of a room."""
    name = zone_room_files(disc, z)[r]
    mpd = disc.read(*disc.map[name])
    try:
        data = sections(room_body(mpd))[0][CHESTS]
    except (ValueError, struct.error):
        return []
    out = []
    for i in range(len(data) // CHEST):
        loot = data[i * CHEST + 20:(i + 1) * CHEST]
        if i == 0 and len(part(mpd, LOOT)) >= 544:
            loot = part(mpd, LOOT)[:544]
        out.append((i, loot))
    return out


def slot_id(loot, slot):
    off, size, ido, n = SLOTS[slot]
    if loot[off] == 0:
        return 0
    return loot[off + ido] if n == 1 else struct.unpack_from("<H", loot, off + ido)[0]


def equipment_catalogue(disc):
    """Every equipment slot filled in a chest of the game:
    [(slot, zone, room, chest, id)]."""
    out = []
    for z in range(256):
        for r, name in enumerate(zone_room_files(disc, z)):
            if name is None:
                continue
            for i, loot in chest_loots(disc, z, r):
                for slot in SLOTS:
                    sid = slot_id(loot, slot)
                    if sid:
                        out.append((slot, z, r, i, sid))
    return out


def set_equipment(buf, at, equipment, disc, label):
    for slot, src in equipment.items():
        if slot not in SLOTS:
            raise ValueError("room %s: no equipment slot %r (%s)" % (label, slot, ", ".join(SLOTS)))
        off, size, _, _ = SLOTS[slot]
        if src == "empty":
            buf[at + off:at + off + size] = bytes(size)
            continue
        z, r = parse_room(src["from"])
        from_slot = src.get("slot", slot)
        if slot_kind(from_slot) != slot_kind(slot):
            raise ValueError("room %s: a %s slot takes a %s, not a %s" % (label, slot, slot_kind(slot), from_slot))
        loots = dict(chest_loots(disc, z, r))
        if src.get("chest", 0) not in loots:
            raise ValueError("room %s has no chest %d" % (src["from"], src.get("chest", 0)))
        loot = loots[src.get("chest", 0)]
        if not slot_id(loot, from_slot):
            raise ValueError("chest %d of room %s has no %s" % (src.get("chest", 0), src["from"], from_slot))
        foff = SLOTS[from_slot][0]
        record = bytearray(loot[foff:foff + size])
        record[0] = 3  # given on every difficulty
        buf[at + off:at + off + size] = record


def edit_loot(data, edits, disc, label):
    """The loot part with chest 0's items and equipment, if the recipe sets them."""
    data = bytearray(data)
    for e in edits:
        if e["index"] == 0 and len(data) >= 544:
            if "items" in e:
                set_items(data, 0, e["items"])
            if "equipment" in e:
                set_equipment(data, 0, e["equipment"], disc, label)
    return bytes(data)


def edit_chests(data, edits, label, disc):
    data = bytearray(data)
    count = len(data) // CHEST
    for e in edits:
        i = e["index"]
        if not 0 <= i < count:
            raise ValueError("room %s has %s" % (label, "chests 0-%d (chest %d)" % (count - 1, i) if count else "no chest"))
        at = i * CHEST
        if "lock" in e:
            lock = LOCKS.get(e["lock"], e["lock"])
            if lock not in (0, 1, 2, 3):
                raise ValueError('a chest\'s lock is "none", "key", "magic" or "locked"')
            struct.pack_into("<h", data, at + 12, lock)
        if "key" in e:
            struct.pack_into("<h", data, at + 14, int(e["key"]))
        if "items" in e:
            set_items(data, at + 20, e["items"])
        if "equipment" in e:
            set_equipment(data, at + 20, e["equipment"], disc, label)
    return bytes(data)


# --- zone textures -----------------------------------------------------------

def shift_effects(data, delta):
    """Texture animations of kinds 0 and 2 name their polygon by its offset
    in the geometry section: move them by delta bytes."""
    data = bytearray(data)
    sizes = {0: 24, 1: 20, 2: 32, 6: 36}
    pos = 0
    while pos + 8 <= len(data) and data[pos + 6] in sizes:
        if data[pos + 6] in (0, 2):
            struct.pack_into("<I", data, pos, struct.unpack_from("<I", data, pos)[0] + delta)
        pos += sizes[data[pos + 6]]
    return bytes(data)


def page_of(tpage):
    t = (tpage + mpdgeom.LOAD_TPAGE) & 0xFFFF
    return (t & 15) * 64, ((t >> 4) & 1) * 256, (t >> 7) & 3


def zone_tims(znd):
    """[(x, y, w, h, kind)] of the zone's TIMs at their VRAM place."""
    out = []
    p = struct.unpack_from("<I", znd, 16)[0] + 16
    count = struct.unpack_from("<I", znd, p)[0]
    p += 4
    for _ in range(count):
        size = struct.unpack_from("<I", znd, p)[0]
        _, flag, _, x, y, w, h = struct.unpack_from("<IIIHHHH", znd, p + 4)
        if flag & 7 == 2:
            out.append((x, y, w, h, "palette") if x >= 768 else (x - 320, y + 256, w, h, "page"))
        p += 4 + size
    return out


def add_tims(znd, tims):
    """The zone file with TIMs added: [(x, y, w, h, words)] at VRAM places
    (pages as loadZndTims moves them, palettes in rows 224-226)."""
    znd = bytearray(znd)
    tim_off, tim_len = struct.unpack_from("<II", znd, 16)
    if tim_off + tim_len != len(znd):
        raise ValueError("the zone file's textures are not its last part")
    p = tim_off + 16
    added = b""
    for x, y, w, h, words in tims:
        if x < 768:
            x, y = x + 320, y - 256
        block = struct.pack("<IHHHH", 12 + w * h * 2, x, y, w, h) + struct.pack("<%dH" % (w * h), *words)
        tim = struct.pack("<II", 0x10, 2) + block
        tim += bytes(-len(tim) % 4)  # loadZndTims steps through the list in words
        added += struct.pack("<I", len(tim)) + tim
    count = struct.unpack_from("<I", znd, p)[0]
    struct.pack_into("<I", znd, p, count + len(tims))
    struct.pack_into("<I", znd, tim_off, struct.unpack_from("<I", znd, tim_off)[0] + len(added))
    struct.pack_into("<I", znd, 20, tim_len + len(added))
    return bytes(znd) + added


class ZoneSpace:
    """Free texels and palettes of a zone: inside its texture pages, not used
    by any polygon of its rooms nor by their texture animations."""

    def __init__(self, disc, zone):
        self.disc, self.zone = disc, zone
        self.znd = disc.read(*disc.map["ZONE%03d.ZND" % zone])
        self.vram = mpdgeom.zone_vram(self.znd)
        self.free = bytearray(1024 * 512)  # 1 = a word we may write
        self.palettes_loaded = set()
        for x, y, w, h, kind in zone_tims(self.znd):
            if kind == "page":
                for row in range(max(y, 0), min(y + h, 512)):
                    self.free[row * 1024 + x:row * 1024 + x + w] = b"\1" * w
            else:
                for row in range(y, y + h):
                    for slot in range((x - 768) // 16, (x - 768 + w + 15) // 16):
                        self.palettes_loaded.add((row, slot))
        self.palettes_used = set(RESERVED_PALETTES)
        for r in range(self.room_count()):
            mpd = self.room_file(r)[1]
            try:
                geom = geometry(mpd)
                secs = sections(room_body(mpd))[0]
            except ValueError:
                continue
            if not geom:
                continue
            for o in mpdgeom.parse(geom):
                for p in o["polys"]:
                    self.use_poly(p)
            self.use_effects(secs[TEXTURE_EFFECTS], geom)
        self.enemies = enemies.zone_enemies(self.znd)
        self.own_enemies = len(self.enemies)
        self.added = []  # TIMs to add: (x, y, w, h, words)
        self.copies = {}  # (source zone, x, y, w, h) -> where its copy went

    def room_count(self):
        return struct.unpack_from("<I", self.znd, 4)[0] // 8

    def room_file(self, room):
        off = struct.unpack_from("<I", self.znd, 0)[0]
        lba = struct.unpack_from("<I", self.znd, off + room * 8)[0]
        name = next(k for k, v in self.disc.map.items() if v[0] == lba)
        return name, self.disc.read(*self.disc.map[name])

    def use(self, x, y, w, h):
        for row in range(max(y, 0), min(y + h, 512)):
            a, b = max(x, 0), min(x + w, 1024)
            if a < b:
                self.free[row * 1024 + a:row * 1024 + b] = bytes(b - a)

    def use_texels(self, tpage, u0, v0, u1, v1):
        px, py, depth = page_of(tpage)
        per = 4 >> depth if depth < 2 else 1
        self.use(px + u0 // per, py + v0, u1 // per - u0 // per + 1, v1 - v0 + 1)

    def use_poly(self, p):
        us = [uv[0] for uv in p["uvs"]]
        vs = [uv[1] for uv in p["uvs"]]
        self.use_texels(p["tpage"], min(us), min(vs), max(us), max(vs))
        self.palettes_used.add((p["clut"] >> 6, (p["clut"] & 63) - 48))  # x = 768 + 16 * slot

    def use_effects(self, data, geom):
        """Texture animations (2842C.c func_80092548): frames and scrolling
        move polygons' texture coordinates inside an area, kind 1 copies
        areas of VRAM (and their half-size copies)."""
        sizes = {0: 24, 1: 20, 2: 32, 6: 36}
        pos = 0
        while pos + 8 <= len(data):
            kind = data[pos + 6]
            if kind not in sizes:
                break
            e = data[pos:pos + sizes[kind]]
            if kind in (0, 2):
                tpage = struct.unpack_from("<H", geom, struct.unpack_from("<I", e, 0)[0] + 0x1E)[0]
                bu, bv = e[8], e[9]
                if kind == 0:
                    frames, cols, fw, fh = e[10], max(e[11], 1), e[12], e[13]
                    w, h = fw * cols, fh * ((frames + cols - 1) // cols + 1)
                else:
                    w, h = e[10], e[11]
                self.use_texels(tpage, bu, bv, min(bu + w, 255), min(bv + h, 255))
            elif kind == 1:
                frames, cols = e[2], max(e[3], 1)
                x, y, w, h = struct.unpack_from("<4h", e, 12)
                x, y = x - 320, y + 256
                self.use(x, y, w * cols, h * ((frames + cols - 1) // cols + 1))
                self.use((x % 64) // 2 - 64 + (x & 0x3C0), (y % 256) // 2 + (y & 0x100),
                         w * cols // 2 + 1, h * ((frames + cols) // cols + 1) // 2 + 1)
            pos += sizes[kind]

    def find(self, w, h):
        """A free w x h word rectangle inside one texture page, or None."""
        for py in (256, 0):
            for px in range(0, 1024, 64):
                for y in range(py, py + 256 - h + 1):
                    for x in range(px, px + 64 - w + 1):
                        if self.fits(x, y, w, h):
                            return x, y
        return None

    def fits(self, x, y, w, h):
        need = b"\1" * w
        for row in range(y, y + h):
            if self.free[row * 1024 + x:row * 1024 + x + w] != need:
                return False
        return True

    def palette_words(self, row, slot):
        return [self.vram[row * 1024 + 768 + slot * 16 + k] or 0 for k in range(16)]

    def find_palette(self, words):
        """A palette slot (row, slot) holding these 16 colours: one the zone
        already has, else a free one (never loaded first, then unused)."""
        for row in PAL_ROWS:
            for slot in range(16):
                if (row, slot) in self.palettes_loaded and self.palette_words(row, slot) == words:
                    return row, slot, False
        for prefer_unloaded in (True, False):
            for row in PAL_ROWS:
                for slot in range(16):
                    key = (row, slot)
                    if key in self.palettes_used or (prefer_unloaded and key in self.palettes_loaded):
                        continue
                    return row, slot, True
        return None

    def take_palette(self, words):
        found = self.find_palette(words)
        if found is None:
            raise ValueError("zone %d has no free palette left" % self.zone)
        row, slot, new = found
        if new:
            self.palettes_used.add((row, slot))
            self.palettes_loaded.add((row, slot))
            for k in range(16):
                self.vram[row * 1024 + 768 + slot * 16 + k] = words[k]
            self.added.append((768 + slot * 16, row, 16, 1, words))
        return row * 64 + 48 + slot

    def put_texels(self, w, h, words):
        """Places new texels (w x h words) in free space: their VRAM place."""
        found = self.find(w, h)
        if found is None:
            raise ValueError("zone %d has no free %dx%d texture space left" % (self.zone, w * 4, h))
        dx, dy = found
        self.use(dx, dy, w, h)
        for row in range(h):
            self.vram[(dy + row) * 1024 + dx:(dy + row) * 1024 + dx + w] = words[row * w:(row + 1) * w]
        self.added.append((dx, dy, w, h, list(words)))
        return dx, dy

    def take_texels(self, src, x, y, w, h):
        key = (src.zone, x, y, w, h)
        if key in self.copies:  # the same texels copied again
            return self.copies[key]
        src_vram = src.vram
        found = self.find(w, h)
        if found is None:
            raise ValueError("zone %d has no free %dx%d texture space left" % (self.zone, w * 4, h))
        dx, dy = found
        words = []
        for row in range(h):
            words += [src_vram[(y + row) * 1024 + x + k] or 0 for k in range(w)]
        self.use(dx, dy, w, h)
        for row in range(h):
            self.vram[(dy + row) * 1024 + dx:(dy + row) * 1024 + dx + w] = words[row * w:(row + 1) * w]
        self.added.append((dx, dy, w, h, words))
        self.copies[key] = (dx, dy)
        return dx, dy


# --- moving polygons' textures between zones ----------------------------------

def clusters(polys):
    """Groups of polygons of one texture page whose texel boxes overlap:
    [(tpage page, [polys], (u0, v0, u1, v1))]."""
    out = []
    for p in polys:
        page = page_of(p["tpage"])
        us = [uv[0] for uv in p["uvs"]]
        vs = [uv[1] for uv in p["uvs"]]
        box = [min(us), min(vs), max(us), max(vs)]
        out.append([page, [p], box])
    merged = True
    while merged:
        merged = False
        for i in range(len(out)):
            for j in range(i + 1, len(out)):
                a, b = out[i], out[j]
                if a[0] == b[0] and a[2][0] <= b[2][2] + 4 and b[2][0] <= a[2][2] + 4 \
                        and a[2][1] <= b[2][3] + 4 and b[2][1] <= a[2][3] + 4:
                    a[1] += b[1]
                    a[2] = [min(a[2][0], b[2][0]), min(a[2][1], b[2][1]),
                            max(a[2][2], b[2][2]), max(a[2][3], b[2][3])]
                    del out[j]
                    merged = True
                    break
            if merged:
                break
    return out


def move_textures(polys, src, dst):
    """Copies the texels and palettes polys use from zone src to zone dst
    and points the polygons at the copies."""
    for (px, py, depth), group, (u0, v0, u1, v1) in clusters(polys):
        if depth != 0:
            raise ValueError("only 4-bit textures are handled (this one is depth %d)" % depth)
        wx, wy = px + u0 // 4, py + v0
        w, h = u1 // 4 - u0 // 4 + 1, v1 - v0 + 1
        dx, dy = dst.take_texels(src, wx, wy, w, h)
        du, dv = (dx - (dx & ~63)) * 4 - (u0 // 4) * 4, (dy & 255) - v0
        page = ((dx // 64) & 15) | (((dy // 256) & 1) << 4)
        for p in group:
            t = (p["tpage"] + mpdgeom.LOAD_TPAGE) & 0xFFFF
            t = (t & ~0x1F) | page
            p["tpage"] = (t - mpdgeom.LOAD_TPAGE) & 0xFFFF
            p["uvs"] = [(u + du, v + dv) for u, v in p["uvs"]]
    cache = {}
    for p in polys:
        if p["clut"] not in cache:
            cy, cx = p["clut"] >> 6, (p["clut"] & 63) * 16
            words = [src.vram[cy * 1024 + cx + k] or 0 for k in range(16)]
            cache[p["clut"]] = dst.take_palette(words)
        p["clut"] = cache[p["clut"]]


# --- recipe ------------------------------------------------------------------

def parse_room(s):
    zone, room = (int(x) for x in str(s).split("/"))
    return zone, room


def shift(obj, offset):
    dx, dy, dz = offset
    for p in obj["polys"]:
        p["verts"] = [(x + dx, y + dy, z + dz) for x, y, z in p["verts"]]
        for x, y, z in p["verts"][:1]:
            if not all(-32768 <= c <= 32767 for c in (x, y, z)):
                raise ValueError("an object moved out of the room's range")


def turn(obj, quarters):
    """Turns an object by quarter turns about the vertical axis (positions
    and vertices both: no room object uses the stored rotation)."""
    def r(x, z):
        for _ in range(quarters % 4):
            x, z = -z, x
        return x, z
    x, z = r(obj["pos"][0], obj["pos"][2])
    obj["pos"] = (x, obj["pos"][1], z)
    for p in obj["polys"]:
        p["verts"] = [(lambda a: (a[0], y, a[1]))(r(vx, vz)) for vx, y, vz in p["verts"]]


def build(recipe, out_dir, disc, base_dir="."):
    zones = {}

    def zone(z):
        if z not in zones:
            zones[z] = ZoneSpace(disc, z)
        return zones[z]

    written = []
    for entry in recipe.get("rooms", []):
        z, r = parse_room(entry["room"])
        dst = zone(z)
        name, mpd = dst.room_file(r)
        objects = mpdgeom.parse(geometry(mpd))
        secs0 = sections(room_body(mpd))[0]
        coll = Collision(secs0[COLLISION], secs0[TILE_MAP]) if secs0[COLLISION] else None
        own = len(objects)
        for i in entry.get("clear", []):  # removed, and their collision undone
            if not 0 <= i < len(objects):
                raise ValueError("room %s has objects 0-%d (clear %d)" % (entry["room"], len(objects) - 1, i))
            if coll is not None and not coll.clear([objects[i]]):
                print("note: room %s: object %d made no floor or wall that could be cleared" % (entry["room"], i))
        for i in list(entry.get("remove", [])) + [i for i in entry.get("clear", []) if i not in entry.get("remove", [])]:
            if not 0 <= i < len(objects):
                raise ValueError("room %s has objects 0-%d (remove %d)" % (entry["room"], len(objects) - 1, i))
            # Folded to a point, not deleted: the room's texture animations
            # name polygons by their offset, which must not move.
            for p in objects[i]["polys"]:
                p["verts"] = [p["verts"][0]] * len(p["verts"])
        for add in entry.get("add", []):
            if "gltf" in add:
                new = gltfimport.build_objects(os.path.join(base_dir, add["gltf"]), dst, (0, 0, 0))
            else:
                sz, sr = parse_room(add["from"])
                src = zone(sz)
                src_objects = mpdgeom.parse(geometry(src.room_file(sr)[1]))
                new = []
                for i in add["objects"]:
                    if not 0 <= i < len(src_objects):
                        raise ValueError("room %s has objects 0-%d (object %d)"
                                         % (add["from"], len(src_objects) - 1, i))
                    obj = copy.deepcopy(src_objects[i])
                    if sz != z:
                        move_textures(obj["polys"], src, dst)
                    new.append(obj)
            if add.get("turn", 0) % 90:
                raise ValueError("turn is a multiple of 90 degrees")
            for obj in new:
                turn(obj, add.get("turn", 0) // 90)
            offset = list(add.get("offset", (0, 0, 0)))
            if "at" in add:  # their bottom centre goes there
                vs = [[a + b for a, b in zip(v, o["pos"])] for o in new for p in o["polys"] for v in p["verts"]]
                if vs:
                    centre = ((min(v[0] for v in vs) + max(v[0] for v in vs)) // 2, max(v[1] for v in vs),
                              (min(v[2] for v in vs) + max(v[2] for v in vs)) // 2)
                    offset = [a + o - c for a, o, c in zip(add["at"], offset, centre)]
            for obj in new:
                shift(obj, offset)
            objects += new
            mode = add.get("collision", "surface")
            if mode not in ("surface", "solid", "none"):
                raise ValueError('collision is "surface", "solid" or "none", not %r' % mode)
            if mode != "none" and coll is not None:
                if coll.add(new, mode):
                    print("note: room %s: part of an added piece is outside the room's floor map: "
                          "no collision there" % entry["room"])
        if "paint" in entry:
            if coll is None:
                raise ValueError("room %s has no walk map to paint" % entry["room"])
            coll.paint(entry["paint"].get("walls", []), entry["paint"].get("floors", []))
        if len(objects) > 255:
            raise ValueError("room %s would have %d objects (255 at most)" % (entry["room"], len(objects)))
        total = sum(len(o["polys"]) for o in objects)
        if total > PRIM_WARN:
            print("warning: room %s has %d polygons: the game may run out of drawing space" % (entry["room"], total))
        path = os.path.join(out_dir, "MAP", name)
        os.makedirs(os.path.dirname(path), exist_ok=True)
        if "chests" in entry:
            mpd = replace_sections(mpd, {CHESTS: edit_chests(sections(room_body(mpd))[0][CHESTS], entry["chests"],
                                                             entry["room"], disc)})
            if part(mpd, LOOT):
                mpd = replace_part(mpd, LOOT, edit_loot(part(mpd, LOOT), entry["chests"], disc, entry["room"]))
        if "doors" in entry:
            mpd = replace_sections(mpd, {DOORS: edit_doors(sections(room_body(mpd))[0][DOORS], entry["doors"], disc,
                                                           entry["room"])})
        if entry.get("scripts") or entry.get("triggers"):
            parts, tiles, notes = scripttool.edit_room(
                scripttool.room_parts(mpd), entry.get("scripts", []), entry.get("triggers", []),
                scripttool.load_table(), entry["room"], disc.has_media)
            for i, n in enumerate(mpdtool.PARTS):
                if parts[n] != part(mpd, i):
                    mpd = replace_part(mpd, i, parts[n])
            if tiles:
                if coll is None:
                    raise ValueError("room %s has no walk map: a \"step\" trigger cannot work there" % entry["room"])
                coll.mark_steps(tiles)
            for n in notes:
                print("note:", n)
        if "spawns" in entry:
            first = len(part(mpd, SPAWNS)) // 40
            lst = mpdtool.decode_list("spawns", edit_spawns(part(mpd, SPAWNS), entry["spawns"], z, zone, entry["room"]))
            enemies.place_copies(lst["entries"], first, enemies.scene_actors(disc, mpd), dst.enemies, entry["room"])
            mpd = replace_part(mpd, SPAWNS, mpdtool.encode_list("spawns", lst))
        geom = mpdgeom.encode(objects)
        old = geometry(mpd)
        delta = 64 * (len(objects) - own)
        for i in range(own):  # the room's own meshes all move by delta, no more
            if struct.unpack_from("<I", geom, 4 + 64 * i + 28)[0] != struct.unpack_from("<I", old, 4 + 64 * i + 28)[0] + delta:
                raise ValueError("room %s: its meshes did not keep their places" % entry["room"])
        effects = shift_effects(sections(room_body(mpd))[0][TEXTURE_EFFECTS], delta)
        new_secs = {GEOMETRY: geom, TEXTURE_EFFECTS: effects}
        if coll is not None and (coll.changed or coll.marked):
            new_secs[COLLISION], new_secs[TILE_MAP] = coll.encode()
        mpd = replace_sections(mpd, new_secs)
        before = dst.room_file(r)[1]
        if len(room_body(mpd)) > 0xFFFF:  # larger than any room of the game
            enemies.check_size(entry["room"], len(mpd) - len(before))
        spawns = mpdtool.decode_list("spawns", part(mpd, SPAWNS))["entries"]
        first = len(part(before, SPAWNS)) // 40
        if any(e["kind"] == "enemy" for e in spawns[first:]):
            enemies.check_room(disc, "%d/%d" % (z, r), spawns, dst.enemies, len(mpd) - len(before),
                               enemies.scene_actors(disc, mpd))
        open(path, "wb").write(mpd)
        written.append("MAP/" + name)
    for entry in recipe.get("events", []):
        n = entry["event"]
        if isinstance(n, bool) or not isinstance(n, int) or not 0 <= n < scripttool.EVENT_FILES:
            raise ValueError("no event file %r (0 to %d)" % (n, scripttool.EVENT_FILES - 1))
        name = "EVENT/%04d.EVT" % n
        if name in written:
            raise ValueError("event file %d is there twice" % n)
        data, notes = scripttool.edit_event_file(disc.read(*disc.folder("EVENT")["%04d.EVT" % n]),
                                                 entry.get("scripts", []), scripttool.load_table(), n, disc.has_media)
        for note in notes:
            print("note:", note)
        os.makedirs(os.path.join(out_dir, "EVENT"), exist_ok=True)
        open(os.path.join(out_dir, name), "wb").write(data)
        written.append(name)
    for zz in recipe.get("zones", []):
        if "music" in zz:
            space = zone(int(zz["zone"]))
            m = int(zz["music"])
            if not 0 <= m < 256:
                raise ValueError("music is a number 0-255 (0: none)")
            space.znd = space.znd[:24] + struct.pack("<I", m) + space.znd[28:]
            space.music_changed = True
    for z, space in sorted(zones.items()):
        more = len(space.enemies) - space.own_enemies
        if more > enemies.ADDED_KINDS:
            raise ValueError("zone %d: %d kinds of enemies from other zones (%d at most)" % (z, more, enemies.ADDED_KINDS))
        if more:
            space.znd = enemies.with_enemies(space.znd, space.enemies)
        if space.added or more or getattr(space, "music_changed", False):
            name = "ZONE%03d.ZND" % z
            os.makedirs(os.path.join(out_dir, "MAP"), exist_ok=True)
            open(os.path.join(out_dir, "MAP", name), "wb").write(add_tims(space.znd, space.added))
            written.append("MAP/%s (%d textures added%s%s)" % (
                name, len(space.added), ", %d enemies added" % more if more else "",
                ", music changed" if getattr(space, "music_changed", False) else ""))
    return written


def enemy_catalogue(disc):
    """Every kind of enemy a room can copy, where it is first found:
    [(zone, room, spawn, HP, name)]."""
    out, seen = [], set()
    for z in range(256):
        kinds = None
        for r, name in enumerate(zone_room_files(disc, z)):
            if name is None:
                continue
            kinds = kinds or enemies.zone_enemies(disc.read(*disc.map["ZONE%03d.ZND" % z]))
            for i, e in enumerate(mpdtool.decode_list("spawns", part(disc.read(*disc.map[name]), SPAWNS))["entries"]):
                if e["kind"] != "enemy" or e["slot"] or e["id"] >= len(kinds):
                    continue
                t = kinds[e["id"]][2]
                if t[:-4] not in seen:
                    seen.add(t[:-4])
                    out.append((z, r, i, struct.unpack_from("<H", t, 28)[0], enemies.enemy_name(t)))
    return out


def list_objects(disc, z, r):
    space = ZoneSpace.__new__(ZoneSpace)
    space.disc = disc
    space.znd = disc.read(*disc.map["ZONE%03d.ZND" % z])
    name, mpd = space.room_file(r)
    print("room %d/%d (MAP/%s)" % (z, r, name))
    for i, o in enumerate(mpdgeom.parse(geometry(mpd))):
        vs = [[a + b for a, b in zip(v, o["pos"])] for p in o["polys"] for v in p["verts"]]
        if not vs:
            print("%3d  empty" % i)
            continue
        lo = [min(v[k] for v in vs) for k in range(3)]
        hi = [max(v[k] for v in vs) for k in range(3)]
        print("%3d  %4d polygons  x %6d..%-6d y %6d..%-6d z %6d..%-6d flags %04x"
              % (i, len(o["polys"]), lo[0], hi[0], lo[1], hi[1], lo[2], hi[2], o["flags"]))


def main(argv):
    disc_path = os.path.join(os.path.dirname(os.path.abspath(__file__)), "../../disks/SLUS-01040.bin")
    if "--disc" in argv:
        i = argv.index("--disc")
        disc_path = argv[i + 1]
        del argv[i:i + 2]
    if len(argv) == 3 and argv[0] == "build":
        recipe = json.load(open(argv[1], encoding="utf-8"))
        for f in build(recipe, argv[2], mpdtool.Disc(disc_path), os.path.dirname(os.path.abspath(argv[1]))):
            print("wrote", f)
    elif len(argv) == 1 and argv[0] == "equipment":
        # one line per filled slot: slot zone room chest id
        for slot, z, r, i, sid in equipment_catalogue(mpdtool.Disc(disc_path)):
            print(slot, z, r, i, sid)
    elif len(argv) == 1 and argv[0] == "enemies":
        # one line per kind: zone room spawn HP name
        for e in enemy_catalogue(mpdtool.Disc(disc_path)):
            print(*e)
    elif len(argv) == 2 and argv[0] == "objects":
        list_objects(mpdtool.Disc(disc_path), *parse_room(argv[1]))
    else:
        print(__doc__)
        return 2
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main(sys.argv[1:]))
    except ValueError as x:  # what the recipe asks for cannot be built
        sys.exit("Not built: %s" % x)
