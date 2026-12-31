#!/usr/bin/env python3
"""Room scripts and event triggers of Vagrant Story rooms, decoded.

    scripttool.py dump ZONE/ROOM [--disc DISC.bin]   a room's triggers and scripts
    scripttool.py verify [--disc DISC.bin]           decode every room; report problems (also
                                                     its texts and editable settings)
    scripttool.py json ZONE/ROOM [--mod DIR]         the same as JSON; with --mod, the mod's
                                                     room file if it has one
                                                     (event/N instead of ZONE/ROOM, here and
                                                     above: the event file EVENT/N.EVT)
    scripttool.py events                             the event files that hold a script:
        V event commands text      its number and first text (a JSON string)
        B zone room                a room that starts it (-1: event file "room")
    scripttool.py lines ZONE/ROOM [--mod DIR]        the same, one line per item (the editor):
        T kinds script evt         a trigger (script -1: an EVT file)
        K id name|args             its conditions (args hex, "-" for none)
        S label                    a script
        C offset op name args      its commands (op -1: not a command)
        N title                    the command in plain words
        R around                   the parts and skippable scenes around it: a
                                   jump leads to a command with the same ones
        E name group               an editable command: its name in recipes
        F key value min max label  its settings
        Q text                     a command that steers the script, in words
        W target label             where it can go on (-1: nowhere)
        X index text               the script's texts (JSON strings)
        A name group               a command that can be added, then N and F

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

Recipes change settings and texts, add and remove commands and scripts
(edit_event_parts; modbuild.py "scripts") and triggers (edit_triggers;
"triggers"); an event file is one event in 6144 bytes (edit_event_file). A place ("at", "before") is always an offset in the game's own
script, whatever else the recipe adds or removes there.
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
# label); type u8, s8, u16, s16, s15 (an s16 without its lowest bit), flag and
# flag2 (story flags of a test), or (shift, bits) for a part of a byte. What
# the bytes mean: the comment above each command in 4DEA8.c.

_ACTOR = ("actor", 1, "u16", 0, 65535, "Actor (0 Ashley, 4097 on the room's)")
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
    0x50: ("setFlag", "other", [("flag", 1, "flag", 0, 1023, "Flag (32-63: until the room is left)"),
                                ("value", 3, "u8", 0, 255, "Value"),
                                ("operation", 1, (4, 4), 0, 7, "0 add, 1 subtract, 2 x, 3 /, 4 rest, 5 and, 6 or, 7 set")]),
    0xF0: ("waitFrames", "other", [("frames", 1, "u8", 1, 255, "Frames (30 a second)")]),
    0x5E: ("waitFramesOrButton", "other", [("buttons", 1, "u8", 0, 255, "Buttons (255 any)"),
                                           ("frames", 2, "u8", 1, 255, "Frames (30 a second)")]),
    0x58: ("showUi", "other", [("on", 1, "u8", 0, 1, "Bars and map: 1 show, 0 hide")]),
    0xAA: ("actorTrail", "effect", [("on", 1, "u8", 0, 1, "1 start, 0 stop"), ("actor", 2, "u16", 0, 65535, "Actor"),
                                    ("bone", 4, "u8", 0, 255, "Bone")]),
}

# Moves of actors and the camera. A tile is 128 units, y is negative upwards.
_TURN = "(256 a turn)"
_OVER = "Over frames (0 at once, 255 usual speed)"
_EASE = "0 even, 1 slows down, 2 both, 3 speeds up"


def _xyz(at, what=""):
    return [(k, at + 2 * i, "s16", -32768, 32767, what + n) for i, (k, n) in enumerate(
        (("x", "x (128 a tile)"), ("y", "y (negative is up)"), ("z", "z (128 a tile)")))]


def _place(y):
    return [_ACTOR, ("relative", 3, (0, 1), 0, 1, "0 a place in the room, 1 from where the actor is"),
            ("x", 3, "s15", -16384, 16383, "x (128 a tile)"), ("y", 5, "s16", -32768, 32767, y),
            ("z", 7, "s16", -32768, 32767, "z (128 a tile)")]


def _tile(at=3):
    return [("x", at, "u8", 0, 255, "Tile x"), ("level", at + 1, "u8", 0, 255, "Level (0 the floor)"),
            ("z", at + 2, "u8", 0, 255, "Tile z")]


EDITABLE.update({
    0x23: ("setActorFlags", "actor", [_ACTOR, ("enabled", 3, (0, 1), 0, 1, "1 in the scene"),
                                      ("visible", 3, (1, 1), 0, 1, "1 seen, 0 hidden"),
                                      ("frozen", 3, (2, 1), 0, 1, "1 stands frozen")]),
    0x25: ("moveActorToTile", "actor", [_ACTOR] + _tile() + [
        ("facing", 6, "u8", 0, 255, "Facing " + _TURN), ("frames", 7, "u8", 0, 255, _OVER),
        ("turnFrames", 8, "u8", 0, 255, "Turn, " + _OVER.lower())]),
    0x26: ("moveActor", "actor", _place("y (negative is up, -32768 the ground)") + [
        ("facing", 9, "u8", 0, 255, "Facing (256 a turn, 255 the way it goes)"), ("frames", 10, "u8", 0, 255, _OVER),
        ("turnFrames", 11, "u8", 0, 255, "Turn, " + _OVER.lower())]),
    0x27: ("slideActorToTile", "actor", [_ACTOR] + _tile() + [("frames", 6, "u8", 0, 255, _OVER)]),
    0x28: ("slideActor", "actor", _place("y (negative is up)") + [("frames", 9, "u8", 0, 255, _OVER)]),
    0x2B: ("turnActor", "actor", [_ACTOR, ("facing", 3, "u8", 0, 255, "Facing " + _TURN),
                                  ("way", 4, "s8", -1, 1, "0 the short way, 1 or -1 one way round"),
                                  ("frames", 5, "u8", 0, 255, _OVER)]),
    0x2C: ("turnActorToActor", "actor", [_ACTOR, ("target", 3, "u16", 0, 65535, "Towards actor"),
                                         ("frames", 5, "u8", 0, 255, _OVER)]),
    0x2D: ("turnActorToTile", "actor", [_ACTOR] + _tile() + [("frames", 6, "u8", 0, 255, _OVER)]),
    0x2E: ("scaleActor", "actor", [_ACTOR] + [(k, at, "s16", -32768, 32767, "Size in %s (4096 normal)" % k)
                                              for k, at in (("x", 3), ("y", 5), ("z", 7))]
           + [("frames", 9, "u8", 0, 255, "Over frames")]),
    0x2F: ("removeActor", "actor", [_ACTOR]),
    0x30: ("waitActor", "actor", [_ACTOR, ("until", 3, "u16", 0, 65535,
                                           "Until done: 8 moving, 16 turning, 128 animation (add them up)")]),
    0x31: ("tintActor", "actor", [_ACTOR] + [(k, at, "u8", 0, 255, k.capitalize() + " (128 normal; all 0: the room's light)")
                                             for k, at in (("red", 3), ("green", 4), ("blue", 5))]),
    0x33: ("rotateActor", "actor", [_ACTOR, ("relative", 3, "u8", 0, 255, "0 to these angles, 1 by them")]
           + [(k, at, "s16", -32768, 32767, "Turn about %s (4096 a turn)" % k) for k, at in (("x", 4), ("y", 6), ("z", 8))]
           + [("frames", 10, "u8", 0, 255, _OVER)]),
    0x38: ("lookAtActor", "actor", [_ACTOR, ("target", 3, "u16", 0, 65535, "Head towards actor (8192 no more)"),
                                    ("speed", 5, "u8", 0, 255, "Speed (0 at once)")]),
    0x39: ("lookAtPoint", "actor", [_ACTOR] + _xyz(3) + [("speed", 9, "u8", 0, 255, "Speed (0 at once)")]),
    0x3F: ("drawWeapon", "actor", [_ACTOR, ("mode", 3, "u8", 0, 2, "0 sheathe, 1 draw, 2 the other way")]),
    0x71: ("fadeActor", "actor", [_ACTOR, ("mode", 3, "u8", 0, 2, "1 out, 2 in")]),
    0xE0: ("waitCamera", "camera", [("until", 1, "u8", 0, 255,
                                     "Until done: 1 view point, 2 camera, 4 roll, 8 zoom, 128 shake (add them up)")]),
    0xE2: ("rollCamera", "camera", [("angle", 1, "s16", -32768, 32767, "Angle (4096 a turn)"),
                                    ("easing", 3, (0, 4), 0, 7, _EASE), ("way", 3, (4, 4), 0, 15, "0 one way, 1 the short way, 2 the other"),
                                    ("frames", 4, "u8", 0, 255, "Over frames (0 at once)")]),
    0xE8: ("attachCamera", "camera", [("actor", 1, "u16", 0, 65535, "To actor (8192 let go)")]),
    0xE9: ("cameraBack", "camera", [("facing", 1, "u8", 0, 255, "Behind Ashley: 0-7 in eighths of a turn, 255 as before"),
                                    ("zoom", 2, "u8", 0, 2, "0 as before, 1 normal, 2 far")]),
    0xEA: ("zoomCamera", "camera", [("zoom", 1, "u8", 0, 255, "Zoom (128 normal, more is closer)"),
                                    ("easing", 2, "u8", 0, 7, _EASE), ("frames", 3, "u8", 0, 255, "Over frames (0 at once)")]),
    0xEF: ("shakeCamera", "camera", [("count", 1, "u8", 0, 255, "Shakes"), ("strength", 2, "u8", 0, 255, "Strength (0 stop)"),
                                     ("frames", 5, "u8", 0, 255, "Over frames")]),
})
for _base, _pre, _what in ((0xC0, "view", "View point"), (0xD0, "camera", "Camera")):
    _frames = ("frames", 2, "u8", 0, 255, "Over frames")
    _off = [("actor", 1, "u16", 0, 65535, "From actor (0 Ashley, 4097 on the room's)"),
            ("part", 3, "u8", 0, 255, "253 its feet, 251 over its head, or a bone")] + _xyz(4, "Away by ")
    EDITABLE.update({
        _base: (_pre + "Point", "camera", _xyz(1)),
        _base + 1: (_pre + "Cut", "camera", []),
        _base + 2: (_pre + "Move", "camera", [("easing", 1, "u8", 0, 7, _EASE), _frames]),
        _base + 3: (_pre + "Arc", "camera", [("easing", 1, "u8", 0, 7, _EASE), _frames]),
        _base + 4: (_pre + "Orbit", "camera", [("way", 1, (0, 4), 0, 15, "0 the short way, 1 or 15 one way round"),
                                               ("easing", 1, (4, 4), 0, 7, "Turn: " + _EASE),
                                               ("easingHeight", 2, (4, 4), 0, 7, "Height: " + _EASE),
                                               ("easingDistance", 2, (0, 4), 0, 7, "Distance: " + _EASE),
                                               ("frames", 3, "u8", 0, 255, "Over frames")]),
        _base + 7: (_pre + "PointByActor", "camera", _off),
        _base + 8: (_pre + "FollowActor", "camera", _off + [("frames", 10, "u8", 0, 255, "For frames")]),
        _base + 10: (_pre + "PointByActorFacing", "camera", _off),
    })

# Tests and jumps. Where one goes ("to") is no setting of its bytes: see
# edit_event.
_FLAG = ("flag", 1, "flag", 0, 1023, "Story flag")
_VALUE = ("value", 3, "u8", 0, 255, "Value")
EDITABLE.update({
    0x40: ("ifFlag", "flow", [_FLAG, ("test", 1, (4, 4), 0, 6, "0 <=, 1 >=, 2 =, 3 !=, 4 <, 5 >, 6 has a bit of"), _VALUE]),
    0x41: ("ifFlags", "flow", [_FLAG, ("test", 1, (4, 4), 0, 5, "0 <=, 1 >=, 2 =, 3 !=, 4 <, 5 >"),
                               ("other", 2, "flag2", 0, 1023, "The other flag")]),
    0x42: ("jumpElse", "flow", []),
    0x44: ("mark", "flow", [("number", 1, "u8", 0, 255, "Number")]),
    0x45: ("jump", "flow", []),
    0x46: ("switchFlag", "flow", [("flag", 1, "u16", 0, 1023, "Story flag")]),
    0x47: ("ifSwitch", "flow", [("value", 1, "u8", 0, 255, "Value")]),
    0x49: ("setCounter", "flow", [("counter", 1, "u8", 0, 255, "Counter (255 for ever)"),
                                  ("times", 2, "u8", 0, 255, "Times")]),
})
AIMED = {0x40, 0x41, 0x42, 0x45, 0x47}  # a recipe can say where they go on
MARK = 0x44  # does nothing in the game; an added one is a place for added jumps
SHOW_TEXT, TEXT_BOXES = 0x11, (0x10, 0x13)
_BOX = ("box", 1, "u8", 0, 7, "Text box")
EDITABLE[SHOW_TEXT] = ("showText", "text", [_BOX, ("text", 2, "u8", 0, 255, "Text"),
                                            ("wait", 3, "u8", 0, 1, "0 wait for the player, 1 go on at once")])
EDITABLE[0x12] = ("closeText", "text", [_BOX])
EDITABLE[0x14] = ("closeTextAndWait", "text", [_BOX])
# Commands without settings a recipe can add.
EDITABLE[0x96] = ("stopMusic", "music", [])
EDITABLE[0x86] = ("waitSoundFile", "sound", [_slot(3)])
EDITABLE[0x99] = ("waitMusic", "music", [_slot(4)])
EDITABLE[0x9E] = ("waitInstruments", "music", [])
BANNER = 4
# The commands a recipe can add, as the bytes they start with (actor 0x1000 is
# Ashley, 0x2002 nobody; the box is a banner at the bottom of the screen).
ADDABLE = {bytes.fromhex(h)[0]: bytes.fromhex(h) for h in (
    "1000040338660803022000", "11000001", "1200", "1400", "220010000008", "320010000008", "24001000807f00",
    "54001000", "800101807f", "81001000", "8201007f1e", "840100", "850001", "8601", "9b01000000", "9c0100801e",
    "8f017f1e1e", "900001", "9901", "92017f00", "937f1e", "94001e", "95001e", "96", "9d00", "9e",
    "7710008000", "a001000010", "a900", "50704001", "f01e", "5eff2d", "5801",
    "2300004700", "250000000000800000", "260000010000000000" "ff1eff", "2700000000001e", "280000010000000000" "1e",
    "2b000000001e", "2c000002101e", "2d00000000001e", "2e00000010001000101e", "2f0220", "300000080000",
    "310000808080", "3300000100000004" "00001e", "380000022000", "39000000000000000000", "3f000001", "71022002",
    "c0000000000000", "c1", "c2021e", "c3021e", "c420221e", "c70000fd0000000000" "00", "c80000fd0000000000001e",
    "ca0000fd000000000000",
    "d0000000000000", "d1", "d2021e", "d3021e", "d420221e", "d70000fd000000000000", "d80000fd0000000000001e",
    "da0000fd000000000000", "e003", "e2000012" "1e00", "e80020", "e9ff00", "ea80021e", "ef0203930114",
    "402000010000", "412000000000", "450000", "4401")}
# Commands that steer the script (skipped parts, jumps, loops, parallel
# parts, ends): the ones around them count on them, so none can be removed.
FLOW = {0x0D, 0x0E, 0x0F, 0x40, 0x41, 0x42, 0x45, 0x46, 0x47, 0x48, 0x49, 0x4A, 0x4B, 0x4C, 0xF4, 0xF5, 0xF6, 0xF7}
END = range(0xF8, 0x100)  # endScene
JUMPS = {0x0E: 1, 0x40: 4, 0x41: 4, 0x42: 1, 0x45: 1, 0x47: 2, 0x4A: 2, 0x4B: 1, 0x4C: 1, 0xF5: 2}  # where the distance is
LOOP = 0x4A  # jumps back
SCRIPT_START = 0x10
SCRIPTS_MAX = 16
TRIGGERED_LARGEST = 3880  # bytes of triggered scripts in the game's own rooms (32/3)
TRIGGERS_MAX = 15  # requestEvent reads 16 entries: the last must be the end mark
STEP, INTERACT = 2, 4
# Map flags (cleared when a room loads) that no room script, trigger or event
# file of the game uses.
ONCE_FLAGS = (53, 54, 56, 57, 59)
STEP_TILE = 1 << 13  # tileMap: a step on the tile asks for the step triggers (146C.c)
ENTRY_MAX = 0x1800  # evtBuffer (INITBTL 12AC.c), where the entry script is copied
EVENT_FILE = 0x1800  # bytes of each EVENT/*.EVT, read into the same buffer
EVENT_FILES = 512
QUEUE_EVENT = 0xF7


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
    if kind in ("s16", "s15"):
        return struct.unpack_from("<h", cmd, at)[0] >> (kind == "s15")
    if kind == "flag":
        return (cmd[at] & 0xF) << 6 | cmd[at + 1] >> 2
    if kind == "flag2":
        return (cmd[at] & 3) << 8 | cmd[at + 1]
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
    elif kind in ("s16", "s15"):
        struct.pack_into("<h", cmd, at, v if kind == "s16" else v << 1 | cmd[at] & 1)
    elif kind == "flag2":
        cmd[at], cmd[at + 1] = cmd[at] & 0xFC | v >> 8, v & 0xFF
    elif kind == "flag":
        cmd[at] = cmd[at] & 0xF0 | v >> 6
        cmd[at + 1] = (v & 63) << 2 | cmd[at + 1] & 3
    elif kind in ("u8", "s8"):
        cmd[at] = v & 0xFF
    else:
        mask = ((1 << kind[1]) - 1) << kind[0]
        cmd[at] = cmd[at] & ~mask & 0xFF | v << kind[0]


# --- plain names --------------------------------------------------------------

TITLES = {int(line[:2], 16): line[3:] for line in """\
0A Wait for the event file
0C Wait for the picture file
0D Start can skip from here
0E End of the part Start can skip
0F End of what runs after a skip
10 Open a text box
11 Show a text
12 Close a text box
13 Open a text box by an actor
14 Close a text box and wait
15 Wait for a button
16 Load a picture file
17 Show a picture
18 Move or fade a picture
19 Remove the picture file
1A Wait for the pictures
1B Put a flag's number in the texts
1C Let the player choose a text box
1D How fast a text box opens
1E Actor dies
1F Note an actor's tile in flags
20 Put an actor in the room
21 Walk an actor to a tile
22 Play an animation
23 Show, hide or freeze an actor
24 Set an actor's sound
25 Move an actor to a tile
26 Move an actor to a point
27 Slide an actor to a tile
28 Slide an actor to a point
29 Attach an actor to another
2A Walk an actor to a point
2B Turn an actor
2C Turn an actor to another
2D Turn an actor to a tile
2E Change an actor's size
2F Take an actor away
30 Wait for an actor
31 Light an actor with a colour
32 Play an animation next
33 Turn an actor about any axis
34 Turn an actor's head
35 Play an animation from a frame
36 Play an animation next, from a frame
37 Set the walking animation
38 Look at an actor
39 Look at a point
3A Load event animations
3B Wait for the animations
3C Remove event animations
3D Choose event animations
3E Outline an actor with a colour
3F Draw or sheathe a weapon
40 If a story flag...
41 If two story flags...
42 Skip the "no" part
43 Nothing
44 A mark (does nothing)
45 Jump ahead
46 Choose by a story flag
47 If the chosen flag is...
48 End of a skip's reset
49 Set a loop's counter
4A Again (loop)
4B Leave the loop
4C Jump ahead (not used)
50 Change a story flag
51 Change a story flag by another
52 Count an item into a flag
53 Bring back a room's enemies
54 Play a weapon's sound
55 Wake or stop all actors
56 Note the buttons in a flag
57 Heal an actor fully
58 Show or hide bars and map
59 Open a menu
5A Start or stop the timer
5B Say who speaks in a text box
5C Change an actor's weapon models
5D Make an actor sway
5E Wait for a time or a button
5F Set up an easing
60 Start or stop a cloudstone
61 Set how far fog starts
62 First person drawing
63 Nothing (status)
64 Show a room object
65 Hide a room object
66 Swap two room objects
67 Block or free a tile
68 Go to another room
69 Fade the screen out
6A Fade the screen in
6B Set the wipe's angle
6C Set the screen fade
6D Screen, room, actors on or off
6E Wait for the screen fade
6F Nothing (unknown)
70 Colour the room or actors
71 Actor vanishes or appears
72 Ashley draws or sheathes
73 Show or hide the background
74 Load a background
75 Wait for the background
76 Remove the background
77 Set the weather
78 Freeze the weather
79 Run or pause a room task
7A Control the weather's sound
7B Shift the background
7C Hide walls in the way
7D Move an object in depth
7E Background follows the camera
80 Play a sound
81 Play an actor's sound
82 Fade a sound
83 Stop all sounds
84 Stop a sound
85 Load a sound file
86 Wait for the sound file
87 Remove a sound file
88 Choose the sound file
89 Load the area's music
8F Change to another music
90 Load a music
91 Remove a music
92 Play a music
93 Fade the music
94 Change the music's speed
95 Change the music's pitch
96 Stop the music
97 Wait until the music is silent
98 Remember the music
99 Wait for the music file
9A Wait for a bar of the music
9B Change a sound's pitch
9C Move a sound left or right
9D Load a music's instruments
9E Wait for the instruments
9F Play a music next
A0 Start an effect
A1 Next stage of the effect
A2 Wait for the effect
A3 Wait a frame if skipping
A4 Wait until the effect is ready
A5 Stop the effect
A6 Let an effect's stage run again
A8 Lead the music to a part
A9 Vibrate the controller
AA Trail behind an actor
B1 Set the door he came by
B2 Note a distance and angle in flags
B3 Wake or stop an actor
B4 Show found items
B5 Take an item away
B6 Note a distance in a flag
B7 Special scene command
B8 Wait for the screen effects
B9 Screen effect setting
BA Screen effect setting
BB Blur the screen
BC Load the screen effects
BD Nothing
BE Remove the screen effects
BF Screen effect setting
C0 Next view point
C1 View point: cut
C2 View point: move straight
C3 View point: move in an arc
C4 View point: go round the camera
C5 View point: turn by an angle
C7 Next view point, by an actor
C8 View point: follow an actor
C9 View point: keep its distance
CA Next view point, before an actor
CB View point: move over the ground
D0 Next camera place
D1 Camera: cut
D2 Camera: move straight
D3 Camera: move in an arc
D4 Camera: go round the view point
D5 Camera: turn by an angle
D7 Next camera place, by an actor
D8 Camera: follow an actor
D9 Camera: keep its distance
DA Next camera place, before an actor
DB Camera: move over the ground
DE Stop the camera
DF Camera glides between moves
E0 Wait for the camera
E1 Screen effect on or off
E2 Tilt the camera
E3 Turn the screen effect
E4 Screen effect setting
E5 Screen effect setting
E6 Screen effect setting
E7 Screen effect setting
E8 Tie the camera to an actor
E9 Camera back to Ashley
EA Zoom the camera
EB Nearest thing drawn
EC Farthest thing drawn
ED Screen effect setting
EF Shake the camera
F0 Wait
F1 Set the frame rate
F2 Play the menu's sound
F3 Scan lines on or off
F4 Wait for or stop a part
F5 Start a part beside this
F6 End of a part
F7 Next event file
FE End of the scene
FF End of the scene""".split("\n")}


def title(op, table):
    """A command in plain words."""
    return TITLES.get(op, table[op][1])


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
    for e in [e for e in edits if e.get("new")]:
        try:
            parts["triggeredScripts"] = new_script(parts["triggeredScripts"], e.get("script"))
        except ValueError as err:
            raise ValueError("room %s: %s" % (label, err))
    for which in by_script:
        parts["triggeredScripts"] = own_copy(parts["triggeredScripts"], which)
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
            for i in range(script_slots(parts[part])):
                now = struct.unpack_from("<h", data, 2 * i)[0]
                if now > at:
                    now += len(event) - (end - at)
                    if now > 0x7FFF:
                        raise ValueError("%s: the room's scripts are too long" % where)
                    struct.pack_into("<h", data, 2 * i, now)
        elif len(data) > ENTRY_MAX:
            raise ValueError("%s: %d bytes with these changes, the game has room for %d" % (where, len(data), ENTRY_MAX))
        parts[part] = bytes(data)
    size = len(parts["triggeredScripts"])
    if size > 0x7FFF:
        raise ValueError("room %s: the room's scripts are too long" % label)
    if size > max(TRIGGERED_LARGEST, len(triggered)):
        notes.append("room %s: %d bytes of triggered scripts, more than any room of the game has (%d): try the room well"
                     % (label, size, TRIGGERED_LARGEST))
    return parts["entryScript"], parts["triggeredScripts"], notes


def edit_event_file(data, edits, table, number, exists=None):
    """An event file with a recipe's "scripts" applied: (data, notes)."""
    where = "event file %d" % number
    event = event_of_file(data)
    if not event:
        raise ValueError("%s: it is empty in the game" % where)
    if any("new" in e or e.get("script", "entry") != "entry" for e in edits):
        raise ValueError("%s: an event file has only one script" % where)
    try:
        event, notes = edit_event(event, edits, table, exists)
    except ValueError as err:
        raise ValueError("%s: %s" % (where, err))
    if len(event) > EVENT_FILE:
        raise ValueError("%s: %d bytes with these changes, the game has room for %d" % (where, len(event), EVENT_FILE))
    return event + bytes(EVENT_FILE - len(event)), ["%s: %s" % (where, n) for n in notes]


