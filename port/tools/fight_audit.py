#!/usr/bin/env python3
"""Per enemy type, what happened in a bot run (port or emulator).

Reads OUT/states.jsonl from bot.py --record and prints, for every enemy
type id (state "actors": [slot, id, ...]):
  - fights it took part in and how many of it died,
  - hits it landed on Ashley (an HP drop while the chain state's acting
    actor, chain[6], is its slot), their damage, and the action effect ids
    seen at those hits (D_800F5230.effectId: 0 = a plain attack, other ids
    = techniques / special attacks / spells),
  - actions: its actions that started resolving (chain[6] = its slot),
    hit or miss;
  - FLAG "NEVER ATTACKED" when it was in fights for a while with no action
    ("attacked, never hit" when it acted but no HP drop was credited); no hit
    was credited to it: an enemy that cannot attack is a port bug to
    check (compare the same run in the emulator).
HP drops credited to slot 0 or with no acting actor are listed apart
(traps, status damage, falls).

usage: fight_audit.py OUT [--min-frames N] [--json]
"""
import argparse
import json
import os
import sys
from collections import defaultdict


def audit(path, min_frames):
    types = defaultdict(lambda: {"fights": 0, "killed": 0, "actions": 0, "hits": 0, "damage": 0,
                                 "effects": defaultdict(int), "frames_engaged": 0,
                                 "zones": set(), "max_hp": 0})
    other = []
    prev_hp = None
    alive = {}          # slot -> (type id, hp) while the slot holds an enemy
    seen_in_fight = set()
    in_fight = False
    prev_src = None     # chain[6] of the previous frame
    with open(path) as f:
        for line in f:
            try:
                s = json.loads(line)
            except ValueError:
                continue
            frame = s.get("frame")
            ids = {a[0]: a[1] for a in s.get("actors", [])}
            enemies = {e[0]: e for e in s.get("enemies", [])}
            room = s.get("room")
            fight_now = s.get("ui") in (2, 12) or bool(s.get("chain"))
            if fight_now and not in_fight:
                seen_in_fight = set()
            in_fight = fight_now
            for slot, e in enemies.items():
                tid = ids.get(slot)
                if tid is None:
                    continue
                t = types[tid]
                t["max_hp"] = max(t["max_hp"], e[2])
                if room:
                    t["zones"].add("%d/%d" % tuple(room))
                if fight_now:
                    t["frames_engaged"] += 1
                    if (slot, tid) not in seen_in_fight:
                        seen_in_fight.add((slot, tid))
                        t["fights"] += 1
                if e[1] <= 0 and alive.get(slot, (None, 1))[1] > 0:
                    t["killed"] += 1
                alive[slot] = (tid, e[1])
            for slot in list(alive):
                if slot not in enemies:
                    del alive[slot]
            c = s.get("chain")
            src = c[6] if c and len(c) > 6 and c[1] else None  # an action resolving
            if src and src != prev_src and src in enemies and ids.get(src) is not None:
                types[ids[src]]["actions"] += 1
            prev_src = src
            hp = s.get("hp")
            if hp and prev_hp is not None and hp[0] < prev_hp:
                c = s.get("chain")
                src = c[6] if c and len(c) > 6 else None
                dmg = prev_hp - hp[0]
                tid = ids.get(src) if src else None
                if tid is not None and src in enemies:
                    t = types[tid]
                    t["hits"] += 1
                    t["damage"] += dmg
                    t["effects"][s.get("effect")] += 1
                elif dmg > 1:  # 1-HP drops: poison ticks etc.
                    other.append((frame, dmg, src, s.get("effect"), room))
            if hp:
                prev_hp = hp[0]
    rows = []
    for tid, t in sorted(types.items()):
        flag = ""
        if t["actions"] == 0 and t["frames_engaged"] >= min_frames:
            flag = "NEVER ATTACKED"
        elif t["hits"] == 0 and t["frames_engaged"] >= min_frames:
            flag = "attacked, never hit"
        rows.append({"type": tid, "max_hp": t["max_hp"], "fights": t["fights"],
                     "killed": t["killed"], "actions": t["actions"], "hits": t["hits"], "damage": t["damage"],
                     "effects": dict(t["effects"]), "frames_engaged": t["frames_engaged"],
                     "zones": sorted(t["zones"]), "flag": flag})
    return rows, other


def main():
    p = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    p.add_argument("out", help="bot output directory (with states.jsonl)")
    p.add_argument("--min-frames", type=int, default=600,
                   help="flag a type that fought this many frames without a hit")
    p.add_argument("--json", action="store_true")
    a = p.parse_args()
    rows, other = audit(os.path.join(a.out, "states.jsonl"), a.min_frames)
    if a.json:
        json.dump({"types": rows, "other": other}, sys.stdout)
        return
    print("type maxHP fights killed actions hits damage effects(id:n) engaged zones  flag")
    for r in rows:
        eff = " ".join("%s:%d" % (k, v) for k, v in sorted(r["effects"].items(), key=str))
        print("%4d %5d %6d %6d %7d %4d %6d  %-20s %6d  %s  %s" % (
            r["type"], r["max_hp"], r["fights"], r["killed"], r["actions"], r["hits"],
            r["damage"], eff,
            r["frames_engaged"], ",".join(r["zones"][:4]), r["flag"]))
    if other:
        print("HP drops without an enemy attacker (frame, damage, actor, effect, room):")
        for o in other[:20]:
            print("  %s" % (o,))


if __name__ == "__main__":
    main()
