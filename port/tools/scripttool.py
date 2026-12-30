#!/usr/bin/env python3
"""Room scripts and event triggers of Vagrant Story rooms, decoded.

    scripttool.py dump ZONE/ROOM [--disc DISC.bin]   a room's triggers and scripts
    scripttool.py verify [--disc DISC.bin]           decode every room; report problems (also
                                                     its texts and editable settings)
    scripttool.py json ZONE/ROOM [--mod DIR]         the same as JSON; with --mod, the mod's
                                                     room file if it has one
    scripttool.py lines ZONE/ROOM [--mod DIR]        the same, one line per item (the editor):
        T kinds script evt         a trigger (script -1: an EVT file)
        K id name|args             its conditions (args hex, "-" for none)
        S label                    a script
        C offset op name args      its commands (op -1: not a command)
        E name group               an editable command: its name in recipes
        F key value min max label  its settings
        X index text               the script's texts (JSON strings)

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
+6 (vibration), and its script at +0x10. The strings are a u16 table (offsets
in halfwords from the table; the first is also their count), then the texts
in the game's character set, each ended by 0xE7.

Recipes change settings and texts (edit_event_parts; modbuild.py
"scripts"). A command keeps its length and place, so "at" is always its
offset in the game's own script.
"""

import json
import os
import re
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.join(HERE, "..", ".."))
import mpdtool  # noqa: E402
from tools.etc import vsString  # noqa: E402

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

# --- editable settings --------------------------------------------------------
#
# Command -> (name in recipes, group, settings). The names are fixed here, not
# taken from the decompilation, so a rename there never breaks a shared mod.
# A setting: (key, byte (1 = the first after the command), type, min, max,
# label); type u8, s8, u16, or (shift, bits) for a part of a byte. What the
# bytes mean: the comment above each command in 4DEA8.c.

_ACTOR = ("actor", 1, "u16", 0, 65535, "Actor")
_GROUP = ("group", 1, "u8", 0, 5, "Group (1 general, 2 rain, 3 loaded file)")
_BLEND = "Blend frames"
_BANK = "Animation set (0 own, 1 event, 2 own from 100)"


def _anim(at, frame=None):
    out = [_ACTOR, ("animation", 3, "u8", 0, 255, "Animation"), ("bank", at, (6, 2), 0, 3, _BANK),
           ("blend", at, (0, 6), 0, 63, _BLEND)]
    if frame:
        out.insert(2, ("frame", frame, "u8", 0, 255, "Start at frame"))
    return out


def _slot(last, at=1):
    return ("slot", at, "u8", 0, last, "Slot")