def new_script(triggered, number):
    """The triggeredScripts part with an empty script (it only ends)."""
    if isinstance(number, bool) or not isinstance(number, int) or not 0 <= number < SCRIPTS_MAX:
        raise ValueError("a new script has a number 0 to %d, not %r" % (SCRIPTS_MAX - 1, number))
    data = bytearray(triggered or bytes(2 * SCRIPTS_MAX))
    if number in dict(events_of(data)):
        raise ValueError("there is already a script %d" % number)
    if number >= script_slots(data):
        raise ValueError("the room has no place for a script %d" % number)
    for i in range(script_slots(data)):  # free ones may name the end of the data
        if i not in dict(events_of(data)):
            struct.pack_into("<h", data, 2 * i, 0)
    data += bytes(-len(data) % 4)
    struct.pack_into("<h", data, 2 * number, len(data))
    # Header, the end command, no texts, no shapes, no vibration patterns.
    return bytes(data + struct.pack("<8H", 0x34, 0x14, 0x14, 0x24, 0, 0, 0, 0) + b"\xFF\0\0\0" + bytes(32))


def own_copy(triggered, number):
    """The triggeredScripts part, the script no longer shared with another
    number (room 52/1: 8 and 9)."""
    events = dict(events_of(triggered))
    at = events.get(number)
    if list(events.values()).count(at) < 2:
        return triggered
    end = min([o for o in events.values() if o > at] + [len(triggered)])
    data = bytearray(triggered)
    for i in range(script_slots(data)):
        if i not in events:
            struct.pack_into("<h", data, 2 * i, 0)
    data += bytes(-len(data) % 4)
    struct.pack_into("<h", data, 2 * number, len(data))
    return bytes(data + triggered[at:end])


