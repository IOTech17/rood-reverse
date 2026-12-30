#!/usr/bin/env python3
"""Room scripts and event triggers of Vagrant Story rooms, decoded.

    scripttool.py dump ZONE/ROOM [--disc DISC.bin]   a room's triggers and scripts
    scripttool.py verify [--disc DISC.bin]           decode every room; report problems
    scripttool.py json ZONE/ROOM [--mod DIR]         the same as JSON; with --mod, the mod's
                                                     room file if it has one
    scripttool.py lines ZONE/ROOM [--mod DIR]        the same, one line per item (the editor):
        T kinds script evt         a trigger (script -1: an EVT file)
        K id name|args             its conditions (args hex, "-" for none)
        S label                    a script
        C offset op name args      its commands (op -1: not a command)

The command set comes from the decompilation (src/BATTLE/BATTLE.PRG/
4DEA8.c: opcodeLengths, normalOpcodeTable), so this file holds no game
data. A room file (MPD) has three event parts (146C.c loadMpd ->
4DEA8.c loadMpdEventSections):
- trigger: 16 u16 offsets (0xFFFF ends), each to a trigger: a kind mask
  (EventTrigger: 1 map load, 2 step, 4 interact, 8 defeat, 0x10 timer,
  0x20 idle), an event id (bit 15: one of the room's triggered scripts,
  else an EVT file), then conditions up to 0xFF (requestEvent);
- entryScript: an event run when the room loads;
- triggeredScripts: s16 offsets to up to 16 events.
An event (initEvent) has offsets at +2 (strings), +4 (text box shapes),
+6 (vibration), and its script at +0x10.
"""

import os
import re
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import mpdtool  # noqa: E402

SOURCE = os.path.join(HERE, "..", "..", "src", "BATTLE", "BATTLE.PRG", "4DEA8.c")

TRIGGER_KINDS = [(1, "room loads"), (2, "steps on"), (4, "interacts"), (8, "defeat"), (0x10, "timer"),
                 (0x20, "idle")]
# requestEvent conditions: id -> (bytes with the id, name)
CONDITIONS = {1: (3, "player on tile"), 2: (5, "player in rectangle"), 3: (4, "flag vs value"),
              4: (3, "actor exists"), 5: (4, "actor role count"), 6: (5, "interact with actor"),
              7: (5, "actor HP percent"), 8: (3, "interact facing tile"), 9: (1, "player stopped"),
              10: (5, "item owned"), 11: (6, "condition 11"), 12: (5, "condition 12"),
              13: (5, "actor on tile"), 14: (7, "actor in rectangle"), 15: (4, "flag vs flag"),
              16: (3, "condition 16"), 0xFE: (1, "not")}


def load_table(source=SOURCE):
    """[(length, name)] for the 256 commands; length 0 = not a command."""
    text = open(source, encoding="utf-8").read()
    m = re.search(r"u_char opcodeLengths\[\] = \{([^}]*)\}", text)
    lengths = [int(v, 0) for v in m.group(1).replace("\n", " ").split(",") if v.strip()]
    m = re.search(r"normalOpcodeTable\[\]\)\(u_char\*, short\) = \{([^}]*)\}", text)
    names = [v.strip() for v in m.group(1).replace("\n", " ").split(",") if v.strip()]
    out = []
    for i in range(256):
        n = names[i] if i < len(names) else "vs_battle_script_invalidOpcode"
        n = re.sub(r"^vs_battle_script_(?:[0-9A-F]{2}_)?", "", n)
        out.append((lengths[i] if i < len(lengths) else 0, n))
    return out


def decode_script(data, start, table):
    """[(offset, opcode, argument bytes)] from start to the end of data;
    stops at a byte that is no command (returned as opcode None)."""
    out = []
    p = start
    while p < len(data):
        op = data[p]
        n = table[op][0]
        if n == 0 or p + n > len(data):
            out.append((p, None, bytes(data[p:])))
            break
        out.append((p, op, bytes(data[p + 1:p + n])))
        p += n
    return out