_VOL = "Volume (0-127)"
_PAN = "Left/right (128 centre)"
EDITABLE = {
    0x10: ("textBox", "text", [("x", 4, "u8", 0, 255, "Left (2 pixels each, 16 = edge)"),
                               ("y", 5, "u8", 0, 255, "Top (pixels, 32 = edge)"),
                               ("width", 6, "u8", 0, 26, "Width (12 pixels each)"),
                               ("height", 7, "u8", 0, 16, "Lines")]),
    0x13: ("textBoxNearActor", "text", [("width", 6, "u8", 0, 26, "Width (12 pixels each)"),
                                        ("height", 7, "u8", 0, 16, "Lines")]),
    0x22: ("playAnimation", "animation", _anim(5)),
    0x32: ("queueAnimation", "animation", _anim(5)),
    0x35: ("playAnimationFromFrame", "animation", _anim(6, 4)),
    0x36: ("queueAnimationFromFrame", "animation", _anim(6, 4)),
    0x37: ("setMoveAnimation", "animation", [_ACTOR, ("bank", 3, "u8", 0, 3, _BANK),
                                             ("animation", 4, "u8", 0, 255, "Animation (255 default)")]),
    0x24: ("setActorSound", "sound", [_ACTOR, ("mode", 3, "u8", 0, 2, "Mode (0 normal, 1 these values, 2 mute)"),
                                      ("pan", 4, "u8", 0, 255, _PAN), ("volume", 5, "u8", 0, 127, _VOL),
                                      ("frames", 6, "u8", 0, 255, "Over frames")]),
    0x54: ("playWeaponSound", "sound", [_ACTOR, ("action", 3, "u8", 0, 1, "0 draw, 1 sheathe")]),
    0x80: ("playSound", "sound", [_GROUP, ("sound", 2, "u8", 0, 255, "Sound"), ("pan", 3, "u8", 0, 255, _PAN),
                                  ("volume", 4, "u8", 0, 127, _VOL)]),
    0x81: ("playActorSound", "sound", [_ACTOR, ("sound", 3, "u8", 0, 255, "Sound type")]),
    0x82: ("fadeSound", "sound", [_GROUP, ("sound", 2, "u8", 0, 255, "Sound (0 all of the group)"),
                                  ("volume", 3, "u8", 0, 127, _VOL), ("time", 4, "u8", 0, 255, "Fade time")]),
    0x84: ("stopSound", "sound", [_GROUP, ("sound", 2, "u8", 0, 255, "Sound (0 all of the group)")]),
    0x85: ("loadSoundFile", "sound", [("file", 1, "u8", 0, 255, "Sound file"), _slot(3, 2)]),
    0x9B: ("rampSoundPitch", "sound", [_GROUP, ("sound", 2, "u8", 0, 255, "Sound (0 all of the group)"),
                                       ("pitch", 3, "s8", -128, 127, "Pitch"), ("time", 4, "u8", 0, 255, "Time")]),
    0x9C: ("rampSoundPan", "sound", [_GROUP, ("sound", 2, "u8", 0, 255, "Sound (0 all of the group)"),
                                     ("pan", 3, "u8", 0, 255, _PAN), ("time", 4, "u8", 0, 255, "Time")]),
    0x8F: ("crossfadeMusic", "music", [_slot(4), ("volume", 2, "u8", 0, 127, _VOL),
                                       ("fadeIn", 3, "u8", 0, 255, "Fade in time"),
                                       ("fadeOut", 4, "u8", 0, 255, "Fade out time")]),
    0x90: ("loadMusic", "music", [("music", 1, "u8", 0, 255, "Music (change its instruments too)"), _slot(4, 2)]),
    0x92: ("playMusic", "music", [_slot(4), ("volume", 2, "u8", 0, 127, _VOL),
                                  ("time", 3, "u8", 0, 255, "Fade in time")]),
    0x93: ("fadeMusic", "music", [("volume", 1, "u8", 0, 127, _VOL), ("time", 2, "u8", 0, 255, "Fade time")]),
    0x94: ("rampMusicTempo", "music", [("tempo", 1, "s8", -128, 127, "Tempo (0 normal)"),
                                       ("time", 2, "u8", 0, 255, "Time")]),
    0x95: ("rampMusicPitch", "music", [("pitch", 1, "s8", -128, 127, "Pitch (0 normal)"),
                                       ("time", 2, "u8", 0, 255, "Time")]),
    0x9D: ("loadInstruments", "music", [("music", 1, "u8", 0, 255, "Instruments of music")]),
    0x77: ("setWeather", "effect", [("effect", 1, (4, 4), 0, 4, "0 none, 1 rain, 2 snow, 3 heavy snow, 4 dark particles"),
                                    ("intensity", 1, (0, 4), 0, 15, "Intensity"),
                                    ("direction", 2, "u8", 0, 255, "Wind direction (256 a turn)"),
                                    ("angle", 3, "u8", 0, 255, "Fall angle (128 straight down)"),
                                    ("frames", 4, "u8", 0, 255, "Over frames")]),
    0xA0: ("startEffect", "effect", [("effect", 1, "u16", 0, 65535, "Effect"),
                                     ("actor", 3, "u16", 0, 65535, "On actor")]),
    0xA9: ("vibrate", "effect", [("pattern", 1, "u8", 0, 255, "Vibration pattern (255 stop)")]),
    0xAA: ("actorTrail", "effect", [("on", 1, "u8", 0, 1, "1 start, 0 stop"), ("actor", 2, "u16", 0, 65535, "Actor"),
                                    ("bone", 4, "u8", 0, 255, "Bone")]),
}
SHOW_TEXT, TEXT_BOXES = 0x11, (0x10, 0x13)
BANNER = 4
ENTRY_MAX = 0x1800  # evtBuffer (INITBTL 12AC.c), where the entry script is copied


