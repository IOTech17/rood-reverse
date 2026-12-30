"""Room geometry (the geometry section of a MAP/MAPnnn.MPD) to glTF and back.

Used by mpdtool.py. The section (src/BATTLE/BATTLE.PRG/2EA3C.h) is a count,
64-byte objects (GeometryObject: flags, depth offset, position, rotation,
mesh offset, a matrix the game fills in), then each object's mesh: triangle
and quad counts, 32-byte MpdTriangle and 40-byte MpdQuad. A polygon's first
vertex is three shorts; the others are signed bytes times the object's
vertex scale (8, or 1 with flag 0x800).

glTF layout (opens in Blender: File > Import > glTF 2.0):
- one node per object, named "object NN", its position as the node's
  translation; flags, depth offset and the stored matrix bytes in the node's
  extras (Blender: Object properties > Custom Properties);
- one material per texture page + palette + polygon type, named
  "tp0011 cl38b0 t34" (quads: "... t3c quad"), with a PNG of that texture
  page in that palette (palettes and pages decoded from the zone file);
- quads as two triangles (0 1 2, 1 3 2), kept in their own materials;
- COLOR_0 = the polygon's PS1 vertex colours (128 = normal brightness);
- units: 1.0 = one floor tile (128 game units); y up.
Every polygon has its own vertices, so build() gets each one back exactly.
Export Blender's edits with "Custom Properties" and vertex colours on.
"""
import base64
import json
import os
import struct

TILE = 128.0
TRI, QUAD = 32, 40


# --- decoding ----------------------------------------------------------------

def parse(sec):
    count = struct.unpack_from("<i", sec, 0)[0]
    objects = []
    for i in range(count):
        o = 4 + i * 64
        flags, depth = struct.unpack_from("<Hh", sec, o)
        pos = struct.unpack_from("<3i", sec, o + 4)
        rot = struct.unpack_from("<3i", sec, o + 16)
        mesh = struct.unpack_from("<I", sec, o + 28)[0]
        tc, qc = struct.unpack_from("<II", sec, mesh)
        scale = 1 if flags & 0x800 else 8
        polys = []
        p = mesh + 8
        for n, size in ((tc, TRI), (qc, QUAD)):
            for _ in range(n):
                polys.append(poly(sec[p:p + size], scale))
                p += size
        objects.append({"flags": flags, "depth": depth, "pos": pos, "rot": rot,
                        "matrix": sec[o + 32:o + 64].hex(), "polys": polys})
    return objects


def poly(b, scale):
    x0, y0, z0 = struct.unpack_from("<3h", b, 0)
    d = struct.unpack_from("<6b", b, 6)
    verts = [(x0, y0, z0), (x0 + d[0] * scale, y0 + d[1] * scale, z0 + d[2] * scale),
             (x0 + d[3] * scale, y0 + d[4] * scale, z0 + d[5] * scale)]
    cols = [tuple(b[12:15]), tuple(b[16:19]), tuple(b[20:23])]
    kind = b[15]
    uvs = [(b[24], b[25]), (b[28], b[29]), (b[19], b[23])]
    clut, tpage = struct.unpack_from("<H", b, 26)[0], struct.unpack_from("<H", b, 30)[0]
    if len(b) == QUAD:
        d3 = struct.unpack_from("<3b", b, 32)
        verts.append((x0 + d3[0] * scale, y0 + d3[1] * scale, z0 + d3[2] * scale))
        uvs.append((b[35], b[39]))
        cols.append(tuple(b[36:39]))
    return {"quad": len(b) == QUAD, "kind": kind, "clut": clut, "tpage": tpage,
            "verts": verts, "uvs": uvs, "cols": cols}


def encode_poly(p, scale, where):
    x0, y0, z0 = p["verts"][0]
    deltas = []
    for v in p["verts"][1:]:
        for a, b in zip(v, (x0, y0, z0)):
            q, r = divmod(a - b, scale)
            if r or not -128 <= q <= 127:
                raise ValueError("%s: a vertex is %d units from the polygon's first one; this object "
                                 "allows %d steps of %d (-128..127)" % (where, a - b, 256, scale))
            deltas.append(q)
    for v in (x0, y0, z0):
        if not -32768 <= v <= 32767:
            raise ValueError("%s: vertex outside the room's range (+-32767)" % where)
    c, uv = p["cols"], p["uvs"]
    out = bytearray(struct.pack("<3h6b", x0, y0, z0, *deltas[:6]))
    out += bytes(c[0]) + bytes([p["kind"]]) + bytes(c[1]) + bytes([uv[2][0]]) + bytes(c[2]) + bytes([uv[2][1]])
    out += bytes(uv[0]) + struct.pack("<H", p["clut"]) + bytes(uv[1]) + struct.pack("<H", p["tpage"])
    if p["quad"]:
        out += struct.pack("<3b", *deltas[6:9]) + bytes([uv[3][0]]) + bytes(c[3]) + bytes([uv[3][1]])
    return bytes(out)