def is_named(op, name):
    """Whether a recipe's name is this command's: its name or its opcode (a
    command had no name before it could be edited)."""
    return name == "0x%02X" % op or op in EDITABLE and name == EDITABLE[op][0]


def jump_target(at, op, args):
    """Where a command of JUMPS leads (args: its bytes after the first)."""
    far = struct.unpack_from("<h", args, JUMPS[op] - 1)[0]
    return at - far if op == LOOP else at + far


def regions(own):
    """{offset: what a jump must not leave or enter} for a script's own
    commands: the parts that run beside it (0xF5) and the skippable scenes
    (0x0D to 0x0E, then what runs after a skip) around each command."""
    spans, skip = [], None
    for k, (at, op, args) in enumerate(own):
        after = own[k + 1][0] if k + 1 < len(own) else at + 1
        if op == 0x0D:
            skip = after
        elif op == 0x0E:
            if skip is not None:
                spans.append((skip, after))
            spans.append((after, jump_target(at, op, args)))
            skip = None
        elif op == 0xF5:
            spans.append((after, jump_target(at, op, args)))
    return {at: tuple(i for i, (a, b) in enumerate(spans) if a <= at < b) for at, _, _ in own}


def apply_settings(cmd, values, exists, where):
    name, _, settings = editable(cmd)
    for key, v in values.items():
        setting = next((s for s in settings if s[0] == key), None)
        if setting is None:
            raise ValueError("%s has no setting %r (%s)" % (name, key, ", ".join(s[0] for s in settings) or "none"))
        if exists and v != get_setting(cmd, setting) and key in ("music", "effect", "file") \
                and cmd[0] in (0x90, 0x9D, 0xA0, 0x85) and not exists(key, v):
            raise ValueError("%s %s: the disc has no %s %d" % (name, where, key, v))
        put_setting(cmd, setting, v)


