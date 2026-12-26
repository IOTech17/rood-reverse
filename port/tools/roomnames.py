"""Room names as the map screen shows them, read from the game's SMALL/*.ARM
files (MENU5 4D8.c, vs_battle_initSceneAndGetRoomNames): an int room count,
per room {int visited, u32 data size, short zone, short map}, each room's
map data, then per room {char name[32] (game text), short prev, next}.
The ARM map numbers are the bot's room numbers + 1 (44/0 = Keane's Crafts).
Needs the game's files in data/SMALL (not in git): without them, no names."""

import glob
import os
import struct

ARM_GLOB = os.path.join(os.path.dirname(os.path.abspath(__file__)), "../../data/SMALL/SCEN*.ARM")
_names = None


def text(b):
    """Game text to ASCII (bot_state.c game_text)."""
    out, j = [], 0
    while j < len(b):
        c = b[j]
        if c == 0xE7:
            break
        if c >= 0xF0:  # a control code and its byte: a spacing
            out.append(" ")
            j += 2
            continue
        out.append(chr(48 + c) if c < 10 else chr(55 + c) if c < 36 else chr(61 + c) if c < 62
                   else " " if c == 0x8F else "'" if c == 0x96 else "-" if c == 0xA7 else "?")
        j += 1
    return "".join(out).strip()


def load():
    names = {}
    for path in sorted(glob.glob(ARM_GLOB)):
        d = open(path, "rb").read()
        n = struct.unpack_from("<i", d, 0)[0]
        if not 0 < n < 256 or 4 + 48 * n > len(d):
            continue
        rooms = [struct.unpack_from("<iIhh", d, 4 + 12 * i) for i in range(n)]
        off = 4 + 12 * n + sum(r[1] for r in rooms)
        if off + 36 * n > len(d):
            continue
        for i, r in enumerate(rooms):
            name = text(d[off + 36 * i:off + 36 * i + 32])
            # (SCEN018's names use other codes: mostly '?', left out)
            if name and name.count("?") * 3 < len(name):
                names.setdefault((r[2], r[3] - 1), name)
    return names


def name(zone, room):
    """The room's name, or "" when unknown."""
    global _names
    if _names is None:
        _names = load()
    return _names.get((zone, room), "")


if __name__ == "__main__":
    import sys
    for (z, r), n in sorted(load().items()):
        if len(sys.argv) < 2 or str(z) in sys.argv[1:]:
            print("%d/%d %s" % (z, r, n))