def editable(cmd):
    """(name, group, settings) of a command's bytes, or None. A box of style 4,
    the banner at the bottom, has a fixed place and width (5BF94.c
    vs_battle_initTextBox): only its lines count."""
    if cmd[0] not in EDITABLE:
        return None
    name, group, settings = EDITABLE[cmd[0]]
    if cmd[0] == 0x10 and cmd[2] & 0xF == BANNER:
        settings = [s for s in settings if s[0] == "height"]
    return name, group, settings


def get_setting(cmd, setting):
    """A setting's value in a command's bytes (the command byte first)."""
    _, at, kind = setting[:3]
    if kind == "u16":
        return cmd[at] | cmd[at + 1] << 8
    if kind == "u8":
        return cmd[at]
    if kind == "s8":
        return cmd[at] - 256 if cmd[at] > 127 else cmd[at]
    return cmd[at] >> kind[0] & ((1 << kind[1]) - 1)


def put_setting(cmd, setting, v):
    key, at, kind, lo, hi, _ = setting
    if isinstance(v, bool) or not isinstance(v, int) or not lo <= v <= hi:
        raise ValueError("%s is a number %d to %d, not %r" % (key, lo, hi, v))
    if kind == "u16":
        cmd[at], cmd[at + 1] = v & 0xFF, v >> 8
    elif kind in ("u8", "s8"):
        cmd[at] = v & 0xFF
    else:
        mask = ((1 << kind[1]) - 1) << kind[0]
        cmd[at] = cmd[at] & ~mask & 0xFF | v << kind[0]


# --- texts --------------------------------------------------------------------
#
# Written as the decompilation writes them (tools/etc/vsString.py: \n next
# line, \f next page, the arrow waits for a button, |!0| and the like are the
# game's text commands), except: a space is the 6-pixel step the game's own
# room texts use (FA 06), and bytes without a character are |0xNN|.

SPACE = b"\xFA\x06"


def text_length(data, at):
    """The bytes of the text at data[at:], without its end mark."""
    p = at
    while p < len(data) and data[p] != 0xE7:
        p += 2 if data[p] >= 0xEC else 1
    if p >= len(data):
        raise ValueError("a text has no end mark")
    return p - at


def decode_text(raw):
    out = ""
    p = 0
    while p < len(raw):
        n = 2 if raw[p] >= 0xEC else 1
        piece = bytes(raw[p:p + n])
        p += n
        if piece == SPACE:
            out += " "
            continue
        try:
            t = vsString.decode(piece)
            if t and t != " " and vsString.encode_raw(t) == piece:
                out += t
                continue
        except (ValueError, IndexError):
            pass
        out += "".join("|0x%02X|" % b for b in piece)
    return out


def encode_text(text):
    raw = vsString.encode_raw(text.replace("\r", "").replace(" ", "|>6|"))
    if text_length(raw + b"\xE7", 0) != len(raw):
        raise ValueError("a text cannot hold its end mark or half a text command")
    return raw


def event_header(event):
    """(length, strings, shapes, vibration) offsets of an event."""
    return struct.unpack_from("<4H", event, 0)


def event_texts(event):
    """The event's texts, as stored bytes."""
    if len(event) < 16:
        return []
    _, strings, shapes, _ = event_header(event)
    if not strings + 2 <= shapes <= len(event):
        return []
    block = event[strings:shapes]
    count = struct.unpack_from("<H", block, 0)[0]
    if 2 * count > len(block):
        return []
    offs = struct.unpack_from("<%dH" % count, block, 0)
    return [bytes(block[2 * o:2 * o + text_length(block, 2 * o)]) for o in offs]


