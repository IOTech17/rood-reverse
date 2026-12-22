#!/usr/bin/env python3
"""Lists the story flag changes (vs_main_stateFlags) of a recorded bot run,
with the room they happened in, or compares two runs (for instance the
port and the emulator: bot.py --record, then --emu --record).

    port/tools/flag_diff.py RUN/states.jsonl [OTHER/states.jsonl]

With two runs it prints each run's changes side by side by order of
appearance, marking the first change that differs.
"""
import json
import sys


def changes(path):
    """[(frame, room, flag, old, new)] in order."""
    out, last, room = [], None, None
    for line in open(path):
        s = json.loads(line)
        room = s.get("room", room)
        if "flags" not in s:
            continue
        f = bytes.fromhex(s["flags"])
        if last is not None:
            for i, (a, b) in enumerate(zip(last, f)):
                if a != b:
                    out.append((s["frame"], room, i, a, b))
        last = f
    return out


def main():
    runs = [changes(p) for p in sys.argv[1:3]]
    if len(runs) == 1:
        for c in runs[0]:
            print("%6d room %-8s flag 0x%03x: %d -> %d" % (c[0], c[1], c[2], c[3], c[4]))
        return
    a, b = runs
    diverged = False
    for i in range(max(len(a), len(b))):
        x = a[i] if i < len(a) else None
        y = b[i] if i < len(b) else None
        same = x and y and x[1:] == y[1:]
        mark = "  " if same else "!!"
        if not same and not diverged:
            mark, diverged = "<<", True
        fmt = lambda c: "%6d %-8s 0x%03x %3d->%-3d" % (c[0], c[1], c[2], c[3], c[4]) if c else ""
        print("%s %-36s %s" % (mark, fmt(x), fmt(y)))


if __name__ == "__main__":
    main()
