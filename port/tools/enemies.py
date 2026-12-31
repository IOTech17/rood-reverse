"""Enemies of other zones for modbuild.py, and what a room can hold.

A zone file (ZND) starts with 7 words (rooms, enemies and textures as offset
and length, then the music). Its enemy part (146C.c loadZndEnemies): a count,
that many model files (ZUD: LBA, size), that many 0x464-byte templates
(vs_CharInitData; its last word is its own index in both tables). A spawn's
"id" picks a template. A model number means the same model in every zone (all
455 ZUD files compared), so an enemy copied to another zone's table is the
one the game would load there.

What a room can hold (all checked before a room is written):
- actor slots 2-9 for enemies; models of two parts take a second one (+4)
  and must be in 2-5 (weapon models exist for slots 0-9 only and
  vs_battle_setActorFlags does not check). func_80089114 gives up on the
  rest of the list when no slot is free;
- texture places 0-11 (30DB0.c parseShp; enemies of one model share theirs,
  Ashley has 0-1) and 20 weapon textures (parseWep);
- memory: room_memory.json, for each room without its enemies: the largest
  free block (bytes) once it runs, the least one while it loads, and the
  actors [slot, model] its scenes had made. Measured on one early save by
  jumping into each room for 400 frames and reading the heap (port, 32-bit).
"""
import functools
import itertools
import json
import os
import struct

import scripttool

TEMPLATE = 0x464
ID_LIMIT = 127           # 0x7F is "no model"
TWO_PARTS = {26, 71, 79, 175}  # vs_main_actorExtraShp
ACTOR, ACTOR_TWO_PARTS, ACTOR_STATE = 11908, 15284, 1156  # Actor_dat, ActorExtraShp_dat, func_800E78F4_t
# The least memory left in one piece once a room of the game runs is 153152
# bytes (40/24): fights take effects and animations from it.
KEEP_FREE = 153000
KEEP_LOADING = 16384      # and while a room and its first scene load
ADDED_KINDS = 16         # new templates per zone: every room of the zone carries them


def zone_enemies(znd):
    """[(LBA, size, template)] of a zone file."""
    p = struct.unpack_from("<I", znd, 8)[0]
    n = struct.unpack_from("<I", znd, p)[0]
    t = p + 4 + n * 8
    return [struct.unpack_from("<II", znd, p + 4 + i * 8) + (znd[t + i * TEMPLATE:t + (i + 1) * TEMPLATE],)
            for i in range(n)]


def with_enemies(znd, enemies):
    """The zone file with this enemy list."""
    start, length, tims = struct.unpack_from("<III", znd, 8)
    if start + length != tims:
        raise ValueError("the zone file's enemies are not followed by its textures")
    body = struct.pack("<I", len(enemies)) + b"".join(struct.pack("<II", e[0], e[1]) for e in enemies) + \
        b"".join(e[2] for e in enemies)
    head = bytearray(znd[:start])
    struct.pack_into("<II", head, 12, len(body), start + len(body))
    return bytes(head) + body + znd[tims:]


def import_enemy(enemies, enemy):
    """The enemy's number in the list, added at its end unless it is there."""
    lba, size, template = enemy
    for i, e in enumerate(enemies):
        if e[0] == lba and e[2][:-4] == template[:-4]:
            return i
    if len(enemies) >= ID_LIMIT:
        raise ValueError("a zone can have %d kinds of enemies" % ID_LIMIT)
    enemies.append((lba, size, template[:-4] + struct.pack("<I", len(enemies))))
    return len(enemies) - 1


def enemy_name(template):
    """Its name in the game's characters (0-9, A-Z, a-z)."""
    text = template[4:28].split(b"\xE7")[0].replace(b"\xFA\x06", b"\x8F")
    letters = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz"
    return "".join(letters[c] if c < 62 else " " if c == 0x8F else "." for c in text)