def decode_triggers(data):
    """[(kind mask, event id, [(condition id, argument bytes)])]."""
    out = []
    if len(data) < 2:
        return out
    for i in range(16):
        if 2 * i + 2 > len(data):
            break
        off = struct.unpack_from("<H", data, 2 * i)[0]
        if off == 0xFFFF or off + 3 > len(data):
            break
        kind = data[off]
        event = struct.unpack_from("<H", data, off + 1)[0]
        p = off + 3
        conds = []
        while p < len(data) and data[p] != 0xFF:
            c = data[p]
            if c not in CONDITIONS:
                conds.append((c, None))
                break
            n = CONDITIONS[c][0]
            conds.append((c, bytes(data[p + 1:p + n])))
            p += n
        out.append((kind, event, conds))
    return out


def events_of(data):
    """The triggered scripts part: [(index, offset)] of its events."""
    out = []
    if len(data) < 2:
        return out
    first = len(data)
    i = 0
    while 2 * i + 2 <= min(first, 32):
        off = struct.unpack_from("<h", data, 2 * i)[0]
        if off <= 0 or off >= len(data):
            break
        first = min(first, off)
        out.append((i, off))
        i += 1
    return out


def script_end(data, at, end):
    """Where the script of the event at offset at stops: the first of its
    strings, text box shapes and vibration parts (offsets at +2, +4, +6)
    that comes after +0x10, else the end of the event."""
    stop = end
    for k in (2, 4, 6):
        if at + k + 2 <= end:
            off = struct.unpack_from("<H", data, at + k)[0]
            if 0x10 < off and at + off < stop:
                stop = at + off
    return stop


def room_parts(mpd):
    parts = mpdtool.parse(mpd)
    get = {}
    for name, (_, off, ln) in zip(mpdtool.PARTS, parts):
        get[name] = mpd[off:off + ln]
    return get


def trim_padding(cmds):
    """Drop the zero bytes that pad a script after its last command."""
    j = len(cmds)
    while j and cmds[j - 1][1] == 0:
        j -= 1
    return cmds[:j]


def room_blobs(parts):
    """[(label, data, event offset, event end)] of a room's events."""
    blobs = []
    if parts["entryScript"]:
        blobs.append(("Entry script", parts["entryScript"], 0, len(parts["entryScript"])))
    ts = parts["triggeredScripts"]
    evs = events_of(ts)
    for k, (i, off) in enumerate(evs):
        blobs.append(("Triggered script %d" % i, ts, off, evs[k + 1][1] if k + 1 < len(evs) else len(ts)))
    return blobs


def room_json(mpd, table):
    import json
    parts = room_parts(mpd)
    out = {"triggers": [], "scripts": []}
    for kind, event, conds in decode_triggers(parts["trigger"]):
        out["triggers"].append({
            "kinds": kind, "when": kind_text(kind),
            "script": (event & 0xF) if event & 0x8000 else -1, "evt": -1 if event & 0x8000 else event,
            "conditions": [{"id": c, "name": CONDITIONS.get(c, (0, "unknown %02x" % c))[1],
                            "args": list(a) if a is not None else None} for c, a in conds]})
    for label, data, at, end in room_blobs(parts):
        cmds = trim_padding(decode_script(data[:script_end(data, at, end)], at + 0x10, table))
        out["scripts"].append({"label": label, "commands": [
            [p - at, -1 if op is None else op, "??" if op is None else table[op][1], args.hex()] for p, op, args in cmds]})
    return json.dumps(out)


def room_lines(mpd, table):
    parts = room_parts(mpd)
    out = []
    for kind, event, conds in decode_triggers(parts["trigger"]):
        out.append("T %d %d %d" % (kind, (event & 0xF) if event & 0x8000 else -1, -1 if event & 0x8000 else event))
        for c, a in conds:
            out.append("K %d %s|%s" % (c, CONDITIONS.get(c, (0, "unknown %02x" % c))[1],
                                       a.hex() if a else "-"))
    for label, data, at, end in room_blobs(parts):
        out.append("S " + label)
        for p, op, args in trim_padding(decode_script(data[:script_end(data, at, end)], at + 0x10, table)):
            out.append("C %d %d %s %s" % (p - at, -1 if op is None else op, "??" if op is None else table[op][1],
                                          args.hex() or "-"))
    return "\n".join(out)


def kind_text(mask):
    return ", ".join(n for b, n in TRIGGER_KINDS if mask & b) or "none"