def encode(objects):
    head = struct.pack("<i", len(objects))
    meshes = []
    pos = 4 + 64 * len(objects)
    for i, o in enumerate(objects):
        scale = 1 if o["flags"] & 0x800 else 8
        tris = [p for p in o["polys"] if not p["quad"]]
        quads = [p for p in o["polys"] if p["quad"]]
        body = struct.pack("<II", len(tris), len(quads))
        for j, p in enumerate(tris + quads):
            body += encode_poly(p, scale, "object %d polygon %d" % (i, j))
        head += struct.pack("<Hh3i3iI", o["flags"], o["depth"], *o["pos"], *o["rot"], pos)
        head += bytes.fromhex(o["matrix"])
        meshes.append(body)
        pos += len(body)
    return head + b"".join(meshes)


# --- textures ------------------------------------------------------------------

def zone_vram(znd):
    """VRAM (1024x512 16-bit words) as loadZndTims (146C.c) fills it: pages at
    x - 320, y + 256; palettes (x >= 768, rows 224-227) where they are."""
    vram = [None] * (1024 * 512)
    tim_off = struct.unpack_from("<I", znd, 16)[0]
    p = tim_off + 16
    count = struct.unpack_from("<I", znd, p)[0]
    p += 4
    for _ in range(count):
        size = struct.unpack_from("<I", znd, p)[0]
        t = p + 4
        _, flag, blen, x, y, w, h = struct.unpack_from("<IIIHHHH", znd, t)
        if flag & 7 == 2:
            if x < 768:
                x, y = x - 320, y + 256
            px = struct.unpack_from("<%dH" % (w * h), znd, t + 20)
            for row in range(h):
                if 0 <= y + row < 512:
                    vram[(y + row) * 1024 + x:(y + row) * 1024 + x + w] = px[row * w:(row + 1) * w]
        p += 4 + size
    return vram


LOAD_TPAGE = 11  # loadMpdRoomSection adds 11 to each polygon's tpage (func_8008B390)


def page_image(vram, tpage, clut):
    """RGBA bytes of the 256x256 texture page of a polygon's tpage (as stored
    in the file) seen through palette clut."""
    tpage += LOAD_TPAGE
    px, py, depth = (tpage & 15) * 64, ((tpage >> 4) & 1) * 256, (tpage >> 7) & 3
    cx, cy = (clut & 63) * 16, (clut >> 6) & 511
    out = bytearray(256 * 256 * 4)

    def word(x, y):
        if 0 <= x < 1024 and 0 <= y < 512:
            return vram[y * 1024 + x]
        return None

    for v in range(256):
        for u in range(256):
            if depth == 0:
                w = word(px + u // 4, py + v)
                w = None if w is None else word(cx + ((w >> ((u & 3) * 4)) & 15), cy)
            elif depth == 1:
                w = word(px + u // 2, py + v)
                w = None if w is None else word(cx + ((w >> ((u & 1) * 8)) & 255), cy)
            else:
                w = word(px + u, py + v)
            o = (v * 256 + u) * 4
            if w is None or w == 0:
                continue  # never loaded, or PS1 transparent black
            out[o:o + 4] = bytes(((w & 31) << 3, ((w >> 5) & 31) << 3, ((w >> 10) & 31) << 3, 255))
    return bytes(out)


def write_png(path, rgba, w=256, h=256):
    import zlib
    raw = b"".join(b"\0" + rgba[y * w * 4:(y + 1) * w * 4] for y in range(h))

    def chunk(t, d):
        return struct.pack(">I", len(d)) + t + d + struct.pack(">I", zlib.crc32(t + d) & 0xFFFFFFFF)
    with open(path, "wb") as f:
        f.write(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 6, 0, 0, 0))
                + chunk(b"IDAT", zlib.compress(raw, 6)) + chunk(b"IEND", b""))


# --- glTF -----------------------------------------------------------------------

def material_name(p):
    return "tp%04x cl%04x t%02x%s" % (p["tpage"], p["clut"], p["kind"], " quad" if p["quad"] else "")


