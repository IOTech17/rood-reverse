"""New 3D objects for rooms, from a glTF model with PNG textures.

Used by modbuild.py ("add": [{"gltf": "my_model.glb", ...}]). Each mesh of
the file becomes one room object; each material's base colour texture is
reduced to 15 colours plus transparency (the PS1's 4-bit textures) and
placed in free space of the zone's textures.

Units as mpdtool's export: 1.0 = one floor tile (128 game units), y up.
Texture coordinates must stay inside the picture (0..1): room polygons
cannot repeat a texture. Polygons larger than a room polygon may span
(about 8 tiles from their first corner) are split.
"""
import math
import os
import struct
import zlib

import mpdgeom

TILE = 128.0
MAX_TEXTURE = 256  # texels: one texture page


# --- PNG ---------------------------------------------------------------------

def read_png(data):
    """(width, height, [(r, g, b, a)] row by row) of an 8-bit PNG."""
    if data[:8] != b"\x89PNG\r\n\x1a\n":
        raise ValueError("not a PNG")
    pos, idat, palette, trns = 8, b"", None, b""
    while pos < len(data):
        ln, kind = struct.unpack_from(">I4s", data, pos)
        body = data[pos + 8:pos + 8 + ln]
        if kind == b"IHDR":
            w, h, depth, ctype, _, _, interlace = struct.unpack(">IIBBBBB", body)
        elif kind == b"PLTE":
            palette = [tuple(body[i:i + 3]) for i in range(0, len(body), 3)]
        elif kind == b"tRNS":
            trns = body
        elif kind == b"IDAT":
            idat += body
        pos += 12 + ln
    if depth != 8 or interlace:
        raise ValueError("PNG must be 8 bits per channel, not interlaced (save it again from an image editor)")
    channels = {0: 1, 2: 3, 3: 1, 4: 2, 6: 4}[ctype]
    raw = zlib.decompress(idat)
    stride = w * channels
    rows, prev, p = [], bytearray(stride), 0
    for _ in range(h):
        f, line = raw[p], bytearray(raw[p + 1:p + 1 + stride])
        p += 1 + stride
        for i in range(stride):
            a = line[i - channels] if i >= channels else 0
            b, c = prev[i], prev[i - channels] if i >= channels else 0
            if f == 1:
                line[i] = (line[i] + a) & 255
            elif f == 2:
                line[i] = (line[i] + b) & 255
            elif f == 3:
                line[i] = (line[i] + (a + b) // 2) & 255
            elif f == 4:
                pa, pb, pc = abs(b - c), abs(a - c), abs(a + b - 2 * c)
                line[i] = (line[i] + (a if pa <= pb and pa <= pc else b if pb <= pc else c)) & 255
        rows.append(line)
        prev = line
    px = []
    for line in rows:
        for x in range(w):
            q = line[x * channels:(x + 1) * channels]
            if ctype == 0:
                px.append((q[0], q[0], q[0], 255))
            elif ctype == 2:
                px.append((q[0], q[1], q[2], 255))
            elif ctype == 3:
                r, g, b = palette[q[0]]
                px.append((r, g, b, trns[q[0]] if q[0] < len(trns) else 255))
            elif ctype == 4:
                px.append((q[0], q[0], q[0], q[1]))
            else:
                px.append(tuple(q))
    return w, h, px


def resize(w, h, px, nw, nh):
    """Box-filtered resize (colour averaged over opaque texels)."""
    out = []
    for y in range(nh):
        y0, y1 = y * h // nh, max((y + 1) * h // nh, y * h // nh + 1)
        for x in range(nw):
            x0, x1 = x * w // nw, max((x + 1) * w // nw, x * w // nw + 1)
            acc, n, alpha = [0, 0, 0], 0, 0
            for yy in range(y0, y1):
                for xx in range(x0, x1):
                    r, g, b, a = px[yy * w + xx]
                    alpha += a
                    if a >= 128:
                        acc[0] += r
                        acc[1] += g
                        acc[2] += b
                        n += 1
            cells = (y1 - y0) * (x1 - x0)
            out.append((acc[0] // n, acc[1] // n, acc[2] // n, 255) if n and alpha * 2 >= cells * 255
                       else (0, 0, 0, 0))
    return out


# --- 15 colours + transparent ------------------------------------------------

def quantize(px, colours=15):
    """(palette of 16 PS1 words, [index per texel]): index 0 = transparent."""
    opaque = [p[:3] for p in px if p[3] >= 128]
    boxes = [opaque] if opaque else []
    while len(boxes) < colours:
        best = None
        for i, b in enumerate(boxes):
            if len(b) < 2:
                continue
            spread = max(max(c[k] for c in b) - min(c[k] for c in b) for k in range(3))
            if best is None or spread > best[0]:
                best = (spread, i)
        if best is None or best[0] == 0:
            break
        b = boxes.pop(best[1])
        k = max(range(3), key=lambda k: max(c[k] for c in b) - min(c[k] for c in b))
        b.sort(key=lambda c: c[k])
        boxes += [b[:len(b) // 2], b[len(b) // 2:]]
    centres = [tuple(sum(c[k] for c in b) // len(b) for k in range(3)) for b in boxes]
    words = [0]
    for r, g, b in centres:
        wv = (r >> 3) | ((g >> 3) << 5) | ((b >> 3) << 10)
        words.append(wv or 0x8000)  # 0 is transparent on the PS1: opaque black has the top bit
    words += [0] * (16 - len(words))
    index, cache = [], {}
    for p in px:
        if p[3] < 128:
            index.append(0)
            continue
        c = p[:3]
        if c not in cache:
            cache[c] = 1 + min(range(len(centres)),
                               key=lambda i: sum((c[k] - centres[i][k]) ** 2 for k in range(3)))
        index.append(cache[c])
    return words, index


def pack4(w, h, index):
    """4-bit texels, 4 per 16-bit word, row by row (w a multiple of 4)."""
    out = []
    for y in range(h):
        for x in range(0, w, 4):
            v = 0
            for k in range(4):
                v |= index[y * w + x + k] << (4 * k)
            out.append(v)
    return out


# --- glTF --------------------------------------------------------------------

def mat_mul(a, b):
    """4x4 column-major (glTF) product a * b."""
    return [sum(a[k * 4 + r] * b[c * 4 + k] for k in range(4)) for c in range(4) for r in range(4)]


def node_matrix(n):
    if "matrix" in n:
        return list(n["matrix"])
    tx, ty, tz = n.get("translation", (0, 0, 0))
    qx, qy, qz, qw = n.get("rotation", (0, 0, 0, 1))
    sx, sy, sz = n.get("scale", (1, 1, 1))
    r = [1 - 2 * (qy * qy + qz * qz), 2 * (qx * qy + qz * qw), 2 * (qx * qz - qy * qw),
         2 * (qx * qy - qz * qw), 1 - 2 * (qx * qx + qz * qz), 2 * (qy * qz + qx * qw),
         2 * (qx * qz + qy * qw), 2 * (qy * qz - qx * qw), 1 - 2 * (qx * qx + qy * qy)]
    return [r[0] * sx, r[1] * sx, r[2] * sx, 0, r[3] * sy, r[4] * sy, r[5] * sy, 0,
            r[6] * sz, r[7] * sz, r[8] * sz, 0, tx, ty, tz, 1]


def apply(m, v):
    x, y, z = v
    return (m[0] * x + m[4] * y + m[8] * z + m[12], m[1] * x + m[5] * y + m[9] * z + m[13],
            m[2] * x + m[6] * y + m[10] * z + m[14])


def mesh_nodes(g):
    """[(name, mesh index, world matrix)] of the default scene."""
    out = []

    def walk(i, parent):
        n = g["nodes"][i]
        m = mat_mul(parent, node_matrix(n))
        if "mesh" in n:
            out.append((n.get("name", "mesh %d" % n["mesh"]), n["mesh"], m))
        for c in n.get("children", []):
            walk(c, m)

    ident = [1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1]
    for i in g["scenes"][g.get("scene", 0)]["nodes"]:
        walk(i, ident)
    return out


def material_image(g, bins, path, mi):
    """(w, h, RGBA texels) of material mi's base colour texture, or None."""
    if mi is None:
        return None
    pbr = g["materials"][mi].get("pbrMetallicRoughness", {})
    tex = pbr.get("baseColorTexture")
    if tex is None:
        return None
    img = g["images"][g["textures"][tex["index"]]["source"]]
    if "bufferView" in img:
        v = g["bufferViews"][img["bufferView"]]
        data = bins[v.get("buffer", 0)][v.get("byteOffset", 0):v.get("byteOffset", 0) + v["byteLength"]]
    elif img["uri"].startswith("data:"):
        import base64
        data = base64.b64decode(img["uri"].split(",", 1)[1])
    else:
        data = open(os.path.join(os.path.dirname(path), img["uri"]), "rb").read()
    return read_png(data)


def triangles(g, bins, mesh, m):
    """[(material, [(pos, uv, colour)] x 3)] of a mesh, in game units."""
    out = []
    for prim in g["meshes"][mesh]["primitives"]:
        if prim.get("mode", 4) != 4:
            raise ValueError("only triangle meshes can be imported")
        at = prim["attributes"]
        pos = mpdgeom.read_accessor(g, bins, at["POSITION"])
        uv = mpdgeom.read_accessor(g, bins, at["TEXCOORD_0"]) if "TEXCOORD_0" in at else [(0, 0)] * len(pos)
        col = mpdgeom.read_accessor(g, bins, at["COLOR_0"]) if "COLOR_0" in at else None
        idx = [i[0] for i in mpdgeom.read_accessor(g, bins, prim["indices"])] if "indices" in prim \
            else list(range(len(pos)))
        for t in range(0, len(idx) - 2, 3):
            corners = []
            for i in idx[t:t + 3]:
                x, y, z = apply(m, pos[i])
                c = col[i] if col else (0.5, 0.5, 0.5)
                c = tuple(min(255, int(round(v * 256))) for v in c[:3])  # 0.5 = 128, the normal brightness
                corners.append(((x * TILE, -y * TILE, -z * TILE), uv[i][:2], c))
            out.append((prim.get("material"), corners))
    return out


def split(tri, limit):
    """Halves a triangle along its longest side until every side fits."""
    a, b, c = tri
    sides = [(a, b, c), (b, c, a), (c, a, b)]
    longest = max(sides, key=lambda s: max(abs(s[0][0][k] - s[1][0][k]) for k in range(3)))
    p, q, r = longest
    if max(abs(p[0][k] - q[0][k]) for k in range(3)) <= limit and \
            max(abs(p[0][k] - r[0][k]) for k in range(3)) <= limit and \
            max(abs(q[0][k] - r[0][k]) for k in range(3)) <= limit:
        return [tri]
    mid = (tuple((p[0][k] + q[0][k]) / 2 for k in range(3)),
           tuple((p[1][k] + q[1][k]) / 2 for k in range(2)),
           tuple((p[2][k] + q[2][k]) // 2 for k in range(3)))
    return split((p, mid, r), limit) + split((mid, q, r), limit)


def build_objects(path, space, offset):
    """Room objects (mpdgeom form) of a glTF file; textures go into space
    (a modbuild.ZoneSpace). offset: game units added to every vertex."""
    g, bins = mpdgeom.load_gltf(path)
    textures = {}
    objects = []
    for name, mesh, m in mesh_nodes(g):
        polys = []
        for mi, corners in triangles(g, bins, mesh, m):
            if mi not in textures:
                textures[mi] = place_texture(g, bins, path, mi, space)
            tex = textures[mi]
            double = mi is not None and g["materials"][mi].get("doubleSided", False)
            for tri in split(corners, 127 * 8 - 16):
                polys.append(make_poly(tri, tex, double, offset))
        # 0x40ff as most room objects: the low byte = seen from every side
        # (func_8009723C skips an object for view sectors whose bit is clear).
        objects.append({"flags": 0x40FF, "depth": 0, "pos": (0, 0, 0), "rot": (0, 0, 0),
                        "matrix": "00" * 32, "polys": polys, "name": name})
    return objects


def place_texture(g, bins, path, mi, space):
    """(tpage, clut, u0, v0, width, height) of a material's texture placed
    in the zone, or a plain grey 4x4 one."""
    img = material_image(g, bins, path, mi)
    if img is None:
        w, h, px = 4, 4, [(160, 160, 160, 255)] * 16
    else:
        w, h, px = img
    scale = 1.0
    while True:
        nw = max(4, min(MAX_TEXTURE, int(w * scale)) // 4 * 4)
        nh = max(1, min(MAX_TEXTURE, int(h * scale)))
        if space.find(nw // 4, nh) is not None:
            break
        if nw <= 4 and nh <= 4:
            raise ValueError("zone %d has no free texture space left" % space.zone)
        scale = min(scale, MAX_TEXTURE / max(w, h)) / 2
    if (nw, nh) != (w, h):
        if img is not None and scale < 1 and max(w, h) <= MAX_TEXTURE:
            print("note: %s's texture reduced from %dx%d to %dx%d to fit the zone's free space"
                  % (os.path.basename(path), w, h, nw, nh))
        px = resize(w, h, px, nw, nh)
    words, index = quantize(px)
    x, y = space.put_texels(nw // 4, nh, pack4(nw, nh, index))
    clut = space.take_palette(words)
    page = ((x // 64) & 15) | (((y // 256) & 1) << 4)
    return page, clut, (x & 63) * 4, y & 255, nw, nh


def make_poly(tri, tex, double, offset):
    page, clut, u0, v0, w, h = tex
    verts, uvs, cols = [], [], []
    for (x, y, z), (u, v), c in tri:
        verts.append(tuple(int(round(a + o)) for a, o in zip((x, y, z), offset)))
        u = min(max(u, 0.0), 1.0)
        v = min(max(v, 0.0), 1.0)
        uvs.append((u0 + min(w - 1, int(u * w)), v0 + min(h - 1, int(v * h))))
        cols.append(c)
    # Scale-8 objects store the other corners in steps of 8 from the first.
    x0 = verts[0]
    verts = [x0] + [tuple(b + int(round((a - b) / 8.0)) * 8 for a, b in zip(v, x0)) for v in verts[1:]]
    return {"quad": False, "kind": 0x34 | (1 if double else 0), "clut": clut,
            "tpage": (page - mpdgeom.LOAD_TPAGE) & 0xFFFF, "verts": verts, "uvs": uvs, "cols": cols}