def edit_event(event, edits, table, exists=None):
    own = trim_padding(decode_script(event[:script_end(event, 0, len(event))], SCRIPT_START, table))
    commands = {p: bytearray([op]) + a for p, op, a in own}
    texts = event_texts(event)
    changed, removed, added, aims = set(), set(), {}, {}
    for e in edits:
        if "text" in e:
            i = e["text"]
            if isinstance(i, bool) or not isinstance(i, int) or not 0 <= i <= len(texts):
                raise ValueError("no text %r (it has %d; the next new one is %d)" % (i, len(texts), len(texts)))
            try:
                raw = encode_text(e["to"])
            except (ValueError, IndexError) as err:
                raise ValueError("text %d: %s" % (i, err))
            texts[i:i + 1] = [raw]
            changed.add(i)
        elif "add" in e:
            op = next((o for o in ADDABLE if EDITABLE[o][0] == e["add"]), None)
            if op is None:
                raise ValueError("no command %r can be added" % e["add"])
            if e.get("before") not in commands:
                raise ValueError("no command at %s to add %s before" % (e.get("before"), e["add"]))
            cmd = bytearray(ADDABLE[op])
            values = dict(e.get("set", {}))
            to = values.pop("to", e["before"]) if op in AIMED else None
            apply_settings(cmd, values, exists, "before %d" % e["before"])
            added.setdefault(e["before"], []).append((cmd, to))
        elif "at" in e:
            at, cmd = e["at"], commands.get(e["at"])
            if cmd is None or not is_named(cmd[0], e["command"]) or not (e.get("remove") or cmd[0] in EDITABLE):
                raise ValueError("no %s command at %s" % (e["command"], at))
            if not e.get("remove"):
                values = dict(e["set"])
                if "to" in values and cmd[0] in AIMED:
                    aims[at] = values.pop("to")
                apply_settings(cmd, values, exists, "at %d" % at)
            elif cmd[0] in FLOW or cmd[0] in END:
                raise ValueError("%s at %d steers the script and cannot be removed" % (table[cmd[0]][1], at))
            else:
                removed.add(at)
        elif not e.get("new"):
            raise ValueError("a script change needs text, at, add or new: %s" % json.dumps(e))
    for cmd in list(commands.values()) + [c for cs in added.values() for c, _ in cs]:
        if cmd[0] == SHOW_TEXT and cmd[2] >= len(texts):
            raise ValueError("showText names text %d, the script has %d" % (cmd[2], len(texts)))
    if added or removed or aims:
        event = rebuild_script(event, own, commands, added, removed, aims)
    else:
        data = bytearray(event)
        for at, cmd in commands.items():
            data[at:at + len(cmd)] = cmd
        event = bytes(data)
    if changed:
        event = replace_texts(event, texts)
    return event, fit_notes(event, texts, changed, table) if changed else []