def replace_texts(event, texts):
    """The event with its texts replaced (stored bytes): what follows them
    moves, so its offsets do too."""
    length, strings, shapes, vibration = event_header(event)
    table, body = [], b""
    for t in texts:
        table.append(len(texts) + len(body) // 2)
        body += t + b"\xE7"
        body += b"\xEB" * (len(body) % 2)
    block = struct.pack("<%dH" % len(table), *table) + body
    block += bytes(-len(block) % 4)
    d = len(block) - (shapes - strings)
    if length + d > 0xFFFF:
        raise ValueError("the texts are too long")
    return struct.pack("<4H", length + d, strings, shapes + d, vibration + d) + event[8:strings] + block + event[shapes:]


FONT = 189  # characters per font: the speech font's widths follow the first's


def character_widths():
    text = open(os.path.join(HERE, "..", "..", "src", "BATTLE", "BATTLE.PRG", "battleUi.c"), encoding="utf-8").read()
    m = re.search(r"vs_battle_characterWidths\[\] = \{([^}]*)\}", text)
    return [int(v, 0) for v in m.group(1).split(",") if v.strip()]


def text_size(raw, widths, style):
    """(widest line in pixels, most lines on a page) in a box of this style
    (5BF94.c printVariableWidthFont); inserted numbers and names count as
    nothing."""
    font = 0 if style in (2, BANNER) else FONT
    widest = x = 0
    lines = most = 1
    p = 0
    while p < len(raw):
        c = raw[p]
        if c in (0xE5, 0xE8):
            x = 0
            lines = lines + 1 if c == 0xE8 else 1
            most = max(most, lines)
        elif c == 0xFA:
            x += raw[p + 1] - 256 if raw[p + 1] >= 240 else raw[p + 1]
        elif c == 0xFB and raw[p + 1] in (5, 6):
            font = FONT if raw[p + 1] == 5 else 0
        elif c < 0xE5 and c + font < len(widths):
            x += widths[c + font]
        widest = max(widest, x)
        p += 2 if c >= 0xEC else 1
    return widest, most


# --- changing a room's scripts ------------------------------------------------

def edit_event_parts(entry, triggered, edits, table, label, exists=None):
    """The entryScript and triggeredScripts parts with a recipe's "scripts"
    applied: (entry, triggered, notes). exists(kind, number) says whether the
    disc has that "music", "effect" or sound "file"."""
    notes = []
    by_script = {}
    for e in edits:
        by_script.setdefault(e.get("script"), []).append(e)
    parts = {"entryScript": bytes(entry), "triggeredScripts": bytes(triggered)}
    for which, mine in by_script.items():
        where = "room %s, %s" % (label, "entry script" if which == "entry" else "triggered script %s" % which)
        blobs = {("entry" if name.startswith("Entry") else int(name.split()[-1])): (at, end)
                 for name, _, at, end in room_blobs(parts)}
        if which not in blobs:
            raise ValueError("%s: the room has no such script" % where)
        part = "entryScript" if which == "entry" else "triggeredScripts"
        at, end = blobs[which]
        try:
            event, more = edit_event(parts[part][at:end], mine, table, exists)
        except ValueError as err:
            raise ValueError("%s: %s" % (where, err))
        notes += ["%s: %s" % (where, n) for n in more]
        data = bytearray(parts[part][:at] + event + parts[part][end:])
        if part == "triggeredScripts":
            # What follows it moves; unused entries may name the end of the data.
            for i in range(struct.unpack_from("<h", triggered, 0)[0] // 2):
                now = struct.unpack_from("<h", data, 2 * i)[0]
                if now > at:
                    now += len(event) - (end - at)
                    if now > 0x7FFF:
                        raise ValueError("%s: the room's scripts are too long" % where)
                    struct.pack_into("<h", data, 2 * i, now)
        elif len(data) > ENTRY_MAX:
            raise ValueError("%s: %d bytes with these texts, the game has room for %d" % (where, len(data), ENTRY_MAX))
        parts[part] = bytes(data)
    if len(parts["triggeredScripts"]) > 0x7FFF:
        raise ValueError("room %s: the room's scripts are too long" % label)
    return parts["entryScript"], parts["triggeredScripts"], notes


def edit_event(event, edits, table, exists=None):
    data = bytearray(event)
    commands = {p: op for p, op, _ in decode_script(event[:script_end(event, 0, len(event))], 0x10, table)}
    texts = event_texts(event)
    changed = set()
    for e in edits:
        if "text" in e:
            i = e["text"]
            if not isinstance(i, int) or not 0 <= i < len(texts):
                raise ValueError("no text %r (it has %d)" % (i, len(texts)))
            try:
                texts[i] = encode_text(e["to"])
            except (ValueError, IndexError) as err:
                raise ValueError("text %d: %s" % (i, err))
            changed.add(i)
            continue
        at, op = e["at"], commands.get(e["at"])
        cmd = data[at:at + table[op][0]] if op is not None else b"\0"
        name, _, settings = editable(cmd) or (None, None, ())
        if name is None or name != e["command"]:
            raise ValueError("no %s command at %s" % (e["command"], at))
        for key, v in e["set"].items():
            setting = next((s for s in settings if s[0] == key), None)
            if setting is None:
                raise ValueError("%s has no setting %r (%s)" % (name, key, ", ".join(s[0] for s in settings)))
            if exists and v != get_setting(cmd, setting) and key in ("music", "effect", "file") \
                    and op in (0x90, 0x9D, 0xA0, 0x85) and not exists(key, v):
                raise ValueError("%s at %d: the disc has no %s %d" % (name, at, key, v))
            put_setting(cmd, setting, v)
        data[at:at + len(cmd)] = cmd
    notes = fit_notes(bytes(data), texts, changed, table) if changed else []
    return (replace_texts(bytes(data), texts) if changed else bytes(data)), notes


def fit_notes(event, texts, changed, table):
    """Notes for changed texts that do not fit the box they are shown in (the
    last one made with that number before the text, in script order)."""
    widths = character_widths()
    boxes, out = {}, []
    for _, op, a in decode_script(event[:script_end(event, 0, len(event))], 0x10, table):
        if op in TEXT_BOXES:
            style = a[1 if op == 0x10 else 3] & 0xF
            boxes[a[0] & 0xF] = (24 if style == BANNER else a[5], a[6], style)
        elif op == SHOW_TEXT and a[1] in changed and a[0] in boxes:
            bw, bh, style = boxes[a[0]]
            w, h = text_size(texts[a[1]], widths, style)
            if bw and (w > bw * 12 or h > bh):  # width 0: a caption without a box
                out.append("text %d needs %d pixels and %d line%s; its box has %d and %d (textBox width, height)"
                           % (a[1], w, h, "" if h == 1 else "s", bw * 12, bh))
    return out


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
            if op in EDITABLE:
                name, group, settings = editable(bytes([op]) + args)
                out.append("E %s %s" % (name, group))
                for s in settings:
                    out.append("F %s %d %d %d %s" % (s[0], get_setting(bytes([op]) + args, s), s[3], s[4], s[5]))
        for i, t in enumerate(event_texts(data[at:end])):
            out.append("X %d %s" % (i, json.dumps(decode_text(t), ensure_ascii=False)))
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
                if op in EDITABLE:
                    name, _, settings = editable(bytes([op]) + args)
                    print("        at %d %s: %s" % (p - at, name, ", ".join(
                        "%s %d" % (s[0], get_setting(bytes([op]) + args, s)) for s in settings)))
        for i, t in enumerate(event_texts(data[at:end])):
            print("  text %d %s" % (i, json.dumps(decode_text(t), ensure_ascii=False)))


def verify(disc, table):
    import modbuild
    rooms = scripts = commands = bad = texts = settings = 0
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
                    elif op in EDITABLE:  # its values in range, and written back the same
                        cmd = bytearray([op]) + args
                        for s in EDITABLE[op][2]:
                            settings += 1
                            v = get_setting(cmd, s)
                            try:
                                put_setting(cmd, s, v)
                            except ValueError as err:
                                bad += 1
                                print("room %d/%d: at %d %s: %s" % (z, r, p - at, EDITABLE[op][0], err))
                        if cmd != bytes([op]) + args:
                            bad += 1
                            print("room %d/%d: at %d %s is not written back the same" % (z, r, p - at, EDITABLE[op][0]))
                event = data[at:end]
                raw = event_texts(event)
                if raw:
                    texts += len(raw)
                    back = [encode_text(decode_text(t)) for t in raw]
                    if back != raw or replace_texts(event, back) != event:
                        bad += 1
                        print("room %d/%d: a script's texts are not written back the same" % (z, r))
    print("%d rooms, %d scripts, %d commands, %d settings, %d texts; %d problems"
          % (rooms, scripts, commands, settings, texts, bad))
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
