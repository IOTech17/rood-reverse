#!/usr/bin/env python3
"""Prints one room of a recorded bot run (bot.py --record): the floor height
of each tile, the doors (D, with where they lead), crates (C), blocked
tiles (#) and how many frames Ashley spent on each tile, plus his last
positions and the buttons the bot sent.

    port/tools/room_view.py build-pc/qa/RUN/states.jsonl ZONE ROOM [FROM [TO]]
"""
import collections
import json
import sys

BUTTONS = {1 << 12: "U", 1 << 13: "R", 1 << 14: "D", 1 << 15: "L", 1 << 5: "O", 1 << 6: "X",
           1 << 7: "S", 1 << 4: "T"}


def height(v):
    h = v & 0x7FFF
    return h - 0x8000 if h >= 0x4000 else h


def main():
    path, zone, room = sys.argv[1], int(sys.argv[2]), int(sys.argv[3])
    first = int(sys.argv[4]) if len(sys.argv) > 4 else 0
    last = int(sys.argv[5]) if len(sys.argv) > 5 else 1 << 40
    mp, doors, actors = None, [], []
    time_on = collections.Counter()
    trail = []
    for line in open(path):
        s = json.loads(line)
        if s.get("room") != [zone, room]:
            continue
        if "map" in s:
            mp = s["map"]  # the last map wins (the first may be the old room's)
        doors, actors = s.get("doors", doors), s.get("actors", actors)
        if "pos" in s and first <= s["frame"] <= last:
            t = (s["pos"][0] // 128, s["pos"][2] // 128)
            time_on[t] += 1
            sent = "".join(n for b, n in BUTTONS.items() if s.get("sent", 0) & b)
            trail.append((s["frame"], tuple(s["pos"]), sent, s.get("ui"), s.get("drawn")))
    if mp is None:
        sys.exit("no map for zone %d room %d" % (zone, room))
    w, h = mp["w"], mp["h"]
    door_at = {(d[0], d[1]): "D>%d/%d" % (d[3], d[4]) for d in doors}
    crate_at = {(a[4], a[5]): "C%d" % a[9] for a in actors if a[9] is not None and a[9] >= 0}
    print("zone %d room %d: %dx%d, doors %s" % (zone, room, w, h, doors))
    print("actors: %s" % actors)
    print("     " + "".join("%10d" % x for x in range(w)))
    for z in range(h):
        cells = []
        for x in range(w):
            i = z * w + x
            mark = door_at.get((x, z)) or crate_at.get((x, z)) or ""
            blocked = mp["tiles"][i * 2] == "5"
            hv = mp.get("heights", [0] * (w * h))[i]
            txt = ("#" if blocked else "") + str(height(hv))
            if time_on[(x, z)]:
                txt += "*%d" % time_on[(x, z)]
            cells.append("%10s" % ((mark + " " if mark else "") + txt)[-10:])
        print("%4d " % z + "".join(cells))
    print("last positions:")
    for f, p, sent, ui, drawn in trail[-40::4]:
        print("  %d pos %s tile %s sent %s ui %s drawn %s" % (f, p, (p[0] // 128, p[2] // 128), sent,
                                                              ui, drawn))


if __name__ == "__main__":
    main()