def rebuild_script(event, own, commands, added, removed, aims):
    """The event with commands added before and removed at offsets of its own
    script. A jump to a command lands on what was added before it, so that
    always runs with it; a jump to a removed one, on the next. aims: new
    targets of the game's own jumps. An added one leads to a command after
    it, to the command it was added before (past the rest added there), or to
    an added mark: -1 is mark 1."""
    body, start, place, marks, jumps = bytearray(), {}, {}, {}, []
    for at, op, args in own:
        start[at] = len(body)
        for cmd, to in added.get(at, []):
            if to is not None:
                jumps.append((len(body), cmd[0], at, to, "before"))
            if cmd[0] == MARK:
                if cmd[1] in marks:
                    raise ValueError("there are two marks %d" % cmd[1])
                marks[cmd[1]] = (len(body), at)
            body += cmd
        place[at] = len(body)
        if at not in removed:
            if op in JUMPS:
                jumps.append((len(body), op, at, aims.get(at, jump_target(at, op, args)),
                              "at" if at in aims else ""))
            body += commands[at]
    around = regions(own)
    for p, op, at, to, new in jumps:
        what = "%s %s %d" % (EDITABLE[op][0] if op in EDITABLE else "a jump", new, at)
        if isinstance(to, bool) or not isinstance(to, int):
            raise ValueError('%s: "to" is a place in the script, or -1 for mark 1' % what)
        if to < 0:
            if -to not in marks:
                raise ValueError("%s goes to mark %d, which the script does not have" % (what, -to))
            end, home = marks[-to]
        elif to not in start:
            raise ValueError("%s goes to %d, where no command is" % (what, to))
        else:
            end, home = place[to] if new and to == at else start[to], to
        if new and end <= p:
            raise ValueError("%s goes back: a jump goes to a command after it" % what)
        if new and around[home] != around[at]:
            raise ValueError("%s leaves or enters a part that runs beside the script, or a scene Start can skip" % what)
        far = p - end if op == LOOP else end - p  # some event files (504-508, 511) jump back without a loop
        if abs(far) > 0x7FFF:
            raise ValueError("the script is too long")
        struct.pack_into("<h", body, p + JUMPS[op], far)
    body += bytes(-len(body) % 4)
    length, strings, shapes, vibration = event_header(event)
    d = SCRIPT_START + len(body) - strings
    if length + d > 0xFFFF:
        raise ValueError("the script is too long")
    return struct.pack("<4H", length + d, strings + d, shapes + d, vibration + d) + event[8:SCRIPT_START] \
        + bytes(body) + event[strings:]