def parse_material(name):
    f = name.split()
    return {"tpage": int(f[0][2:], 16), "clut": int(f[1][2:], 16), "kind": int(f[2][1:], 16),
            "quad": len(f) > 3 and f[3].startswith("quad")}


def to_gltf(objects, out_dir, base, vram=None):
    """Writes base.gltf + base.bin (+ textures/*.png when vram is given)."""
    buf = bytearray()
    views, accessors, meshes, nodes = [], [], [], []
    materials, mat_index, images = [], {}, {}

    def add(data, target, comp, typ, count, normalized=False, minmax=None):
        while len(buf) % 4:
            buf.append(0)
        views.append({"buffer": 0, "byteOffset": len(buf), "byteLength": len(data), "target": target})
        buf.extend(data)
        a = {"bufferView": len(views) - 1, "componentType": comp, "count": count, "type": typ}
        if normalized:
            a["normalized"] = True
        if minmax:
            a["min"], a["max"] = minmax
        accessors.append(a)
        return len(accessors) - 1

    for i, o in enumerate(objects):
        # One primitive per run of polygons with the same material, so the
        # file's polygon order (the game's draw order) comes back as it was.
        groups = []
        for p in o["polys"]:
            name = material_name(p)
            if groups and groups[-1][0] == name:
                groups[-1][1].append(p)
            else:
                groups.append((name, [p]))
        prims = []
        for name, polys in groups:
            if name not in mat_index:
                mat_index[name] = len(materials)
                m = {"name": name, "pbrMetallicRoughness": {"metallicFactor": 0.0, "roughnessFactor": 1.0},
                     "doubleSided": bool(polys[0]["kind"] & 1), "alphaMode": "MASK"}
                if vram is not None:
                    key = (polys[0]["tpage"] & 0x19F, polys[0]["clut"])
                    if key not in images:
                        images[key] = len(images)
                        os.makedirs(os.path.join(out_dir, "textures"), exist_ok=True)
                        write_png(os.path.join(out_dir, "textures", "tp%04x-cl%04x.png" % key),
                                  page_image(vram, *key))
                    m["pbrMetallicRoughness"]["baseColorTexture"] = {"index": images[key]}
                materials.append(m)
            pos, uv, col, idx = [], [], [], []
            for p in polys:
                b = len(pos) // 3
                for v in p["verts"]:
                    pos += [v[0] / TILE, -v[1] / TILE, -v[2] / TILE]
                for t in p["uvs"]:
                    uv += [t[0] / 256.0, t[1] / 256.0]
                for c in p["cols"]:
                    col += [c[0], c[1], c[2], 255]
                idx += [b, b + 1, b + 2] + ([b + 1, b + 3, b + 2] if p["quad"] else [])
            n = len(pos) // 3
            lo = [min(pos[k::3]) for k in range(3)]
            hi = [max(pos[k::3]) for k in range(3)]
            prims.append({"attributes": {
                "POSITION": add(struct.pack("<%df" % len(pos), *pos), 34962, 5126, "VEC3", n, minmax=(lo, hi)),
                "TEXCOORD_0": add(struct.pack("<%df" % len(uv), *uv), 34962, 5126, "VEC2", n),
                "COLOR_0": add(bytes(col), 34962, 5121, "VEC4", n, normalized=True)},
                "indices": add(struct.pack("<%dI" % len(idx), *idx), 34963, 5125, "SCALAR", len(idx)),
                "material": mat_index[name]})
        node = {"name": "object %02d" % i,
                "translation": [o["pos"][0] / TILE, -o["pos"][1] / TILE, -o["pos"][2] / TILE],
                "extras": {"psx_flags": o["flags"], "psx_depth": o["depth"], "psx_rot": list(o["rot"]),
                           "psx_matrix": o["matrix"]}}
        if prims:
            node["mesh"] = len(meshes)
            meshes.append({"name": "object %02d" % i, "primitives": prims})
        nodes.append(node)

    g = {"asset": {"version": "2.0", "generator": "rood-reverse mpdtool"},
         "scene": 0, "scenes": [{"name": base, "nodes": list(range(len(nodes)))}],
         "nodes": nodes, "meshes": meshes, "materials": materials,
         "buffers": [{"uri": base + ".bin", "byteLength": len(buf)}],
         "bufferViews": views, "accessors": accessors}
    if images:
        order = sorted(images, key=images.get)
        g["images"] = [{"uri": "textures/tp%04x-cl%04x.png" % k} for k in order]
        g["samplers"] = [{"magFilter": 9728, "minFilter": 9728}]
        g["textures"] = [{"source": i, "sampler": 0} for i in range(len(order))]
    with open(os.path.join(out_dir, base + ".bin"), "wb") as f:
        f.write(buf)
    with open(os.path.join(out_dir, base + ".gltf"), "w") as f:
        json.dump(g, f, indent=1)


