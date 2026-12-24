"""Workshop combinations, as the game computes them (MENUC 168.c
combineBlades, combineShields, combineArmor): the result's id, category,
material, STR/INT/AGI, DP and damage type from the SYD tables of the disc
(build/data/MENU/BLADE.SYD, SHIELD.SYD, ARMOR.SYD, extracted by `make`; game
data, read at run time) and the material modifiers (src/SLUS_010.40/main.c
vs_main_materialModifiers). Class and affinity points are not modelled.

Inputs are the bot state's entries:
  blade  [index, id, category, material, assembled, STR, INT, AGI, maxDp, maxPp, type, DP, PP]
  armor  [index, id, category, limb, STR, INT, material, DP, maxDp]
  shield [index, id, equipped, STR, INT, material, DP, maxDp]
Results are dicts with the same meaning (str, int, agi, dp, max_dp, ...).
"""
import os
import struct

ROOT = os.path.normpath(os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", ".."))
SYD_DIR = os.path.join(ROOT, "build", "data", "MENU")
# Materials: 1 Wood 2 Leather 3 Bronze 4 Iron 5 Hagane 6 Silver 7 Damascus.
MATERIAL_STATS = {0: (0, 0, 0), 1: (1, 6, 0), 2: (0, 5, 0), 3: (2, 1, -2), 4: (4, 1, -2),
                  5: (6, 2, -1), 6: (3, 1, -1), 7: (8, 3, -1)}
# MENUC 168.c workshopMaterials: materials a workshop works, by workshop id.
WORKSHOP_MATERIALS = (0, 0xE, 0x18, 0x38, 0xC0, 0x3E, 0xFE)


def _s8(b):
    return b - 256 if b > 127 else b


class Syd:
    def __init__(self, name):
        with open(os.path.join(SYD_DIR, name), "rb") as f:
            self.data = f.read()
        self.comb, self.mat, self.init = struct.unpack_from("<3I", self.data, 0)

    def byte(self, base, i):
        return self.data[base + i]


_cache = {}


def _syd(name):
    if name not in _cache:
        _cache[name] = Syd(name)
    return _cache[name]


def available():
    return all(os.path.exists(os.path.join(SYD_DIR, n)) for n in ("BLADE.SYD", "SHIELD.SYD", "ARMOR.SYD"))


def works(workshop, material):
    """Can this workshop (state "workshop") combine items of this material?"""
    return 0 < workshop < len(WORKSHOP_MATERIALS) and (WORKSHOP_MATERIALS[workshop] >> material) & 1


def combine_blades(a, b):
    """combineBlades(first = a, second = b)."""
    syd = _syd("BLADE.SYD")
    material = syd.byte(syd.mat, (a[3] - 3) * 500 + a[2] * 50 + (b[3] - 3) * 10 + b[2])
    rid = syd.byte(syd.comb, a[1] * 96 + b[1])
    info = syd.init + rid * 16
    m = MATERIAL_STATS.get(material, (0, 0, 0))
    return {"id": rid, "category": syd.data[info + 2], "damage_type": syd.data[info + 3] & 3,
            "material": material,
            "str": _s8(syd.data[info + 8]) + m[0], "int": _s8(syd.data[info + 9]) + m[1],
            "agi": _s8(syd.data[info + 10]) + m[2],
            "max_dp": (a[8] + b[8]) >> 1, "dp": (a[8] + b[8]) >> 1,
            "max_pp": (a[9] + b[9]) >> 1, "pp": (a[12] + b[12]) >> 1}


def _armor_like(syd, sub, material):
    info = syd.init + sub * 8  # ArmorInfo: subId, wepId, category, gemSlots, STR, INT, AGI, _
    m = MATERIAL_STATS.get(material, (0, 0, 0))
    return {"id": sub + 126, "category": syd.data[info + 2], "material": material,
            "str": _s8(syd.data[info + 4]) + m[0], "int": _s8(syd.data[info + 5]) + m[1],
            "agi": _s8(syd.data[info + 6]) + m[2]}


def combine_shields(a, b):
    """combineShields(first = a, second = b); subId = id - 126."""
    syd = _syd("SHIELD.SYD")
    material = syd.byte(syd.mat, a[5] * 8 + b[5])
    sub = syd.byte(syd.comb, (a[1] - 126) * 17 + (b[1] - 126))
    r = _armor_like(syd, sub, material)
    r["max_dp"] = r["dp"] = (a[7] + b[7]) // 2
    return r


def combine_armor(a, b):
    """combineArmor(first = a, second = b); subId = id - 126."""
    syd = _syd("ARMOR.SYD")
    material = syd.byte(syd.mat, a[6] * 128 + (a[2] - 2) * 32 + b[6] * 4 + (b[2] - 2))
    sub = syd.byte(syd.comb, (a[1] - 126 - 16) * 65 + (b[1] - 126 - 16))
    r = _armor_like(syd, sub, material)
    r["max_dp"] = r["dp"] = (a[8] + b[8]) // 2
    return r