def dump(disc, z, r, table):
    sys.path.insert(0, HERE)
    import modbuild
    name = modbuild.zone_room_files(disc, z)[r]
    parts = room_parts(disc.read(*disc.map[name]))
    print("room %d/%d (%s)" % (z, r, name))
    for i, (kind, event, conds) in enumerate(decode_triggers(parts["trigger"])):
        target = "triggered script %d" % (event & 0xF) if event & 0x8000 else "EVT file %d" % event
        print("trigger %d: when %s -> %s" % (i, kind_text(kind), target))
        for c, args in conds:
            print("    if %s %s" % (CONDITIONS.get(c, (0, "unknown %02x" % c))[1], args.hex(" ") if args else ""))
    for label, data, at, end in room_blobs(parts):
        print("%s:" % label)
        for p, op, args in trim_padding(decode_script(data[:script_end(data, at, end)], at + 0x10, table)):
            if op is None:
                print("  %04x  ?? %s" % (p - at, args[:16].hex(" ")))
            else:
                print("  %04x  %02X %-28s %s" % (p - at, op, table[op][1], args.hex(" ")))


def verify(disc, table):
    import modbuild
    rooms = scripts = commands = bad = 0
    unknown = {}
    for z in range(256):
        for r, name in enumerate(modbuild.zone_room_files(disc, z)):
            if name is None:
                continue
            try:
                parts = room_parts(disc.read(*disc.map[name]))
            except (ValueError, struct.error):
                continue
            rooms += 1
            for kind, event, conds in decode_triggers(parts["trigger"]):
                for c, args in conds:
                    if args is None:
                        bad += 1
                        print("room %d/%d: unknown trigger condition %02x" % (z, r, c))
            blobs = []
            if parts["entryScript"]:
                blobs.append((parts["entryScript"], 0, len(parts["entryScript"])))
            ts = parts["triggeredScripts"]
            evs = events_of(ts)
            for k, (i, off) in enumerate(evs):
                blobs.append((ts, off, evs[k + 1][1] if k + 1 < len(evs) else len(ts)))
            for data, at, end in blobs:
                scripts += 1
                cmds = decode_script(data[:script_end(data, at, end)], at + 0x10, table)
                commands += len(cmds)
                for p, op, args in cmds:
                    if op is None:
                        bad += 1
                        unknown[data[p]] = unknown.get(data[p], 0) + 1
                    elif table[op][1] == "invalidOpcode":
                        unknown[op] = unknown.get(op, 0) + 1
    print("%d rooms, %d scripts, %d commands; %d stops at a byte that is no command" % (rooms, scripts, commands, bad))
    if unknown:
        print("commands with no handler name / no length:",
              ", ".join("%02X x%d" % kv for kv in sorted(unknown.items())))
    return bad


def write_table(out, table):
    with open(out, "w") as f:
        f.write("/* Generated by port/tools/scripttool.py table from 4DEA8.c: {length, name}. */\n")
        for n, name in table:
            f.write('{ %d, "%s" },\n' % (n, name))


def main(argv):
    disc_path = "disks/SLUS-01040.bin"
    if "--disc" in argv:
        i = argv.index("--disc")
        disc_path = argv[i + 1]
        argv = argv[:i] + argv[i + 2:]
    mod_dir = None
    if "--mod" in argv:
        i = argv.index("--mod")
        mod_dir = argv[i + 1]
        argv = argv[:i] + argv[i + 2:]
    table = load_table()
    if len(argv) == 2 and argv[0] == "dump":
        z, r = (int(v) for v in argv[1].split("/"))
        dump(mpdtool.Disc(disc_path), z, r, table)
    elif len(argv) == 2 and argv[0] in ("json", "lines"):
        import modbuild
        z, r = (int(v) for v in argv[1].split("/"))
        disc = mpdtool.Disc(disc_path)
        name = modbuild.zone_room_files(disc, z)[r]
        path = os.path.join(mod_dir, name) if mod_dir else None
        mpd = open(path, "rb").read() if path and os.path.exists(path) else disc.read(*disc.map[name])
        print(room_json(mpd, table) if argv[0] == "json" else room_lines(mpd, table))
    elif len(argv) == 1 and argv[0] == "verify":
        return 1 if verify(mpdtool.Disc(disc_path), table) else 0
    elif len(argv) == 2 and argv[0] == "table":
        write_table(argv[1], table)
    else:
        print(__doc__)
        return 2
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