def read_accessor(g, bins, a):
    acc = g["accessors"][a]
    view = g["bufferViews"][acc["bufferView"]]
    data = bins[view.get("buffer", 0)]
    comps = {"SCALAR": 1, "VEC2": 2, "VEC3": 3, "VEC4": 4}[acc["type"]]
    fmt = {5126: "f", 5125: "I", 5123: "H", 5121: "B"}[acc["componentType"]]
    size = struct.calcsize(fmt)
    stride = view.get("byteStride", size * comps)
    start = view.get("byteOffset", 0) + acc.get("byteOffset", 0)
    out = []
    for k in range(acc["count"]):
        v = struct.unpack_from("<%d%s" % (comps, fmt), data, start + k * stride)
        if acc.get("normalized"):
            v = tuple(x / (255.0 if fmt == "B" else 65535.0) for x in v)
        out.append(v)
    return out


def load_gltf(path):
    """Reads a .gltf (with its .bin) or a .glb."""
    raw = open(path, "rb").read()
    if raw[:4] == b"glTF":
        jl = struct.unpack_from("<I", raw, 12)[0]
        g = json.loads(raw[20:20 + jl])
        bl = struct.unpack_from("<I", raw, 20 + jl)[0]
        bins = [raw[28 + jl:28 + jl + bl]]
    else:
        g = json.loads(raw)
        bins = []
        for b in g["buffers"]:
            uri = b["uri"]
            if uri.startswith("data:"):
                bins.append(base64.b64decode(uri.split(",", 1)[1]))
            else:
                bins.append(open(os.path.join(os.path.dirname(path), uri), "rb").read())
    return g, bins


def from_gltf(path):
    """The geometry objects of a glTF written by to_gltf (or edited in Blender)."""
    g, bins = load_gltf(path)
    nodes = g["nodes"]
    roots = g["scenes"][g.get("scene", 0)]["nodes"]
    objects = []
    for ni in roots:
        n = nodes[ni]
        ex = n.get("extras", {})
        t = n.get("translation", [0, 0, 0])
        o = {"flags": int(ex.get("psx_flags", 0x4200)), "depth": int(ex.get("psx_depth", 0)),
             "pos": (round(t[0] * TILE), round(-t[1] * TILE), round(-t[2] * TILE)),
             "rot": tuple(int(r) for r in ex.get("psx_rot", (0, 0, 0))),
             "matrix": ex.get("psx_matrix", "00" * 32), "polys": []}
        if "mesh" in n:
            for prim in g["meshes"][n["mesh"]]["primitives"]:
                mat = parse_material(g["materials"][prim["material"]]["name"])
                at = prim["attributes"]
                pos = read_accessor(g, bins, at["POSITION"])
                uv = read_accessor(g, bins, at["TEXCOORD_0"])
                col = read_accessor(g, bins, at["COLOR_0"]) if "COLOR_0" in at else [(0.5, 0.5, 0.5, 1)] * len(pos)
                idx = [i[0] for i in read_accessor(g, bins, prim["indices"])]

                def vert(k):
                    return ((round(pos[k][0] * TILE), round(-pos[k][1] * TILE), round(-pos[k][2] * TILE)),
                            (round(uv[k][0] * 256), round(uv[k][1] * 256)),
                            tuple(round(c * 255) for c in col[k][:3]))
                tris = [[vert(k) for k in idx[j:j + 3]] for j in range(0, len(idx), 3)]
                j = 0
                while j < len(tris):
                    a = tris[j]
                    if mat["quad"] and j + 1 < len(tris) and tris[j + 1][0] == a[1] and tris[j + 1][2] == a[2]:
                        vs = a + [tris[j + 1][1]]
                        j += 2
                        quad = True
                    else:
                        vs = a
                        j += 1
                        quad = False
                    kind = mat["kind"] if quad or not mat["quad"] else mat["kind"] - 8  # GT4 -> GT3 code
                    o["polys"].append({"quad": quad, "kind": kind, "clut": mat["clut"], "tpage": mat["tpage"],
                                       "verts": [v[0] for v in vs], "uvs": [v[1] for v in vs],
                                       "cols": [v[2] for v in vs]})
        # The game draws triangles first, then quads, each in file order.
        o["polys"].sort(key=lambda p: p["quad"])
        objects.append(o)
    return objects