def edit_room(parts, scripts, triggers, table, label, exists=None):
    """A recipe's "scripts" and "triggers" on a room's parts: (parts, tiles
    the walk map must mark, notes)."""
    entry, triggered, notes = edit_event_parts(parts["entryScript"], parts["triggeredScripts"], scripts, table, label,
                                               exists)
    out, tiles = dict(parts), set()
    if triggers:
        out["trigger"], tiles, once = edit_triggers(parts["trigger"], triggers, dict(events_of(triggered)), entry,
                                                    triggered, table, label)
        if once:  # the script marks its flag before all else
            first = [{"script": run, "before": SCRIPT_START, "add": "setFlag", "set": {"flag": flag, "value": 1}}
                     for run, flag in once]
            entry, triggered, notes = edit_event_parts(parts["entryScript"], parts["triggeredScripts"],
                                                       first + scripts, table, label, exists)
    out["entryScript"], out["triggeredScripts"] = entry, triggered
    return out, tiles, notes


# --- changing a room's triggers -----------------------------------------------

WHEN = {"step": STEP, "interact": INTERACT}
COMPARE = ["<=", ">=", "=", "!=", "<", ">"]


def encode_condition(c):
    """A recipe's condition: {"tile": [x, z]}, {"area": [x, z, w, h]},
    {"facing": [x, z]}, {"flag": n, "is": "=", "value": v}, {"stopped":
    true}, {"item": id}; with "not": true, its opposite."""
    def numbers(v, n, lo=0):
        if not isinstance(v, list) or len(v) != n or any(isinstance(k, bool) or not isinstance(k, int)
                                                         or not lo <= k <= 255 for k in v):
            raise ValueError("a condition needs %d numbers 0 to 255, not %s" % (n, json.dumps(v)))
        return bytes(v)
    out = b"\xFE" if c.get("not") else b""
    if "tile" in c:
        return out + b"\x01" + numbers(c["tile"], 2)
    if "area" in c:
        if 0 in numbers(c["area"], 4)[2:]:
            raise ValueError("an area is at least 1 by 1 tile")
        return out + b"\x02" + bytes(c["area"])
    if "facing" in c:
        return out + b"\x08" + numbers(c["facing"], 2)
    if "flag" in c:
        flag, v = c["flag"], numbers([c.get("value", 0)], 1)
        if isinstance(flag, bool) or not isinstance(flag, int) or not 0 <= flag <= 1023 \
                or c.get("is", "=") not in COMPARE:
            raise ValueError('a flag condition is {"flag": 0-1023, "is": "%s", "value": 0-255}' % '" or "'.join(COMPARE))
        return out + bytes([3, COMPARE.index(c.get("is", "=")) << 4 | flag >> 6, (flag & 63) << 2]) + v
    if c.get("stopped"):
        return out + b"\x09"
    if "item" in c:
        if isinstance(c["item"], bool) or not isinstance(c["item"], int) or not 1 <= c["item"] <= 0x7FFF:
            raise ValueError("item is an item's number")
        return out + b"\x0A" + struct.pack("<HH", c["item"], 0)
    raise ValueError("no such condition: %s" % json.dumps(c))


def trigger_bytes(data):
    """The room's own triggers, as stored bytes."""
    out = []
    for i in range(len(decode_triggers(data))):
        at = end = struct.unpack_from("<H", data, 2 * i)[0]
        end += 3
        while data[end] != 0xFF:
            end += CONDITIONS[data[end]][0]
        out.append(bytes(data[at:end + 1]))
    return out


def flags_used(entry, triggered, triggers, table):
    used = set()
    for _, data, at, end in room_blobs({"entryScript": entry, "triggeredScripts": triggered}):
        for _, op, a in decode_script(data[at:at + script_end(data[at:end], 0, end - at)], SCRIPT_START, table):
            if op in (0x40, 0x41, 0x50, 0x51):
                used.add((a[0] & 0xF) << 6 | a[1] >> 2)
            elif op == 0x46:
                used.add(a[0] | a[1] << 8)
    for t in triggers:
        used.update((a[0] & 0xF) << 6 | a[1] >> 2 for c, a in decode_triggers(b"\x04\0\xFF\xFF" + t)[0][2] if c in (3, 15))
    return used