def model_facts(shp):
    """(mesh and animation bytes, texture places) of a model (SHP)."""
    p = 12 + 0xE8
    mesh = struct.unpack_from("<I", shp, p)[0]
    p += 4 + mesh
    seq = struct.unpack_from("<I", shp, p + 4)[0]
    p += 8 + seq
    if struct.unpack_from("<I", shp, p)[0] == 4:
        return mesh + seq, 0  # uses another model's texture
    width, height = shp[p + 5] * 2, shp[p + 6] * 2
    return mesh + seq, 8 if width == 0x100 else max(height // 64, 1)


def shp_facts(disc, model):
    """model_facts of OBJ/xx.SHP (0x7F: no model)."""
    place = disc.folder("OBJ").get("%02X.SHP" % model)
    return model_facts(disc.read(*place)) if place else (0, 0)


def enemy_facts(disc, enemy):
    """What one enemy takes: its model, memory (its own, and what enemies of
    the same model share), texture places and weapon textures."""
    return _enemy_facts(disc, enemy[0], enemy[1], enemy[2][2])


@functools.lru_cache(maxsize=None)
def _enemy_facts(disc, lba, size, model):
    zud = disc.read(lba, size)
    h = struct.unpack_from("<12I", zud, 0)  # model, blade, shield, weapon effect, effect
    shared, places = model_facts(zud[h[2]:h[2] + h[3]])
    places = [places]
    if model in TWO_PARTS:  # the second part is the next model, from OBJ/xx.SHP
        more, texture = shp_facts(disc, model + 1)
        shared += more
        places.append(texture)
    weapons = []
    for off, ln in ((h[4], h[5]), (h[6], h[7])):
        if ln:
            p = off + 12
            p += 4 + struct.unpack_from("<I", zud, p)[0]
            weapons.append(2 if zud[p + 5] * 2 > 64 else 1)
    own = (ACTOR_TWO_PARTS if model in TWO_PARTS else ACTOR) + ACTOR_STATE + h[5] + h[7] + h[9] + h[11]
    return {"model": model, "own": own, "shared": shared, "places": places, "weapons": weapons}


@functools.lru_cache(maxsize=1)
def room_memory():
    with open(os.path.join(os.path.dirname(os.path.abspath(__file__)), "room_memory.json"), encoding="utf-8") as f:
        return json.load(f)


def check_size(label, grown):
    """Refuses a room file too large for the game's memory: while it loads,
    the file and its room part are there at once."""
    if label not in room_memory():
        raise ValueError("room %s: no more pieces fit (its free memory is not known)" % label)
    free, loading, _ = room_memory()[label]
    over = max(grown - (free - KEEP_FREE), 2 * grown - (loading - KEEP_LOADING))
    if over > 0:
        raise ValueError("room %s: its added pieces do not fit in the game's memory (%d KB too much)"
                         % (label, (over + 1023) // 1024))


def take_places(taken, n):
    """parseShp's search for n texture places; False when none are left."""
    if n == 0:
        return True
    if n == 8:
        starts = [4]
    elif n >= 3:
        starts = [i for i in range(4, 12) if i % 4 + n <= 4]
    else:
        starts = range(0, 12, n)
    for i in starts:
        if not any(p in taken for p in range(i, i + n)):
            taken.update(range(i, i + n))
            return True
    return False


def own_number(rest, others, moved):
    """The spawn's settings (hex, from byte 16) for a copy: bits 0-3 are the
    enemy's number in the room (another one than its original's), bits 9-13
    the number of the leader it follows (7CD68.c func_800E5998; 16: none) and
    bits 4-8 how it moves (3: after its leader). moved: to another room,
    where its leader is not."""
    b = bytearray.fromhex(rest)
    word = struct.unpack_from("<I", b, 0)[0]
    used = {int(o[1], 16) for o in others}
    word = word & ~15 | next((n for n in range(16) if n not in used), 15)
    if moved and word >> 9 & 31 != 16:
        word = word & ~(31 << 9 | 31 << 4) | 16 << 9
    struct.pack_into("<I", b, 0, word)
    return b.hex()


def conditions(e):
    """The spawn's tests (func_80089114) as [(what, test)]."""
    out = []
    value = e["statValue"]
    equal, most, least = (lambda v: lambda x: x == v), (lambda v: lambda x: x <= v), (lambda v: lambda x: x >= v)
    if e["flagTest"] in (1, 2, 3):  # the story's progress
        out.append((0x82, e["flagValue"], (equal, most, least)[e["flagTest"] - 1](e["flagValue"])))
    if e["statTest"] in (1, 2):  # Ashley's HP
        out.append(("HP", value & 0x3FF, (most, least)[e["statTest"] - 1](value & 0x3FF)))
    elif e["statTest"] in (3, 4, 5):
        out.append((value & 0x3FF, value >> 10, (equal, most, least)[e["statTest"] - 3](value >> 10)))
    scene = int(e["rest"][-2:], 16)
    if scene in (1, 2, 3):
        out.append(((1, 1, 2)[scene - 1], (0, 1, 1)[scene - 1], equal((0, 1, 1)[scene - 1])))
    return out


def present_together(spawns):
    """The sets of enemies (places in the list) that can be there at once:
    every combination of what their tests look at, reachable or not."""
    tests = {i: conditions(e) for i, e in enumerate(spawns) if e["kind"] == "enemy"}
    values = {}
    for t in tests.values():
        for what, v, _ in t:
            values.setdefault(what, {1} if what == "HP" else {0}).update(x for x in (v - 1, v, v + 1) if x >= (what == "HP"))
    count = 1
    for v in values.values():
        count *= len(v)
    if count > 100000:
        return {frozenset(tests)}
    names = list(values)
    out = set()
    for choice in itertools.product(*values.values()):
        now = dict(zip(names, choice))
        out.add(frozenset(i for i, t in tests.items() if all(ok(now[what]) for what, _, ok in t)))
    return {a for a in out if not any(a < b for b in out)}


SPAWN_ACTOR, QUEUE_EVENT = 0x20, 0xF7


def scene_actors(disc, mpd):
    """{slot: {models}} of the actors the room's scenes create (spawnActor), in
    its own scripts and in the event files (EVENT/nnnn.EVT) its triggers and
    scripts start. Scenes put them into their slot whether it is free or not."""
    table = scripttool.load_table()
    parts = scripttool.room_parts(mpd)
    data = parts["triggeredScripts"]
    offs = sorted(o for _, o in scripttool.events_of(data)) + [len(data)]
    events = [parts["entryScript"]] + [data[a:b] for a, b in zip(offs, offs[1:])]
    files = [e for _, e, _ in scripttool.decode_triggers(parts["trigger"]) if not e & 0x8000]
    seen, out = set(), {}
    while events or files:
        if not events:
            n = files.pop()
            place = disc.folder("EVENT").get("%04d.EVT" % n)
            if n in seen or place is None:
                continue
            seen.add(n)
            events.append(disc.read(*place))
        event = events.pop()
        if len(event) <= 16:
            continue
        for _, op, args in scripttool.decode_script(event[:scripttool.script_end(event, 0, len(event))], 16, table):
            if op == SPAWN_ACTOR:
                where, model = struct.unpack_from("<HH", args, 0)
                if where >> 12 == 1:  # a slot by its number
                    out.setdefault(where & 0x1F, set()).add(model)
            elif op == QUEUE_EVENT:
                files.append(struct.unpack_from("<H", args, 0)[0])
    return out


def slots_of(spawns, present, enemies, other, label):
    """The slots func_80089114 gives the enemies when these are present: one
    must be free even for an enemy that does not show, or the rest of the
    list is skipped. other: slots that are not theirs to take."""
    fixed = {e["slot"] for e in spawns if e["slot"] and e["slot"] < 16} | set(other)
    loaded = set()
    for i, e in enumerate(spawns):
        if e["kind"] != "enemy":
            continue
        two = e["id"] < len(enemies) and enemies[e["id"]][2][2] in TWO_PARTS
        s = e["slot"] or next((j for j in range(2, 10) if j not in fixed | loaded
                               and not (two and j + 4 in fixed | loaded)), None)
        if s is None:
            raise ValueError("room %s: no place for another enemy: the game has 8 for a room's enemies and "
                             "actors (large ones take two)" % label)
        if two and s > 5 and i in present:
            raise ValueError("room %s: a large enemy (of two parts) needs one of the first four places: put it "
                             "before the others" % label)
        if two:
            fixed.add(s + 4)
        if i in present:
            loaded.add(s)
    return fixed | loaded


def place_copies(spawns, first, scenes, enemies, label):
    """Gives the copies (from entry first on) slots of their own in a room
    whose scenes create actors: the game would hand them the scenes' slots."""
    copies = [e for e in spawns[first:] if e["kind"] == "enemy"]
    if not any(2 <= s < 14 for s in scenes) or not copies:
        return
    error = None
    for order in ((9, 8, 7, 6, 5, 4, 3, 2), (8, 7, 6, 5, 4, 3, 2, 9), (7, 6, 5, 4, 3, 2, 9, 8), (2, 3, 4, 5, 6, 7, 8, 9)):
        taken = set(scenes) | {e["slot"] for e in spawns if e["slot"] and not any(e is c for c in copies)}
        try:
            for e in sorted(copies, key=lambda e: enemies[e["id"]][2][2] not in TWO_PARTS):  # large ones first
                two = enemies[e["id"]][2][2] in TWO_PARTS
                e["slot"] = next((j for j in order if j not in taken and not (two and (j > 5 or j + 4 in taken))), None)
                if e["slot"] is None:
                    raise ValueError("room %s: no place for another enemy: the room's scenes need theirs" % label)
                taken |= {e["slot"], e["slot"] + 4} if two else {e["slot"]}
            for present in present_together(spawns):
                slots_of(spawns, present, enemies, scenes, label)
            return
        except ValueError as x:
            error = error or x
    raise error


def check_room(disc, label, spawns, enemies, grown, scenes=None):
    """Refuses a spawn list the room cannot hold, at any point of the story.
    grown: bytes the mod adds to the room's file; scenes: scene_actors()."""
    if label not in room_memory():
        raise ValueError("room %s: enemies cannot be added (its free memory is not known)" % label)
    if len(spawns) > 32:
        raise ValueError("room %s: %d enemies and objects (32 at most)" % (label, len(spawns)))
    for present in present_together(spawns):
        check_present(disc, label, spawns, present, enemies, grown, scenes or {})


def check_present(disc, label, spawns, present, enemies, grown, scenes):
    free, loading, measured = room_memory()[label]
    shp = {m: shp_facts(disc, m) for ms in [*scenes.values(), {m for _, m in measured}] for m in ms}
    # The actors met when the room was measured, and one per other slot of the
    # scenes (the largest): those of different scenes are not all there at once.
    scene = list(measured)
    for s, ms in sorted(scenes.items()):
        if s not in {a for a, _ in scene}:
            m = max(ms, key=lambda m: shp[m])
            scene.append((s, m))
            cost = ACTOR + (0 if m in {b for _, b in scene[:-1]} else shp[m][0])
            free, loading = free - cost, loading - cost
    known = {i: enemies[e["id"]] for i, e in enumerate(spawns) if e["kind"] == "enemy" and e["id"] < len(enemies)}
    slots_of(spawns, present, enemies, [s for s, _ in scene], label)
    facts = [enemy_facts(disc, known[i]) for i in sorted(present) if i in known]
    taken, models = {0, 1}, set()
    for _, model in measured:
        if model not in models:
            take_places(taken, shp[model][1])
        models.add(model)
    need = grown + ADDED_KINDS * (8 + TEMPLATE)
    for f in facts:
        need += f["own"]
        if f["model"] not in models:
            need += f["shared"]
            if not all([take_places(taken, n) for n in f["places"]]):
                raise ValueError("room %s: too many different kinds of enemies: their textures do not fit "
                                 "(use more of the same kind)" % label)
        models.add(f["model"])
    # The other scene actors come later; the game has one more place for a
    # model that finds none (parseShp's fallback, shared with the effects).
    late = {m for _, m in scene[len(measured):]} - models
    if sum(not take_places(taken, shp[m][1]) for m in sorted(late)) > 1:
        raise ValueError("room %s: too many different kinds of enemies: the textures of the actors of the room's "
                         "scenes do not fit (use more of the same kind)" % label)
    weapons = {0, 1, 2, 3}  # Ashley's
    for w in (w for f in facts for w in f["weapons"]):
        at = next((i for i in range(0, 20, w) if not any(p in weapons for p in range(i, i + w))), None)
        if at is None:
            raise ValueError("room %s: too many armed enemies: their weapons' textures do not fit" % label)
        weapons.update(range(at, at + w))
    over = need - min(free - KEEP_FREE, loading - KEEP_LOADING)
    if over > 0:
        raise ValueError("room %s: its enemies do not fit in the game's memory (%d KB too much)"
                         % (label, (over + 1023) // 1024))
