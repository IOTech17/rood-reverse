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
  put with their bottom centre at that point (plus "offset" if given). Objects from
  another zone bring their textures: the tool copies the texels and
  palettes they use into free space of this zone's textures and adds them
  to its zone file (MAP/ZONEnnn.ZND).
Copied objects are only seen: they have no collision yet.
"""
import copy
import json
import os
import struct
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import mpdgeom  # noqa: E402
import mpdtool  # noqa: E402
import gltfimport  # noqa: E402

GEOMETRY = mpdtool.SECTIONS.index("geometry")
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
    if len(body) > 0xFFFF:
        raise ValueError("the room section would be %d bytes; its length field holds 65535" % len(body))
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
            struct.pack_into("<I", header, i * 8 + 4, (old & 0xFFFF0000) | len(data))
        else:
            struct.pack_into("<i", header, i * 8 + 4, len(data))
        out += data
        pos = off + ln
    out += mpd[pos:]
    out[:48] = header
    return bytes(out)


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
        own = len(objects)
        for i in entry.get("remove", []):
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
        if len(objects) > 255:
            raise ValueError("room %s would have %d objects (255 at most)" % (entry["room"], len(objects)))
        total = sum(len(o["polys"]) for o in objects)
        if total > PRIM_WARN:
            print("warning: room %s has %d polygons: the game may run out of drawing space" % (entry["room"], total))
        path = os.path.join(out_dir, "MAP", name)
        os.makedirs(os.path.dirname(path), exist_ok=True)
        geom = mpdgeom.encode(objects)
        old = geometry(mpd)
        delta = 64 * (len(objects) - own)
        for i in range(own):  # the room's own meshes all move by delta, no more
            if struct.unpack_from("<I", geom, 4 + 64 * i + 28)[0] != struct.unpack_from("<I", old, 4 + 64 * i + 28)[0] + delta:
                raise ValueError("room %s: its meshes did not keep their places" % entry["room"])
        effects = shift_effects(sections(room_body(mpd))[0][TEXTURE_EFFECTS], delta)
        open(path, "wb").write(replace_sections(mpd, {GEOMETRY: geom, TEXTURE_EFFECTS: effects}))
        written.append("MAP/" + name)
    for z, space in sorted(zones.items()):
        if space.added:
            name = "ZONE%03d.ZND" % z
            open(os.path.join(out_dir, "MAP", name), "wb").write(add_tims(space.znd, space.added))
            written.append("MAP/%s (%d textures added)" % (name, len(space.added)))
    return written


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
        recipe = json.load(open(argv[1]))
        for f in build(recipe, argv[2], mpdtool.Disc(disc_path), os.path.dirname(os.path.abspath(argv[1]))):
            print("wrote", f)
    elif len(argv) == 2 and argv[0] == "objects":
        list_objects(mpdtool.Disc(disc_path), *parse_room(argv[1]))
    else:
        print(__doc__)
        return 2
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