def edit_triggers(data, edits, scripts, entry, triggered, table, label):
    """The trigger part with a recipe's "triggers" applied: (part, tiles the
    walk map must mark, script changes to make: the flags of "once")."""
    own = trigger_bytes(data)
    gone, new, tiles, more, once = set(), [], set(), [], {}
    used = None
    for e in edits:
        if "remove" in e:
            if isinstance(e["remove"], bool) or not isinstance(e["remove"], int) or not 0 <= e["remove"] < len(own):
                raise ValueError("room %s has no trigger %r (it has %d)" % (label, e["remove"], len(own)))
            gone.add(e["remove"])
            continue
        run, conds = e.get("run"), e.get("if", [])
        if e.get("when") not in WHEN:
            raise ValueError('room %s: a trigger\'s "when" is "step" or "interact", not %r' % (label, e.get("when")))
        if isinstance(run, bool) or run not in scripts:
            raise ValueError("room %s: a trigger runs a triggered script of the room, not %r" % (label, run))
        kind = WHEN[e["when"]]
        try:
            body = b"".join(encode_condition(c) for c in conds)
        except ValueError as err:
            raise ValueError("room %s, new trigger: %s" % (label, err))
        places = [c for c in conds if not c.get("not") and ("facing" if kind == INTERACT else "tile") in c
                  or kind == STEP and "area" in c and not c.get("not")]
        if not places:
            raise ValueError("room %s: a trigger for %s" % (label, '"interact" needs a "facing" tile' if kind == INTERACT
                                                            else '"step" needs a "tile" or an "area"'))
        if e.get("once"):
            if run not in once:
                if used is None:
                    used = flags_used(entry, triggered, own, table)
                    used.update(c["flag"] for f in edits for c in f.get("if", []) if "flag" in c)
                flag = next((f for f in ONCE_FLAGS if f not in used), None)
                if flag is None:
                    raise ValueError('room %s: no free flag for "once"; use a flag condition and setFlag' % label)
                used.add(flag)
                once[run] = flag
                more.append((run, flag))
            body = encode_condition({"flag": once[run], "value": 0}) + body
        elif kind == STEP and not any("flag" in c for c in conds):
            # The game asks for step triggers again when a scene ends.
            raise ValueError('room %s: a "step" trigger needs "once": true or a flag condition, '
                             "or its script starts again for as long as Ashley stands there" % label)
        for c in places if kind == STEP else ():
            x, z, w, h = c["area"] if "area" in c else c["tile"] + [1, 1]
            tiles.update((tx, tz) for tx in range(x, x + w) for tz in range(z, z + h))
        new.append(bytes([kind]) + struct.pack("<H", 0x8000 | run) + body + b"\xFF")
    # The first that fits runs: new ones go before the game's own.
    all_ = new + [t for i, t in enumerate(own) if i not in gone]
    if len(all_) > TRIGGERS_MAX:
        raise ValueError("room %s would have %d triggers (%d at most)" % (label, len(all_), TRIGGERS_MAX))
    table_, body = [], b""
    for t in all_:
        table_.append(2 * len(all_) + 2 + len(body))
        body += t
    out = struct.pack("<%dH" % (len(table_) + 1), *table_, 0xFFFF) + body
    return out + bytes(-len(out) % 4), tiles, more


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
    """The triggered scripts part: [(number, offset)] of its events. A number
    can be free (offset 0, or the end of the data) with others after it."""
    out = []
    for i in range(script_slots(data)):
        off = struct.unpack_from("<h", data, 2 * i)[0]
        if 0 < off < len(data):
            out.append((i, off))
    return out


def script_slots(data):
    """The entries of the triggered scripts' offset table: it ends where the
    first event starts."""
    first = min(len(data), 32)
    i = 0
    while 2 * i + 2 <= first:
        off = struct.unpack_from("<h", data, 2 * i)[0]
        if off > 0:
            first = min(first, off)
        i += 1
    return i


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


def event_of_file(data):
    """The event an event file holds, without the zeros after it."""
    return data[:event_header(data)[0]]


def read_parts(disc, where, mod_dir=None):
    """The event parts of "ZONE/ROOM", or of "event/N" (that file alone);
    a mod's file if it has one. (name, parts)"""
    import modbuild
    a, b = where.split("/")
    if a == "event":
        name, folder = "%04d.EVT" % int(b), "EVENT"
    else:
        name, folder = modbuild.zone_room_files(disc, int(a))[int(b)], "MAP"
    path = os.path.join(mod_dir, name) if mod_dir else None
    data = open(path, "rb").read() if path and os.path.exists(path) else disc.read(*disc.folder(folder)[name])
    return name, {"trigger": b"", "event": int(b), "entryScript": event_of_file(data),
                  "triggeredScripts": b""} if a == "event" else room_parts(data)


def room_blobs(parts):
    """[(label, data, event offset, event end)] of a room's events."""
    if "event" in parts:
        return [("Event file %d" % parts["event"], parts["entryScript"], 0, len(parts["entryScript"]))
                ] if parts["entryScript"] else []
    blobs = []
    if parts["entryScript"]:
        blobs.append(("Entry script", parts["entryScript"], 0, len(parts["entryScript"])))
    ts = parts["triggeredScripts"]
    evs = events_of(ts)
    for i, off in evs:
        blobs.append(("Triggered script %d" % i, ts, off, min([o for _, o in evs if o > off] + [len(ts)])))
    return blobs


def room_json(parts, table):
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


def setting_lines(cmd, to=None):
    """to: where the command leads (a jump that can be aimed)."""
    out = ["F %s %d %d %d %s" % (s[0], get_setting(cmd, s), s[3], s[4], s[5]) for s in editable(cmd)[2]]
    return out + (["F to %d -255 65535 Goes on at" % to] if to is not None else [])


def ways(at, op, args, after):
    """What a command that steers the script does, for the editor's chart:
    (words, [(where it can go on: an offset, or -1 for the end, label)]), the
    straight way first (none: just on); None for other commands. after: the offset of the
    command that follows."""
    if op in END:
        return "end of the script", [(-1, "")]
    if op == 0xF6:
        return "end of this part", [(-1, "")]
    if op == 0x48:
        return "back to where the reset was asked", [(-1, "")]
    plain = {0x0D: lambda: "Start skips the scene from here on", 0x0F: lambda: "end of the skipped scene's part",
             0x46: lambda: "the switch flag is flag %d" % struct.unpack("<H", args),
             0x49: lambda: "counter %d = %d" % (args[0], args[1]),
             0xF4: lambda: ("stop part %d" if args[0] & 0x80 else "wait for part %d") % (args[0] & 3),
             0xF7: lambda: "next: event file %d" % struct.unpack("<H", args)}
    if op in plain:
        return plain[op](), []
    if op not in JUMPS:
        return None
    to = jump_target(at, op, args)
    if op in (0x40, 0x41):
        flag, test = (args[0] & 0xF) << 6 | args[1] >> 2, args[0] >> 4
        other = "%d" % args[2] if op == 0x40 else "flag %d" % ((args[1] & 3) << 8 | args[2])
        tests = COMPARE + (["has a bit of"] if op == 0x40 else [])
        return ("if flag %d %s %s" % (flag, tests[test], other) if test < len(tests) else "if (never true)",
                [(after, "yes"), (to, "no")])
    if op == 0x47:
        return "if the switch flag = %d" % args[0], [(after, "no"), (to, "yes")]
    if op == LOOP:
        return ("again, for ever", [(to, "")]) if args[0] == 0xFF else \
            ("again until counter %d is 0" % args[0], [(after, "done"), (to, "again")])
    if op == 0xF5:
        return "part %d starts beside this" % args[0], [(after, "part %d" % args[0]), (to, "goes on")]
    if op == 0x0E:
        return "if the scene was skipped", [(to, "no"), (after, "yes")]
    return "", [(to, "")]


