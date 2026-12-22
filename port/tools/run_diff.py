#!/usr/bin/env python3
"""Finds where two recorded bot runs (bot.py --record) stop matching: the
port and the emulator from the same memory card, for instance. The runs are
aligned on the first frame where both are in a given room (loading time
differs), then compared frame by frame on what the game reports (position,
HP, enemies, actors, UI state, items, flags).

    port/tools/run_diff.py A/states.jsonl B/states.jsonl ZONE ROOM [KEYS]

KEYS (comma separated) limits the comparison, e.g. pos,enemies.
"""
import json
import sys

MAX_SHIFT = 120      # frames of loading-time difference tolerated
RESYNC_FRAMES = 20   # frames that must match after a shift
DEFAULT_KEYS = ["pos", "hp", "mp", "enemies", "ui", "event", "drawn", "items", "actors"]


def load(path, room):
    frames, start = [], None
    for line in open(path):
        s = json.loads(line)
        if start is None:
            if s.get("room") == room and "pos" in s:
                start = s["frame"]
            else:
                continue
        frames.append(s)
    return frames


def main():
    a_path, b_path, zone, room = sys.argv[1], sys.argv[2], int(sys.argv[3]), int(sys.argv[4])
    keys = sys.argv[5].split(",") if len(sys.argv) > 5 else DEFAULT_KEYS
    a, b = load(a_path, [zone, room]), load(b_path, [zone, room])
    if not a or not b:
        sys.exit("a run never enters zone %d room %d" % (zone, room))
    print("aligned: A frame %d = B frame %d" % (a[0]["frame"], b[0]["frame"]))
    same = lambda i, j: all(a[i].get(k) == b[j].get(k) for k in keys)
    i = j = 0
    while i < len(a) and j < len(b):
        if same(i, j):
            i, j = i + 1, j + 1
            continue
        # Loading times differ: look for a nearby offset where the runs
        # agree again for a while.
        found = None
        for d in sorted(range(-MAX_SHIFT, MAX_SHIFT + 1), key=abs):
            if d and all(i + t < len(a) and 0 <= j + d + t < len(b) and same(i + t, j + d + t)
                         for t in range(RESYNC_FRAMES)):
                found = d
                break
        if found is not None:
            print("A frame %d: B %+d frames (timing)" % (a[i]["frame"], found))
            j += found
            continue
        x, y = a[i], b[j]
        diff = [k for k in keys if x.get(k) != y.get(k)]
        print("first difference at A frame %d / B frame %d (%s):" % (x["frame"], y["frame"],
                                                                      ", ".join(diff)))
        for k in diff:
            print("  %s\n    A %s\n    B %s" % (k, x.get(k), y.get(k)))
        print("  buttons sent the frame before: A %s B %s" % (a[i - 1].get("sent") if i else None,
                                                             b[j - 1].get("sent") if j else None))
        return
    print("no difference over %d frames" % min(len(a), len(b)))

if __name__ == "__main__":
    main()