def room_lines(parts, table):
    out = []
    for kind, event, conds in decode_triggers(parts["trigger"]):
        out.append("T %d %d %d" % (kind, (event & 0xF) if event & 0x8000 else -1, -1 if event & 0x8000 else event))
        for c, a in conds:
            out.append("K %d %s|%s" % (c, CONDITIONS.get(c, (0, "unknown %02x" % c))[1],
                                       a.hex() if a else "-"))
    for label, data, at, end in room_blobs(parts):
        out.append("S " + label)
        cmds = trim_padding(decode_script(data[:script_end(data, at, end)], at + 0x10, table))
        around = regions(cmds)
        for k, (p, op, args) in enumerate(cmds):
            out.append("C %d %d %s %s" % (p - at, -1 if op is None else op, "??" if op is None else table[op][1],
                                          args.hex() or "-"))
            if op is not None:
                out.append("N " + title(op, table))
            out.append("R " + ("-".join(map(str, around[p])) or "-"))
            if op is None or op in FLOW or op in END:
                out.append("L")  # cannot be removed
            after = cmds[k + 1][0] - at if k + 1 < len(cmds) else -1
            way = ways(p - at, op, args, after) if op is not None else None
            if way:
                out.append("Q " + way[0])
                out += ["W %d %s" % w for w in way[1]]
            if op in EDITABLE:
                out.append("E %s %s" % editable(bytes([op]) + args)[:2])
                out += setting_lines(bytes([op]) + args, jump_target(p - at, op, args) if op in AIMED else None)
        for i, t in enumerate(event_texts(data[at:end])):
            out.append("X %d %s" % (i, json.dumps(decode_text(t), ensure_ascii=False)))
    for op, cmd in ADDABLE.items():
        out.append("A %s %s" % EDITABLE[op][:2])
        out.append("N " + TITLES[op])
        out += setting_lines(cmd, 0 if op in AIMED else None)
    return "\n".join(out)


def kind_text(mask):
    return ", ".join(n for b, n in TRIGGER_KINDS if mask & b) or "none"


def event_lines(disc, table):
    """The event files that hold a script and what starts each: a room's
    trigger or script, or another event file."""
    import modbuild
    started, own = {}, {}

    def queued(parts):
        for _, data, at, end in room_blobs(parts):
            for _, op, args in trim_padding(decode_script(data[:script_end(data, at, end)], at + SCRIPT_START, table)):
                if op == QUEUE_EVENT:
                    yield struct.unpack("<H", args)[0]

    for n in range(EVENT_FILES):
        parts = own[n] = read_parts(disc, "event/%d" % n)[1]
        for e in queued(parts):
            started.setdefault(e, {})[-1, n] = True
    for z in range(256):
        for r, name in enumerate(modbuild.zone_room_files(disc, z)):
            if name is None:
                continue
            try:
                parts = room_parts(disc.read(*disc.map[name]))
            except (ValueError, struct.error):
                continue
            for e in [e for _, e, _ in decode_triggers(parts["trigger"]) if not e & 0x8000] + list(queued(parts)):
                started.setdefault(e, {})[z, r] = True
    out = []
    for n, parts in own.items():
        event = parts["entryScript"]
        if event:
            cmds = trim_padding(decode_script(event[:script_end(event, 0, len(event))], SCRIPT_START, table))
            text = decode_text((event_texts(event) or [b""])[0])
            out.append("V %d %d %s" % (n, len(cmds), json.dumps(text, ensure_ascii=False)))
            out += ["B %d %d" % by for by in sorted(started.get(n, {}))]
    return "\n".join(out)


def dump(disc, where, table):
    name, parts = read_parts(disc, where)
    print("%s (%s)" % (where if "event" in parts else "room " + where, name))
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
                print("  %04x  %-34s %02X %-28s %s" % (p - at, title(op, table), op, table[op][1], args.hex(" ")))
                if op in EDITABLE:
                    name, _, settings = editable(bytes([op]) + args)
                    values = ["%s %d" % (s[0], get_setting(bytes([op]) + args, s)) for s in settings]
                    if op in AIMED:
                        values.append("to %d" % jump_target(p - at, op, args))
                    print("        at %d %s: %s" % (p - at, name, ", ".join(values)))
        for i, t in enumerate(event_texts(data[at:end])):
            print("  text %d %s" % (i, json.dumps(decode_text(t), ensure_ascii=False)))


def all_parts(disc):
    """(zone, room, parts) of every room, then of the event files (zone -1)."""
    import modbuild
    for z in range(256):
        for r, name in enumerate(modbuild.zone_room_files(disc, z)):
            try:
                if name is not None:
                    yield z, r, room_parts(disc.read(*disc.map[name]))
            except (ValueError, struct.error):
                continue
    for n in range(EVENT_FILES):
        yield -1, n, read_parts(disc, "event/%d" % n)[1]


def verify(disc, table):
    rooms = events = scripts = commands = bad = texts = settings = 0
    unknown = {}
    for z, r, parts in all_parts(disc):
        rooms += z >= 0
        events += z < 0 and bool(parts["entryScript"])
        for kind, event, conds in decode_triggers(parts["trigger"]):
            for c, args in conds:
                if args is None:
                    bad += 1
                    print("room %d/%d: unknown trigger condition %02x" % (z, r, c))
        for _, data, at, end in room_blobs(parts):
            scripts += 1
            cmds = decode_script(data[:script_end(data, at, end)], at + 0x10, table)
            commands += len(cmds)
            places = {p - at for p, _, _ in cmds}
            for p, op, args in cmds:
                way = ways(p - at, op, args, p - at) if op is not None else None
                for to, _ in way[1] if way else []:
                    if to != -1 and to not in places:
                        bad += 1
                        print("room %d/%d: at %d a jump to %d, not a command" % (z, r, p - at, to))
                if op is None:
                    bad += 1
                    unknown[data[p]] = unknown.get(data[p], 0) + 1
                elif op not in TITLES and table[op][1] != "invalidOpcode":
                    bad += 1
                    print("room %d/%d: no plain name for %02X %s" % (z, r, op, table[op][1]))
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
    print("%d rooms, %d event files in use, %d scripts, %d commands, %d settings, %d texts; %d problems"
          % (rooms, events, scripts, commands, settings, texts, bad))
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
        dump(mpdtool.Disc(disc_path), argv[1], table)
    elif len(argv) == 2 and argv[0] in ("json", "lines"):
        parts = read_parts(mpdtool.Disc(disc_path), argv[1], mod_dir)[1]
        print(room_json(parts, table) if argv[0] == "json" else room_lines(parts, table))
    elif len(argv) == 1 and argv[0] == "events":
        print(event_lines(mpdtool.Disc(disc_path), table))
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
