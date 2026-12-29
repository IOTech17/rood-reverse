"""Room navigation for the test bot (bot.py): walks Ashley to a tile with a
path over the room's tile map, and explores a zone door by door.

The game state (bot_state.c, or the emulator bridge) gives the room's tile
map (only when it changes), its doors and Ashley's world position. Tiles are
TILE world units wide; a door is taken by walking onto its tile and on out
of the room.

The D-pad moves relative to the camera, which the bot cannot see: the
navigator learns the world direction of Up and Right by holding them for a
moment (on entering a room, or when the movement stops matching) and
derives the other directions from those two.
"""
import collections
import json
import math

TILE = 128
PROBE_FRAMES = 10      # frames a probe direction is held
PING_PONG = 8           # rooms entered alternating between the same two: stop going back
SHORT_VISIT = 300       # frames: a room left this soon, back to the room came from, ...
SHORT_VISITS_MAX = 4    # ... this many times in a row is not a goal any more (55/5)
STALE_MAX = 120         # frames after a room change the old room's data may still show
STEP_WALK = 12          # frames a plain walk to the next tile takes at most
TILE_GIVE_UP = 2        # step timeouts of tries (any start) before a tile counts as out of reach
PIT_FLOOD_MAX = 120     # a pit flood fill larger than this marks only the tile fallen through (15/8 torrent: 79, 15/6 floor: 209)
# Rooms whose pit is bigger than that (48/21 The Crumbling Market: ~140
# tiles at 0 between the ledges; one tile a fall, ngp14 fell 15 times
# walking toward door 0 and never got to its recipe).
PIT_FLOOD_ANY = {(48, 21)}
# Rooms to enter before the other new rooms from a room, from the
# walkthroughs: what lies beyond the others has no way back. 50/9: the
# Fern Sigil in 50/10 before 50/11 (from 50/11 on the door back to 50/9
# opens one way only; 50/20 needs the Sigil). 29/0 The Warrior's Rest:
# Keane's Crafts (44/0, Hagane tools) before Town Centre South (the bot
# carried loose STR 19-22 Hagane blades for 250000 frames past it).
# 53/2 The Ore Road: the east route (53/4 The Air Stirs) first; the west
# one ends in 53/12 The Dreamer's Climb on the bank "with the long jump",
# its door back shut (Ashley's jumps reach ~150-200, the island is 384 off).
DOORS_FIRST = {(50, 9): ((50, 10),), (29, 0): ((44, 0),), (53, 2): ((53, 4),)}
# Rooms entered only when no other work is left: one-way ways into rooms the
# bot cannot get out of yet. 51/3 Work, Then Die: the stairs from 48/19
# Hope Obstructed (no way back up) end in a drop to 51/4 Bandits' Hollow's
# floor, whose climb needs its crate broken (a crossbow; or the Imps). The
# walkthrough's first-play way into Bandits' Hollow is from the Mines B2
# side, at the top.
# 28/16 Destruction and Rebirth: a time challenge (the Dark Elemental in
# 20 s) that shuts both doors until won; walking in early (from 28/15)
# Ashley did 1-2 a hit to it, 53-59 a chain, and stayed shut in for 780000
# frames. The walkthrough comes here after Undercity East.
# 55/5 The Pear (Iron Maiden B1): the way west is a jump off the moving
# cloudstone at the last moment (its momentum added), the way back a crate
# pushed to the lip of the chasm, and up a rolled cube (walkthrough); the
# bot does none of these yet.
# 55/0 The Cage, the way into Iron Maiden B1 (optional): it goes down a
# drop at 55/2 Wooden Horse whose way back up is a cube-and-crate puzzle
# (walkthrough); without it g40 was shut in there from frame 300000 on,
# with the Laurel Sigil in hand and 24/5's door to the Arch Dragon open.
# 51/26 The Lunatic Veins: also a drop to 51/4's floor, whose way on is
# 51/7 Subtellurian Horrors' jump-grab off the moving cloudstone into the
# gap of a crate wall (walkthrough); g44 fell in there and was shut in on
# 51/4's floor (its climb's crate gone) from frame 86000 on.
# Rooms whose recipe ends the game (25/4's stairs start the final battle):
# their steps wait until no other work is left (final_ok), else a
# completion run would skip every optional room after reaching The Atrium.
FINAL_ROOMS = {(25, 4)}
SIGN_MIN = 0.9          # camera sign: consistency the winner needs
FINAL_AFTER = 3         # "no work left" rounds before final_ok anyway
# Iron Maiden B1: 55/2 Wooden Horse is a drop (its climb back is a cube
# puzzle), and below it the way on needs the Steel and Platinum Keys (55/16
# Hanging; the Platinum Key is the Damascus Crab's, 41/2, beyond City Walls
# East, which NG+ reaches through 32/11's door for the Mandrake Sigil, won
# in 55/1 before the drop). 55/0-55/1 are work at once, the drop last.
LATER_ROOMS = {(51, 3), (28, 16), (55, 2), (51, 26)}
# ...unless these items are carried (the drop is then the way on: im3 had
# both keys and went for 51/3 and 28/16 instead, then sat 500000 frames on
# 15/6's torrent).
LATER_UNTIL = {(55, 2): (462, 463)}  # Platinum Key, Steel Key
# Doors that open only from their other side (one-way, "won't be opened on
# your first play"): never taken from here, even when retrying failed doors
# (51/4 Bandits' Hollow (0, 2) to 51/25: from the top Ashley dropped to the
# floor to try it again, and was stuck down there).
SHUT_DOORS = {(51, 4): ((0, 2),)}
# Rooms whose far side is a dead end without an item: their recipe and these
# doors wait for it. 53/21 The Laborer's Bonfire: past the island, 53/22
# and the upper floor lead out only by the Melissa Sigil (474) door to
# 53/23, and there is no save point (ngp11, New Game+: the sigil not got
# yet, shut in the west part for 440000 frames). With it the walkthrough's
# way (key_door_rooms brings Ashley back).
# 53/28 Dust Shall Eat the Days: its cloudstone jump south is one-way into
# 53/29-53/31 (no save point), whose way out, 53/31's pier, needs a Faerie
# Wing (345; ngp12, New Game+: none left, shut in). A third field: the
# gate is off once that room is known (beyond the pocket).
ITEM_GATES = {(53, 21): (474, ((0, 11),)), (53, 28): (345, ((2, 13),), (30, 0))}
# Where a recipe's item is won when none is carried: rooms whose enemies
# drop it, gone round in turn (they come back when Ashley comes in again).
# Faerie Wing (345): "Win these from the Ichthious and Basilisk in the
# Snowfly Forest" (guide): 40/1 Which Way Home (Basilisks), 40/5 The
# Birds and the Bees (Ichthious). (ngp12, New Game+: the one wing went at
# 51/7, 53/31's jump needs another.)
ITEM_FARMS = {345: ((40, 1), (40, 5))}
# Boss rooms from the walkthroughs: bot.py readies Ashley in the rooms
# next to them (shield on, HP up) until the boss there is beaten.
# 50/6: the Wyvern's Fire Breath, 266-299 without a shield, took all of
# his 265 HP before the first hit.
BOSS_ROOMS = {(50, 6): "Wyvern", (51, 6): "Sky Dragon", (40, 22): "Earth Dragon", (40, 24): "Grissom",
              (22, 4): "Ifrit", (22, 6): "Marid", (22, 0): "Iron Crab", (24, 0): "Djinn",
              (24, 11): "Flame Dragon", (24, 1): "Lich", (24, 9): "Lich Lord",
              # The Paling (after The Atrium's stairs): Guildenstern, then
              # the dark angel, who hovers away between attacks (g53: given
              # up as "out of reach", Ashley wandered for 15000 frames).
              (27, 0): "Guildenstern", (27, 1): "Guildenstern"}
# Rooms a boss's death opens a way in (walkthrough), by boss room: they count
# as unfinished until Ashley is back in them, as their remembered map still
# has the way shut. Great Cathedral B1: Marid (22/6) starts the cloudstone
# elevator of 22/7 The Victor's Laurels up to Cracked Pleasures, the Iron
# Crab (22/0) the one of 24/8 Into Holy Battle (god33 had both beaten, saw
# both ways shut from before, and went back to town for 450000 frames).
# The Djinn (24/0) starts the cloudstone bridge of 24/5 The Poisoned Chapel.
# The Lich of 24/1 Monk's Leap gives the Laurel Sigil, for 24/5's far door.
UNLOCKS = {(22, 6): ((22, 7),), (22, 0): ((24, 8),), (24, 0): ((24, 5),), (24, 1): ((24, 5),)}
BOARD_FALLS = 8         # falls into the pit from a jump onto a cloudstone before that step is blocked
RETRY_EVERY = 20000     # frames between retries of failed doors when no work is left
TELEPORTS_PER_GOAL = 3  # teleports planned toward one key-door room per run
PLAN_MISS_MAX = 12      # failed crate searches per room and crate layout before giving up
STEP_TIMEOUT = 40      # frames without reaching the next tile: that step is blocked
DOOR_PUSH_FRAMES = 90  # frames pushing out of a door tile before giving up on it
BLOCKED = "5"

# D-pad bits as in bot.py (PsyQ PadRead order).
UP, RIGHT, DOWN, LEFT = 1 << 12, 1 << 13, 1 << 14, 1 << 15
# The 8 directions as (forward, right) amounts, in the camera's frame.
PAD_ANGLE = {UP: 0.0, UP | RIGHT: math.pi / 4, RIGHT: math.pi / 2, DOWN | RIGHT: 3 * math.pi / 4,
             DOWN: math.pi, DOWN | LEFT: -3 * math.pi / 4, LEFT: -math.pi / 2,
             UP | LEFT: -math.pi / 4}
PROBE_ORDER = [UP, RIGHT, DOWN, LEFT]
MIN_STEP = 3           # world units per frame that count as walking freely
DECAY = 0.9            # weight of older camera samples, per sample
SETTLE_FRAMES = 45     # frames to wait in a new room for its map
UI_TARGET = 2           # state "ui": the target sphere is open (bot.py)
PIT_FALL_Y = 1200       # Ashley's y (downward) past this: falling into a pit
CLIMB = 256            # highest step Ashley climbs by walking into it (measured)
CORNER_RISE = 64       # a diagonal step passes corners at most this much higher
JUMP = 384             # highest step tried with a jump (from a crate: 320 works)
CRATE_HEIGHT = 128     # a crate raises its tile by this much
MAX_CRATE_MOVES = 6     # crate put-downs per room before giving up on crate plans
STACK_MAX = 2           # plan_stack: crates per stack (a crate on a crate)
PUSHABLE = (0, 1, 2)    # cube types Cross pushes one tile (type 3 slides)
BREAKABLE = (2,)        # the wooden push crate (55/5: ~23 strikes on a type 1 cube, unbroken)
# Hand-written crate solutions for rooms the planner cannot solve (several
# crates working together), from the walkthroughs and the game's rules:
# ("push", crate, to, stand) / ("carry", crate, to, lift from, put down from).
RECIPES = {
    # 15/2 Priests' Confinement: the way to 15/3 (Alchemists' Laboratory,
    # Grimoire Halte) is a passage (4, 0)-(4, 2) at -640, over the floor
    # by the cabinet (2, 3)-(3, 3), -256 (384 up). Guide: "From the top of
    # this tall cabinet, you need to jump slightly left and then up so that
    # you turn in mid-air to face the wall"; VSW: a run-up from the far end
    # of the shelf. A leap from (2, 3) east (aimed at (6, 3)), Square at the
    # cabinet's edge, steered north at the passage once over its column.
    (15, 2): [("leap", (2, 3), (4, 2), 180, (6, 3), True)],
    # 13/3 Persecution Hall: the way to 13/5 (0, 3) is a ledge at -704
    # over the -256 raised floor (x 2-4). Guide: smash a crate of the stack
    # in the corner (three on (15, 2)) to pick off the top one, put it on
    # the step half as high as the raised floor ((5, 5), -128), climb onto
    # the step, lift it onto the raised floor, then under the doorway and
    # jump (from the crate, -384: 320 up).
    (13, 3): [("break", (15, 2), (14, 2)),
              ("carry", (15, 2), (5, 5), (14, 2), (6, 5)),
              ("carry", (5, 5), (4, 5), (5, 6), (5, 5)),
              ("carry", (4, 5), (2, 3), (4, 4), (3, 3))],
    # 13/10 The Bloody Hallway: roll the lower cube under the raised floor,
    # push the cube up there west until it drops by the crates (a step of
    # 128), put a crate by it, put a second on that, lift the second from
    # the cube onto the raised floor, carry it east down to the exit;
    # twice: two crates under the exit, then jump (640 = 256 + 384).
    (13, 10): [("push", (10, 2), (10, 3), (10, 1)), ("push", (10, 3), (10, 4), (10, 2)),
               ("push", (9, 4), (8, 4), (10, 4)), ("push", (8, 4), (7, 4), (9, 4)),
               ("push", (7, 4), (6, 4), (8, 4)),
               ("carry", (6, 6), (6, 5), (5, 6), (5, 5)),
               ("carry", (6, 3), (6, 5), (6, 2), (5, 5)),
               ("carry", (6, 5), (7, 4), (6, 4), (6, 4)),
               ("carry", (7, 4), (13, 3), (8, 4), (12, 3)),
               ("carry", (5, 3), (6, 5), (4, 3), (5, 5)),
               ("carry", (6, 5), (7, 4), (6, 4), (6, 4)),
               ("carry", (7, 4), (13, 3), (8, 4), (12, 3))],
    # 15/0 Prisoners' Niche: the barricade is 704 high, a jump-grab climbs
    # 384 (a 448 try from two crates failed): three crates high by it.
    # Walkthrough: break the end push crate, slide its neighbour to make a
    # base of three push crates, put both carry crates on it, stand in the
    # gap and stack one carry crate on the other. (Lifting the top of the
    # two carry crates standing on a push crate did not work.)
    (15, 0): [("break", (7, 5), (7, 6)), ("push", (7, 4), (7, 3), (7, 5)),
              ("carry", (7, 0), (7, 1), (6, 0), (6, 1)),
              ("carry", (7, 0), (7, 3), (6, 0), (6, 3)),
              ("carry", (7, 1), (7, 3), (7, 2), (7, 2))],
    # 15/8 Passage of the Refugees (after the Golem): the carry crate at
    # (4, 0) is under a push crate. Break the top one, put the carry crate
    # by the platform wall (5, 3) and jump-grab from it (384 up) to reach
    # the cloudstone across the torrent.
    (15, 8): [("break", (4, 0), (5, 0)), ("carry", (4, 0), (5, 3), (4, 1), (5, 2))],
    # 51/4 Bandits' Hollow (in from Work, Then Die by a one-way drop to the
    # floor (0)): up by (4, 4) (-384), the crate on (2, 4) (-640) and a
    # jump to the -1024 ledge; the top (-1536) by the exit (3, 8) is 512
    # above it, except (5, 5) at -1408 under a crate: break that crate from
    # (4, 5), then jump onto (5, 5) (384 up). Walkthrough: "shoot out or
    # spear the push crate that's wedged into a corner of the top ledge
    # ... the Imps will attack and destroy it" (from (4, 5) neither a sword
    # nor a polearm reached it; it broke once while Ashley fought an Imp).
    (51, 4): [("break", (5, 5), (4, 5))],
    # 51/28 Revelation Shaft (Mines B2, in at (0, 11) on the -896 ledge):
    # walkthrough: "push the crate over the edge and use a weapon to
    # destroy the top carry crate. Drop down onto the push crate and pick
    # up the remaining carry crate on the stack. Take it to the chasm's edge
    # and line it up with the high Cloudstone, then place the nearby carry
    # crate on top". The cloudstone stays at (12, 6), -896, over the chasm
    # (rows 5-9); its edge row 10 below it: two crates on (12, 10) (-640),
    # then BOARD_JUMPS north onto it.
    # 53/12 The Dreamer's Climb: on the central island, a blue magnetic cube
    # put on another hovers above it (walkthroughs: "a hovering edifice of
    # three cubes in height"; "climb onto the hovering cube and jump to the
    # closest ledge on the other side"). Actor type 5 is blue, 6 red: blue
    # on red glues (the first try put (9, 6) on red (9, 7): stuck there).
    (53, 12): [("carry", (9, 6), (8, 7), (8, 6), (8, 6))],
    # 53/21 The Laborer's Bonfire, from the east (53/16): the two blue cubes
    # stacked on the bank's edge, a jumping point hovering at -768 (the
    # walkthrough's); the leap from its west edge lands on the island
    # (9, 9) (exp/hopjump.py: ~400 diagonally; jumping before the edge
    # falls short); 3 of the stack's 6 crates broken (the bottom two are
    # "Cube Indestructable"), up on the 3 left and across to the west bank
    # (the navigator's gap jump). From the west: RECIPES_FROM.
    (53, 21): [("carry", (14, 11), (13, 11), (14, 12), (13, 12)),
               ("carry", (15, 11), (13, 11), (15, 12), (13, 12)),
               # god29's landing: straight west at full speed, Square 54
               # past the centre, steered at (9, 9) in the air.
               ("leap", (13, 11), (9, 9), 54, (9, 11)),
               ("break", (8, 9), (9, 9)), ("break", (8, 9), (9, 9)), ("break", (8, 9), (9, 9))],
    # 23/2 Light and Dark Wage War: the exit ledge is 448 above the middle
    # floor. Guide: the path along the side wall, "one long jump". Over
    # the one-tile gap from the entrance ledge, along column 2, then two
    # 5-tile gaps with a Faerie Wing each (as 53/31): (2, 12) -> (2, 17),
    # (4, 19) -> (9, 19) by the exit door. The guide's lever "to the left
    # of the exit" (it opens 23/4's door to 25/2) is no object but a map
    # trigger: Cross facing (3, 21), the wall south of that platform
    # (event 0x58; BOT_TRIGGERS=1 dumps a room's triggers).
    # 25/4 The Atrium: the stairs up to The Paling (final bosses) are a map
    # trigger, not a door: walking into x 10-11, z 2-3 (event 0x8000, once
    # flag 130 allows; BOT_TRIGGERS dump). No door left to explore there.
    (25, 4): [("check", (10, 2), 0)],
    (23, 2): [("leap", (4, 6), (2, 6)), ("runjump", (2, 12), (2, 17), 345),
              ("check", (3, 20), 2), ("runjump", (4, 19), (9, 19), 345)],
    # 24/12 The Melodics of Madness: up to the exit ledge (512 above the
    # pit) from a sliding cube at (3, 4) (a 384 jump). Cubes stack: one
    # in a hole is floor for the next (the guide's "bridge"). Found by
    # exp/solve2412.py (BFS over the cube moves, stacking on), worked
    # first time: the push crate east, the low cube north then west, the
    # high cube onto it, over the crate to (2, 7), down to (2, 5), east,
    # north against the ledge.
    (24, 12): [("push", (1, 8), (2, 8), (0, 8)), ("push", (3, 10), (3, 9), (3, 11)),
               ("push", (3, 9), (2, 9), (4, 9)), ("push", (2, 10), (2, 9), (2, 11)),
               ("push", (2, 9), (2, 7), (2, 10)), ("push", (2, 7), (2, 5), (2, 8)),
               ("push", (2, 5), (3, 5), (1, 5)), ("push", (3, 5), (3, 4), (3, 6))],
    # 53/28 Dust Shall Eat the Days: CS_LEAPS (on the cloudstone, off it
    # onto the far crates).
    (53, 28): [("csleap", (3, 3), (3, 9))],
    # 53/31 Tunnel of the Heartless: the exit's pier (6, 15) is 512 up,
    # across the pit from the central block, whose -512 edge has a
    # cube-shaped hole at (6, 10) (-384). Walkthroughs: fill it with the
    # push crate for the runway, or "just eat a Faerie Wing and jump from
    # where the push crate should go". The push crate's way round (guide:
    # frictionless cube to the wall, the other on top; the rolling cube off
    # the push crate into (2, 6), the second over it onto the floor; the
    # push crate along the wall's edge, pushed in from the cube stack, into
    # the hole): all 16 pushes as the guide (s5331, ngp12). The jump is
    # still the Faerie Wing's (item 345: "improve jumps"): without one,
    # off the filled hole at 18 a frame Ashley met the pier's face 140-270
    # below its top (one guide casts Invigorate there too).
    (53, 31): [("push", (7, 4), (7, 6), (7, 3)), ("push", (7, 7), (7, 6), (7, 8)),
               ("push", (1, 6), (2, 6), (0, 6)), ("push", (2, 7), (2, 6), (2, 8)),
               ("push", (2, 6), (2, 5), (2, 7)), ("push", (1, 6), (2, 6), (0, 6)),
               ("push", (2, 6), (2, 7), (2, 5)), ("push", (2, 7), (3, 7), (1, 7)),
               ("push", (3, 7), (4, 7), (2, 7)), ("push", (4, 7), (5, 7), (3, 7)),
               ("push", (5, 7), (6, 7), (4, 7)), ("push", (6, 7), (7, 7), (5, 7)),
               ("push", (7, 7), (7, 8), (7, 6)), ("push", (7, 8), (7, 9), (7, 7)),
               ("push", (7, 9), (7, 10), (7, 8)), ("push", (7, 10), (6, 10), (8, 10)),
               ("runjump", (6, 10), (6, 15), 345)],
    # 30/0 The Dark Coast: the narrow ledge (0, 8)-(0, 9) along the west
    # wall, 384 above the floor, past a dip (0, 6)-(0, 7) 128 lower.
    # Walkthrough: "jump from the very edge of the floor before it dips a
    # tile and you can just make it up onto the narrow platform": a leap
    # with a tile of run-up from (0, 4), Square 167 past its centre (z 743:
    # exp/walk34.py, JD 345 from (0, 8)'s centre, grabbed the ledge; from a
    # stop at (0, 5) the jump fell into the dip 3 times in 4, god24 replay).
    (30, 0): [("leap", (0, 4), (0, 8), 167)],
    # 30/2 Those who Drink the Dark: the chasm from the high column (3, 0)
    # (exp/walk34.py: Square at 470 from (7, 1)'s centre), then the crate
    # puzzle up to the 512-high exit ledge (9, 17)-(10, 18): a crate on the
    # raised floor at (9, 16), jumped from (a Faerie Wing does not reach the
    # ledge from the floor: 130 up). The guide's 30-odd moves, as found by
    # exp/solve302.py (BFS, the push rule above, pushes onto a crate and off
    # a stack's top as the guide does, wooden crates broken).
    # 30/4 The Resentful Ones (RPG Classics walkthrough VI; its "north" is
    # +z, "east" +x): puzzle 1: the numbered cubes as stops for the sliding
    # cube, which ends on (8, 6) with the stack's top crate on it.
    (30, 4): [("push", (4, 5), (4, 6), (4, 4)), ("push", (4, 6), (4, 7), (4, 5)),
              ("push", (4, 7), (3, 7), (5, 7)),
              ("push", (3, 3), (3, 4), (3, 2)), ("push", (3, 4), (4, 4), (2, 4)),
              ("push", (4, 4), (4, 3), (4, 5)),
              ("push", (2, 3), (3, 3), (1, 3)), ("push", (3, 3), (3, 6), (3, 2)),
              ("push", (3, 6), (8, 6), (2, 6)),
              ("push", (8, 5), (8, 6), (8, 4)),
              # "climb across the barrier": a running jump off the crate
              # over rows 7-8 onto the 576 plateau.
              ("leap", (8, 6), (8, 9), 54),
              # puzzle 2: the numbered cube as the stop of both sliding
              # cubes, the top crate onto them, then a diagonal jump from
              # (15, 13) (256 up) to the exit platform (576).
              ("push", (17, 11), (17, 12), (17, 10)), ("push", (17, 12), (16, 12), (18, 12)),
              ("push", (16, 12), (15, 12), (17, 12)), ("push", (15, 12), (14, 12), (16, 12)),
              ("push", (20, 12), (15, 12), (21, 12)),
              ("push", (14, 12), (14, 13), (14, 11)), ("push", (14, 13), (14, 14), (14, 12)),
              ("push", (20, 14), (15, 14), (21, 14)), ("push", (15, 14), (15, 13), (15, 15)),
              ("push", (15, 11), (15, 12), (15, 10)), ("push", (15, 12), (15, 13), (15, 11)),
              ("leap", (15, 13), (16, 15), 54)],
    (30, 2): [("leap", (3, 0), (7, 1), 100),
               ('break', (8, 8), (9, 8)),
               ('push', (8, 7), (8, 6), (8, 8)),
               ('push', (9, 4), (10, 4), (8, 4)),
               ('push', (9, 6), (8, 6), (10, 6)),
               ('push', (9, 10), (9, 11), (9, 9)),
               ('push', (8, 6), (8, 5), (8, 7)),
               ('break', (8, 6), (9, 6)),
               ('push', (9, 6), (10, 6), (8, 6)),
               ('push', (10, 4), (11, 4), (9, 4)),
               ('push', (8, 5), (8, 4), (8, 6)),
               ('push', (11, 4), (11, 5), (11, 3)),
               ('push', (8, 4), (8, 3), (8, 5)),
               ('push', (8, 3), (8, 2), (8, 4)),
               ('push', (8, 2), (9, 2), (7, 2)),
               ('push', (9, 2), (10, 2), (8, 2)),
               ('push', (10, 2), (10, 3), (10, 1)),
               ('push', (10, 3), (10, 4), (10, 2)),
               ('push', (10, 4), (10, 5), (10, 3)),
               ('push', (10, 5), (10, 6), (10, 4)),
               ('push', (10, 6), (10, 7), (10, 5)),
               ('push', (10, 6), (11, 6), (9, 6)),
               ('push', (11, 5), (11, 6), (11, 4)),
               ('push', (10, 7), (10, 8), (10, 6)),
               ('push', (11, 6), (11, 7), (11, 5)),
               ('push', (10, 8), (10, 9), (10, 7)),
               ('push', (11, 7), (10, 7), (12, 7)),
               ('push', (10, 9), (10, 10), (10, 8)),
               ('push', (10, 7), (10, 8), (10, 6)),
               ('push', (10, 10), (10, 11), (10, 9)),
               ('push', (10, 8), (10, 9), (10, 7)),
               ('push', (10, 11), (10, 12), (10, 10)),
               ('push', (10, 9), (10, 10), (10, 8)),
               ('push', (10, 10), (10, 11), (10, 9)),
               ('push', (9, 11), (10, 11), (8, 11)),
               ('push', (10, 11), (10, 12), (10, 10)),
               ('push', (10, 12), (9, 12), (11, 12)),
               ('push', (9, 12), (9, 13), (9, 11)),
               ('push', (9, 13), (9, 14), (9, 12)),
               ('push', (9, 14), (9, 15), (9, 13)),
               ('push', (9, 15), (9, 16), (9, 14)),
               ("leap", (9, 16), (9, 17))],
    (51, 28): [("push", (4, 11), (5, 11), (3, 11)), ("break", (5, 12), (4, 12)),
               ("carry", (5, 12), (12, 10), (5, 11), (12, 11)),
               ("carry", (10, 13), (12, 10), (11, 13), (12, 11))],
    # 50/8 The Fruits of Friendship (after the Wyvern): across on the
    # cloudstone, the exit (13, 2) is on a ledge 512 above the floor, from
    # x 9. Walkthrough: "move the top push crate out and to the wall".
    # From the raised tile (4, 0) (128 up: the middle crate's level) push
    # the stack's two push crates off the fixed bottom one, south, then
    # along the floor to the ledge's wall: two crates high (256, climbed),
    # then 256 more up onto the ledge.
    (50, 8): [("push", (4, 1), (4, 2), (4, 0)), ("push", (4, 2), (5, 2), (3, 2)),
              ("push", (5, 2), (6, 2), (4, 2)), ("push", (6, 2), (7, 2), (5, 2)),
              ("push", (7, 2), (8, 2), (6, 2))],
    # 50/18 Clash of Hyaenas: the same room shape; the exit ledge (from x
    # 9) is 512 up. Walkthrough: "hack away three of the crates before
    # sliding the last one to the wall": strikes from the floor break the
    # bottom crate of the four on (5, 3), then three pushes east; from the
    # crate (128 up) a 384 jump onto the ledge. First the top crate of the
    # pair on (1, 11) goes to the pit's edge: the jump onto the cloudstone
    # (BOARD_JUMPS) needs the height.
    (50, 18): [("carry", (1, 11), (2, 9), (2, 11), (2, 10)),
               ("break", (5, 3), (4, 3)), ("break", (5, 3), (4, 3)), ("break", (5, 3), (4, 3)),
               ("push", (5, 3), (6, 3), (4, 3)), ("push", (6, 3), (7, 3), (5, 3)),
               ("push", (7, 3), (8, 3), (6, 3))],
}
# Crates a recipe stands on or stacks onto that no step moves: gone (a
# strike at an enemy breaks crates), the crates are reset first.
# 15/0: the push crates on (7, 1) and (7, 2) are the base of three
# (Ashley stands on (7, 2) to put the last carry crate 256 up).
RECIPE_BASES = {(15, 0): ((7, 1), (7, 2))}
# A "csleap" recipe step: onto a moving cloudstone and off it, timed on its
# position (53/28 Dust Shall Eat the Days; walkthrough: "use the
# Cloudstone's forward momentum ... jump from it while it moves down-forward").
# Its loop (~264 frames): at x 192 and 448 it rises from (y 128, z 704) to
# (512, 576), next to the north bank, and comes back. Ashley waits at the
# bank's edge (stand), jumps on (Square, the direction held "board" frames)
# when it passes y "on" rising at x "x", walks to "spot" off its centre, and
# jumps toward the far side when it is back under y "off", falling: the
# flight ends on the ledge of row 9 (grabbed) and up on the (3, 9) crates
# (exp/csjump.py: from z 660 to 1098, then -640 on (3, 9)).
CS_LEAPS = {(53, 28): dict(stand=(446, 470), x=448, on=440, board=8, spot=(-50, 60), off=500,
                           pad=(0, 1))}
# A "csrun" recipe step: across a pit westward on a chain of cloudstones
# shuttling east-west on row z, then a jump off the last one with its
# momentum. 23/4 The Heretic's Story: stones 1 (x 1728-1984), 2 (1344-1600)
# and 3 (960-1216, fast) restart together each time the room is entered;
# 1's west stop meets 2's east stop, 2's west stop meets 3's east stop.
# Ashley waits on the bank at x "bank", walks onto stone "first" at its
# east stop, steps onto each next stone ((index, the current stone's stop,
# the next one's stop, "edge", "tol"): the current one at its stop and the
# next one coming within "tol" (a frame's travel) of its own, or there;
# their stops only meet every few hundred frames, the stone waited on is
# ridden meanwhile at "edge" from its centre on the way's side), and jumps (Square, west held "jh" frames)
# when the last one, moving west, is at or west of "jx" (exp/cross234.py:
# lands at x 196 on the west bank's door tile).
CS_RUNS = {((23, 4), "west"): dict(dir=-1, z=1600, y=256, bank=2112, first=(1, 1984),
                                   chain=[(2, 1728, 1600, 50, 16), (3, 1344, 1216, 50, 32)],
                                   jx=1100, jh=30),
           # Back east (from 24/15): a Faerie Wing, the run-up from x 300
           # started when stone 3, coming west, is at 1088, Square at x 470:
           # on stone 3 at its west stop (exp/back234.py; without the wing
           # 55 short). Then the meetings the other way, off stone 1 at
           # its east stop onto the bank.
           ((23, 4), "east"): dict(dir=1, z=1600, y=256, bank=300, wing=True,
                                   first=(3, 1088), jump_on=488,
                                   chain=[(2, 1216, 1344, 50, 16), (1, 1600, 1728, 50, 8)],
                                   exit=1984)}
# Recipes for a room entered by a given door tile (instead of RECIPES):
# 53/21 from the west door (back from 53/22, the crates back to 6): two
# crates broken with a spear's reach across the pit (4 left, -640), then
# the navigator's gap jumps onto them and on to the upper floor (6, 7).
RECIPES_FROM = {
                # 15/3 Alchemists' Laboratory: the chest (Grimoire Halte) on
                # the -608 shelf (7, 0), opened from (6, 0), -512; the shelf
                # is 512 over the floor, the bookcases 3 tiles south (guide:
                # "jumping from bookcase to bookcase"): a Faerie Wing leap
                # from (5, 4), -384, north onto (5, 0) (as 48/21's ~430).
                ((15, 3), (4, 15)): [("runjump", (5, 4), (5, 0), 345)],
                ((15, 3), (0, 9)): [("runjump", (5, 4), (5, 0), 345)],((53, 21), (0, 11)): [("break", (8, 9), (6, 9)), ("break", (8, 9), (6, 9))],
                # 48/21 The Crumbling Market from 48/23 (south-west ledge):
                # the Gold Key (461, five doors in NG+) chest on the east
                # ledge, ringed by gust traps; the guide: "jump across via
                # that central island, using Invigorate if necessary". Two
                # 3-tile gaps (~430 from take-off), the lower floor 640 down.
                ((48, 21), (4, 18)): [("runjump", (6, 14), (10, 14), 345),
                                      ("runjump", (11, 14), (15, 14), 345)],
                # 23/4 from 23/5 (east): the cloudstone run west to the
                # Calla/475 door (0, 12) (CS_RUNS).
                ((23, 4), (19, 12)): [("csrun", (16, 12), (1, 12), "west")],
                ((23, 4), (0, 12)): [("csrun", (2, 12), (16, 12), "east")],
                # 53/28 from the south (back from 53/29): the cloudstone jump
                # is from the north bank only (god23 tried it for 850000 frames).
                ((53, 28), (2, 13)): [],
                # 30/0 from 30/1 (south): the ledge is walked up from there
                # ((0, 11)-(0, 10)); the north leap missed 3 times and was
                # given up for later visits from the north (god25).
                ((30, 0), (4, 19)): [],
                # 23/3 Abasement from Above from 24/13 (south balcony, -512):
                # the side door (0, 10) to 24/11 (Flame Dragon, Calla Sigil)
                # is on the west ledge, -512, over the hall 512 down; a
                # diagonal leap of 3 tiles from the balcony's corner
                # (walkthrough: "make the jump quite easily from this side").
                ((23, 3), (7, 20)): [("leap", (6, 14), (3, 11), 54)],
                # And back from 24/11 (the guide's way to 24/6 Sin and
                # Punishment after the Liches): from the ledge's corner
                # south-east, steered at the balcony over its row, a ledge
                # grab (exp/back233.py).
                ((23, 3), (0, 10)): [("leap", (3, 12), (6, 14), 54, (5, 14), True)],
                # 23/1 He Screams for Mercy from 24/10 (Monk's Leap, Laurel
                # Sigil): the north part (row 2, column 7 rows 4-6, -512) is
                # entered by a 512 drop off the middle's rim; back is the
                # guide's "nasty jump": across row 2's two gaps, then west
                # off (7, 6) past the rim's corner (5, 7), steered at (4, 7)
                # once over its column; short of it, Ashley grabs its ledge
                # and climbs up (exp/steer231.py). Then (only when 24/9 is
                # wanted: recipes run from try_plan) the other "nasty jump",
                # to the door to 24/9 (Lich Lord): from the south part
                # (dropped into off the rim (7, 13)), west off (7, 16), steered
                # at (4, 18) over its column, the same ledge grab
                # (exp/south231.py).
                ((23, 1), (2, 0)): [("leap", (4, 2), (6, 2), 54), ("leap", (7, 2), (7, 4), 54),
                                    ("leap", (7, 6), (4, 7), 54, (4, 6), True),
                                    ("leap", (7, 16), (4, 18), 54, (4, 16), True)],
                ((23, 1), (9, 10)): [("leap", (7, 16), (4, 18), 54, (4, 16), True)],
                # From 24/9 (the SW ledge): north-east onto the south part,
                # then the mirror of the north part's way back (exp/back231.py).
                ((23, 1), (2, 20)): [("leap", (4, 18), (7, 16), 54, (6, 16), True),
                                     ("leap", (7, 14), (4, 13), 54, (4, 14), True)]}
STEER_IN = 40           # a "steer" leap turns once this far inside the target's column or row
ENTRY_LOOK = 120        # frames after entering to find the door came in by (RECIPES_FROM)
PUSH_DEPTH = 12         # plan_push: most pushes searched for one crate
MAX_PUSHES = 30         # pushes per room before giving up on push plans
CARRY_CLIMB = 64        # highest step Ashley takes carrying a crate (9/12: 128 is too much)
LIFT_CLEAR = 160        # wait at least this far from the centre of a platform above Ashley
PLATFORM_TIMEOUT = 900  # frames to wait for a cloudstone step before giving up on it
SQUARE = 1 << 7        # jump (out of battle mode)
CROSS = 1 << 6         # open a door / lift a crate (out of battle mode)
ROLE_LEVER = 8         # actor role of a lever (9/11: opens the exit door for ~2 s)
HIDDEN_ROLE = 0x8000   # actor role bit: not a target yet (146C.c target search)
UI_EVENT = 3           # a scene plays (ui value)
LEVER_FRAMES = 240     # frames of Cross presses at a lever before calling it pulled
CIRCLE = 1 << 5        # draw the weapon; with it drawn, target then strike
UP = 1 << 12           # in the target sphere: next target (Down, Left too; not Right, L1, R1)
BREAK_PERIOD = 90      # frames per strike attempt at a crate
DOOR_OPEN_FRAMES = 150  # frames to spend opening a door before giving up on it
# A message right after Cross on a door ("The door will not open from this
# side!", 48/16 -> 48/15): the frames under the message do not count
# against DOOR_OPEN_FRAMES, and drifting off the tile restarted the step,
# so ngp13 tried it for 100000+ frames. This many refusals: given up.
DOOR_REFUSALS = 3
CHEST_TIMEOUT = 300     # frames trying to open a chest before giving up on it
CHEST_BELOW = 96        # a chest opens with Ashley's feet this far below its top
IDLE_RETRY = 60         # frames between looks for a goal when there is none
JUMP_LINE = 32          # a jump-grab starts this close to the tile's middle line
JUMP_TIMEOUT = 150      # frames of jump attempts at a ledge before giving up on it
# Gap jump (9/13, recorded from a person's play): walking toward a drop,
# Ashley stops at its edge; Square with the direction still held leaps
# ~200 units at walking speed and grabs a ledge up to 256 above, two tiles
# past the drop edge (the east ledge (10,9) to the terrace (7,9)).
GAP_TILES = (2, 3, 4)   # target distance in tiles (straight)
GAP_LONG = 4            # this far only to a tile no higher than the start, and
                        # only when no other path exists (find_path): 34/0 Dinas
                        # Walk, 3 holes: Square at the edge, still moving, flies
                        # ~360 and grabs the far edge (exp/walk34.py)
GAP_UP = 256            # highest target above the start
# Rooms where a two-tile gap jump goes higher (53/12 The Dreamer's Climb:
# off the hovering cube (8, 7), -512, Ashley grabs the catwalk (8, 9), -896,
# and climbs up; exp/walk34.py, Square ~20 before the edge).
GAP_UP_ROOM = {(53, 12): 384}
GAP_LONG_UP = 64        # a GAP_LONG jump's highest target above the start (32/10 Forcas
                        # Rise: the walkthrough's leap across the rooftops, -704 -> -768)
GAP_DIAG_RUN = 24       # a diagonal gap jump: pressed this far past the tile's centre
GAP_DIAG_BACK = 40      # ...after a run-up from this far behind it
GAP_DOWN = 256          # deepest target below the start (40/23: onto a rock 128 down)
GAP_DROP = 128          # the tiles crossed are at least this much lower
GAP_STILL = 3           # frames standing still at the edge before the jump
GAP_AIR = 60            # frames from the jump to standing on the target (27 measured)
GAP_LAND_ABOVE = 64     # Ashley this far above the target tile is still in the air
GAP_FAILS = 3           # falls off one gap jump before it is blocked
GAP_RETRY = 10          # frames after the press still on the start tile: not jumped
# Ashley's facing for a straight jump along each world axis (measured in
# 9/13: west 1024, east 3072; 38C1C.c facing, 0-4095).
GAP_FACING = {(-1, 0): 1024, (1, 0): 3072, (0, -1): 0, (0, 1): 2048,
              (-1, -1): 512, (-1, 1): 1536, (1, 1): 2560, (1, -1): 3584}
GAP_FACING_ERR = 128    # facing error that still jumps straight enough
GAP_PAD_TRIES = (1, -1, 2, -2, 0)  # D-pad neighbours to try when facing off the line


# Jumps onto a moving cloudstone from a tile beside its track: {room:
# [(tile, platform, (dx, dz))]}, taken only with a crate on the tile.
# 50/18 Clash of Hyaenas: the platform runs east-west on row 5, the south
# floor ends at row 9; from the floor edge a jump lands 44 short of it
# (measured, exp/jump18b.py), from a crate it reaches.
# The 4th field: a crate needed on the tile. Back from the north side
# (50/19 is a dead end without the Fern Sigil): from (3, 3) south onto the
# platform at its east stop, the reverse of the gap jump (3, 5) -> (3, 3).
BOARD_JUMPS = {(50, 18): [((2, 9), 0, (0, -1), True), ((3, 3), 0, (0, 1), False)],
               (51, 28): [((12, 10), 0, (0, -1), 2 * CRATE_HEIGHT)],
               # 51/7: the platform shuttles z 1344-1600 without stopping
               # (docked 1 frame at each end): jump on from the bank's
               # middle row as it passes.
               (51, 7): [((3, 11), 0, (1, 0), False)],
               # 55/13 Burning: the lift at (5, 2) stops level with the east
               # floor and 192 above it; from (10, 2), 4 tiles of chasm, the
               # jump at the upper stop fell short every time, at the lower
               # one it lands (guide: "at the nadir of its cycle ... even
               # without a crate"; the push crate slides into the pit).
               # A 5th field: only these stops.
               (55, 13): [((10, 2), 0, (-1, 0), False, (0,))]}
# Elevator doors whose lift is not over the door tile: {room: {door tile:
# (platform, stop)}}: that door is reached by riding to that stop. 24/2:
# Ashley is let off on (13, 4), the lift hangs over (14, 4) and goes up
# to 25/0 from its upper stop; walking onto (13, 4) does nothing.
LIFT_DOORS = {(24, 2): {(13, 4): (0, 1)}}
# 24/2's lift stops 512 above the floor at its lowest (Ashley rides it
# down and is let off): grabbed from the crate beside it (BOARD_GRABS), 384
# up; walking to the crate's edge for a running jump, he walked off it.
# Cloudstones grabbed from below: {room: [(tile, platform)]}. A jump
# straight up from the tile's centre, then the platform's way held: Ashley
# catches its edge and climbs on (a running jump passes under it).
# 24/13 Free from Base Desires: the lift to 23/5 waits at -1024 over
# (9, 3), 384 over the boxes (10, 3) (guide: "jump to the Cloudstone from
# the tall boxes"; exp/lift.py: Square, the pad from 4 frames later).
# A 3rd field: frames after Square before the pad (GRAB_PAD_DELAY): 24/2's
# lift, 384 over the blue cube by the wall (the guide's way out), was
# caught with 8 (exp/grab242.py; 0, 2, 4: the jump peaked under it).
BOARD_GRABS = {(24, 13): [((10, 3), 1)], (24, 2): [((15, 4), 0, 8)]}
GRAB_PAD_DELAY = 4      # frames after the Square press before the pad is held
GRAB_HOLD = 30          # frames the pad is held toward the platform  # (RECIPES: two crates
               # there; from one, -512, the jump peaked at -647 under its -896)
# Rooms whose cloudstone never waits at its stops (51/7 Subtellurian
# Horrors: it shuttles its 256 in ~32 frames, docked a frame or two): a jump
# off it is timed on the move (moving_jump), not from a docked platform.
# 55/5 The Pear: the platform waits at its stops but runs north-west, the
# jump goes west, 5 tiles to the far bank (guide: "making your leap at the
# very last moment, just before it stops moving"): from the stopped platform
# Ashley only caught the ledge's edge, or fell (exp/pear.py).
MOVING_JUMPS = {(51, 7), (55, 5)}
GAP_TILES_ROOM = {(55, 5): (2, 3, 4, 5)}
MOVING_JUMP_ITEM = {(51, 7): 345}  # an item used before such a jump (Faerie Wing)
MOVE_EDGE = 40          # this far from the platform's centre: at its edge (51/7: he stops at 46-58)
MOVE_WINDOW = 48        # Ashley this close to the target's line to jump
BOARD_FLIGHT = 24       # frames from the press to the platform's edge
BOARD_FLIGHT_ROOM = {(51, 7): 12}  # (51/7: the bank's edge is 64 from the platform's:
                                   # over its centre 11 frames after the press)
BOARD_WINDOW = 28       # platform centre this close to the jump line at landing
BOARD_TRIES = 3         # falls before the jump is given up
LIFTABLE = (4, 5, 6)    # cube types Cross lifts (38C1C.c func_800A3E6C)
PLAN_TIMEOUT = 1800     # frames for one crate plan
RECIPE_STARTS = 8       # starts of a room's recipe without finishing it before it is given up
# Facing quadrants (38C1C.c func_800A38E0) and the tile step in front.
QUAD_STEP = {0: (0, -1), 1: (-1, 0), 2: (0, 1), 3: (1, 0)}


def quadrant(facing):
    return ((facing + 512) & 0xFFF) // 1024


def locked(door):
    """True when the game will not let Ashley through the door yet (its
    unlock flag is below its unlock value)."""
    return len(door) > 5 and door[5] == 1


CHEST_KEY = 465  # item id (MENU/ITEMNAME.BIN)
UNLOCK = 0x5C    # the Unlock spell (vs_main_actions): opens a chest's magic seal
POISON = 1 << 14  # status bit (bot.py POISON)


class Room:
    def __init__(self):
        self.w = self.h = 0
        self.tiles = ""
        self.doors = []
        self.chests = []
        self.heights = []            # floor height per tile (negative is up)
        self.reset_wanted = False    # leave and come back: the crates go back in place
        self.reset_done = False
        self.objects = {}            # (x, z) -> extra height of a crate there
        self.cloudstones = []        # moving platforms, as in the state
        self.lockdoors = []          # door objects: [x, z, lock state, key item]
        self.crates = []             # crate actors as in the state (not the carried one)
        self.failed_plans = set()    # crate plans that did not work
        self.recipe_step = 0         # next step of this room's RECIPES entry
        self.recipe_starts = 0       # starts of its recipe not finished (RECIPE_STARTS: given up)
        self.entry_door = None       # door tile Ashley came in by (RECIPES_FROM)
        self.crate_moves = 0         # crates put down in this room (cap: MAX_CRATE_MOVES)
        self.pushes = 0              # crates pushed in this room (cap: MAX_PUSHES)
        self.blocked_steps = set()   # ((x, z), (x, z)) learned to be impassable
        self.failed_doors = set()    # door indexes that could not be taken
        self.pong_doors = set()      # doors back in a ping-pong (navigator PING_PONG)
        self.unreachable = set()     # door indexes with no path (until the room changes)
        self.visited = set()
        self.controlled = False      # Ashley had free control here
        self.traps = set()           # tiles where HP dropped with no enemy alive
        self.pits = set()            # holes (also in traps): never crossed
        self.levers = []             # [((x, z), y)] lever objects (actors with role 8)
        self.levers_done = set()     # lever tiles already pulled
        self.key = None              # (zone, room)
        self.board_fails = 0         # BOARD_JUMPS falls
        self.board_falls = 0         # falls into the pit from a BOARD_JUMPS jump (BOARD_FALLS)
        self.gap_fails = {}          # (start, target) of a gap jump -> falls short of it (GAP_FAILS)

    def walkable(self, x, z):
        if not (0 <= x < self.w and 0 <= z < self.h):
            return False
        return self.tiles[(z * self.w + x) * 2] != BLOCKED

    def floor(self, x, z):
        """The tile's floor height from the room's map (no crates), or None."""
        if not self.heights or not (0 <= x < self.w and 0 <= z < self.h):
            return None
        v = self.heights[z * self.w + x] & 0x7FFF
        return v - 0x8000 if v >= 0x4000 else v

    def height(self, x, z):
        """Height Ashley stands at on a tile (negative is up), crates included."""
        # (Off the map: a tile from the room before, just after a teleport;
        # ngp8, 51/4: IndexError in plan_push.)
        inside = self.heights and 0 <= x < self.w and 0 <= z < self.h
        v = self.heights[z * self.w + x] & 0x7FFF if inside else 0
        if v >= 0x4000:
            v -= 0x8000
        return v - self.objects.get((x, z), 0)


class Navigator:
    def __init__(self, log):
        self.log = log
        self.rooms = collections.defaultdict(Room)
        self.update_key = None    # room key of the last update (room-change frame: stale data)
        self.stale_until = None   # (Ashley's position at the room change, last frame) while stale
        self.stale_map = None     # a map seen while stale, after the change's first frame
        self.probe_last, self.probe_flip, self.probe_flip_at = None, 0, -10 ** 9  # probe()
        self.step_from = set()    # tiles the current step was tried from
        self.step_tries = collections.Counter()  # tile -> frames of tries past STEP_WALK (this room)
        self.links = {}           # (room, door index) -> room it leads to
        self.acc = {1: (0.0, 0.0, 0.0), -1: (0.0, 0.0, 0.0)}  # camera samples per sign
        self.sign = None
        self.cam_yaw = None  # the game's camera yaw (state "cam"), when the build sends it
        self.seen_dirs = set()
        self.prev_pos = None
        self.frame = 0
        self.entered = 0          # frame the current room was entered
        self.door_press = None    # (door tile, frame) of the last Cross on a door step
        self.msg_frame = -1       # last frame bot.py saw the message box (UI_MESSAGE)
        self.door_refused = collections.Counter()  # door tile -> messages after Cross, this visit
        self.riding = None        # ("cs", platform, stop) while on a cloudstone
        self.plan = None          # crate plan being carried out (see plan_crate)
        self.hidden = False       # the room has enemies not targetable yet
        self.route_want = None    # door of a known room on the route, out of reach
        self.final_ok = False     # FINAL_ROOMS recipes allowed (no other work left)
        self.no_work_rounds = 0   # "no work left" retries so far
        self.route_keep = None    # door route_to_unfinished chose in this room visit
        self.reach_memo = {}      # route_reached: (room, entry, door) -> reachable, other rooms
        self.bounce = None        # room left only to reset its crates: go straight back
        self.came_from = None     # room before the current one
        self.hops = []            # the last PING_PONG rooms entered
        self.short_visits = {}    # room -> in-and-straight-back-out visits in a row
        self.dead_rooms = set()   # rooms bounced off SHORT_VISITS_MAX times: not goals (this run)
        self.max_up = JUMP        # highest step a path may take (CLIMB: no jumps)
        self.items = set()        # ids of the misc items carried (keys, sigils)
        self.break_failed = False  # a crate plan timed out striking a crate
        self.farm = None           # (item, room needing it): ITEM_FARMS rounds until it is carried
        self.farm_back = None      # the room to go back to once the farmed item is carried
        self.want_item = None      # an item id for bot.py to use (a "runjump" step: Faerie Wing)
        self.item_used = None      # (item, frame) when it was used
        self.flags = b""          # vs_main_stateFlags (the state sends them on change)
        self.no_plan = None       # situation in which plan_crate found nothing
        self.last_hp = None
        self.chests_done = set()  # (room, chest flag) given up on
        self.chests_sealed = set()  # of those, sealed by magic: again once Unlock is learned
        self.can_unlock = False   # Unlock learned (state "learned")
        self.save_tiles = {}      # room -> tile of its save point, once stood on
        self.save_points = []     # state save_points: the teleport list [[id, state, zone, room], ...]
        self.teleport_want = None  # save point id to teleport to (bot.py teleport job)
        self.save_out_of_reach = set()  # rooms whose save point bot.py found beyond pits
        self.chests_looted = set()  # (room, flag) opened by bot.py, items maybe left (bag full)
        self.teleport_failed = set()  # save point ids a teleport to failed (this run)
        self.stall_tp_frame = -RETRY_EVERY  # last teleport_plan with no work on foot
        self.teleports_for = {}   # key-door room -> teleports planned toward it (this run)
        self.big_hits = {}        # bot.py: enemy model ids present -> biggest hit on Ashley
        self.path = []
        self.goal = None          # ("door", index) or ("tile", (x, z))
        self.step_start = None    # (tile, frame) the current step began
        self.push = None          # (door index, frame, pad) while walking out of a door
        self.gap = None           # (start tile, last position, still frames) in a gap jump
        self.last_room = None
        self.last_door = None     # (room, door index) last taken
        self.idle_until = 0       # nothing to do: frame of the next look
        self.fights_open = set()  # rooms whose fight bot.py gave up (kept in the memory)
        self.last_fall = None  # frame of the last fall into a new pit (bot.py: chases)
        self.plan_failed = set()  # rooms where no crate plan reached the way on (this run)
        self.plan_failed_entry = {}  # room: the door tile Ashley came in by then
        self.bosses_done = set()  # BOSS_ROOMS whose boss is beaten (bot.py)
        self.unlocked = set()     # UNLOCKS rooms not entered since their boss fell
        self.retry_frame = -10 ** 9  # last time failed doors and blocked steps were cleared
        self.plan_misses = {}     # crate layout -> failed plan searches (PLAN_MISS_MAX)
        self.fights_skip = set()  # ... given up in this run (not worth going back yet)
        self.falling = False      # Ashley below every floor (a fall) last frame
        self.later_ok = False     # frame since LATER_ROOMS count as work (nothing else left), or False
        self.boss_ready = True    # bot.py: HP and MP full (a boss room's door waits for it)
        self.boss_wait = False    # standing still until boss_ready
        self.goal_room = None     # (zone, room) to walk to through known rooms (--goal-room)
        self.goal_rooms = []      # the next ones, in order

    # -- memory across runs ------------------------------------------------
    ROOM_FIELDS = ("w", "h", "tiles", "heights", "doors", "lockdoors", "chests", "cloudstones",
                   "controlled")

    def dump(self):
        """What the navigator learned, as JSON-able data (rooms, traps,
        links, chests given up on)."""
        return {"rooms": [[list(k), dict({f: getattr(r, f) for f in self.ROOM_FIELDS},
                                         traps=sorted(r.traps), pits=sorted(r.pits),
                                         crates=r.crates,
                                         objects=[[t[0], t[1], h] for t, h in r.objects.items()])]
                          for k, r in self.rooms.items()],
                "links": [[list(k[0]), k[1], list(v)] for k, v in self.links.items()],
                "chests_done": [[list(k), f] for k, f in self.chests_done],
                "chests_sealed": [[list(k), f] for k, f in self.chests_sealed],
                "save_tiles": [[list(k), list(v)] for k, v in self.save_tiles.items()],
                "big_hits": [[sorted(k), v] for k, v in self.big_hits.items()],
                "fights_open": [list(k) for k in sorted(self.fights_open)],
                "bosses_done": [list(k) for k in sorted(self.bosses_done)],
                "unlocked": [list(k) for k in sorted(self.unlocked)]}

    def load(self, data):
        for k, fields in data.get("rooms", []):
            room = self.rooms[tuple(k)]
            # (key: BOARD_JUMPS/BOARD_GRABS steps count in routes planned
            # through rooms not entered yet in this run)
            room.key = tuple(k)
            for f, v in fields.items():
                if f == "objects":  # crates as last seen (route planning)
                    v = {(t[0], t[1]): t[2] for t in v}
                elif f in ("traps", "pits"):
                    v = {tuple(t) for t in v}
                setattr(room, f, v)
        for room_key, i, dest in data.get("links", []):
            self.links[(tuple(room_key), i)] = tuple(dest)
        for k, f in data.get("chests_done", []):
            self.chests_done.add((tuple(k), f))
        for k, f in data.get("chests_sealed", []):
            self.chests_sealed.add((tuple(k), f))
        self.fights_open |= {tuple(k) for k in data.get("fights_open", [])}
        self.bosses_done |= {tuple(k) for k in data.get("bosses_done", [])}
        self.unlocked |= {tuple(k) for k in data.get("unlocked", [])}
        for k, v in data.get("save_tiles", []):
            self.save_tiles[tuple(k)] = tuple(v)
        for k, v in data.get("big_hits", []):
            self.big_hits[frozenset(k)] = v

    # -- state -------------------------------------------------------------
    def update(self, s):
        # Enemies the game will not target yet (role bit 0x8000, 146C.c
        # target search): they appear when Ashley explores the room.
        self.hidden = any(len(e) > 6 and e[6] & HIDDEN_ROLE for e in s.get("enemies", []))
        cam = s.get("cam")
        self.cam_yaw = cam[0] if cam else None
        """Records the room data from a state line. Returns the room key."""
        key = tuple(s.get("room", (0, 0)))
        room = self.rooms[key]
        room.key = key
        # The frames after the room id changes still carry the old room's
        # map and doors (40/16 -> 40/8: each pass through the door wrote one
        # room's doors and map into the other).
        # Until the new room has loaded (Ashley placed at its entry: his
        # position jumps; ~35 frames) the data is still the old room's.
        pos = tuple(s.get("pos") or ())
        first = self.update_key is not None and key != self.update_key
        if first:
            self.stale_until, self.stale_map = (pos, s["frame"] + STALE_MAX), None
        self.update_key = key
        stale = self.stale_until is not None and pos == self.stale_until[0] and s["frame"] < self.stale_until[1]
        if stale and not first and "map" in s:
            # A map sent after the change's first frame is the new room's
            # (the port sends a map once per checksum): keep it for later.
            self.stale_map = s["map"]
        if not stale and self.stale_until is not None:
            self.stale_until = None
            if "map" not in s and self.stale_map is not None:
                s = dict(s, map=self.stale_map)
            self.stale_map = None
        if stale:
            s = {k: v for k, v in s.items()
                 if k not in ("map", "doors", "lockdoors", "chests", "cloudstones", "actors")}
        if "map" in s:
            room.w, room.h, room.tiles = s["map"]["w"], s["map"]["h"], s["map"]["tiles"]
            room.heights = s["map"].get("heights", [])
        if "actors" in s:
            crates = [a for a in s["actors"] if a[9] is not None and a[9] >= 0 and a[4] != 255]
            room.crates = crates
            objects = collections.Counter()
            for a in crates:
                objects[(a[4], a[5])] += CRATE_HEIGHT
            objects = dict(objects)
            for a in crates:
                # A blue magnetic cube put on another hovers a cube above
                # it (53/12 The Dreamer's Climb: two cubes stand three
                # high): the top cube's own height counts, not the number.
                floor = room.floor(a[4], a[5])
                if floor is not None and a[7] is not None:
                    top = (floor - a[7] + CRATE_HEIGHT // 2) // CRATE_HEIGHT * CRATE_HEIGHT + CRATE_HEIGHT
                    if top > objects[(a[4], a[5])]:
                        objects[(a[4], a[5])] = top
            if objects != room.objects:
                room.objects = objects
                self.path, self.goal = [], None  # a crate moved: plan again
                room.unreachable.clear()
                if (self.plan is not None and not self.plan.get("recipe")
                        and self.plan.get("phase") == "to_lift"):
                    # Not begun: decide again (24/2: planned before the
                    # room's crates were reported, the crate under the
                    # lift jump missing, it pushed crates about for good).
                    self.plan = None
                    self.no_plan = None
        if "actors" in s:
            room.levers = [((a[6] // TILE, a[8] // TILE), a[7]) for a in s["actors"]
                           if a[3] == ROLE_LEVER and a[6] is not None]
        if "learned" in s:
            can = UNLOCK in s["learned"]
            if can and not self.can_unlock and self.chests_sealed & self.chests_done:
                # Sealed chests given up on: Unlock opens them now (bot.py).
                self.log(s["frame"], "Unlock learned: retrying %d sealed chests"
                         % len(self.chests_sealed & self.chests_done))
                self.chests_done -= self.chests_sealed
            self.can_unlock = can
        if "items" in s:
            items = {it[0] for it in s["items"]}
            if CHEST_KEY in items and CHEST_KEY not in self.items and self.chests_done:
                # Chests given up on may need it (51/8 Hidden Resources):
                # try them again (opened ones are skipped by their flag).
                self.log(s["frame"], "got the Chest Key: retrying %d chests" % len(self.chests_done))
                self.chests_done.clear()
            if self.farm is not None and self.farm[0] in items and self.farm[0] not in self.items:
                self.log(self.frame, "item %d won: back to zone %d room %d" % ((self.farm[0],) + self.farm[1]))
                self.farm_back, self.farm = self.farm[1], None
            self.items = items
        if s.get("flags"):
            self.flags = bytes.fromhex(s["flags"])
        if s.get("ui") == 1 and room.w > 0:
            room.controlled = True
        if self.goal is not None and self.goal[0] == "lever" and s.get("ui") == UI_EVENT:
            # The pull plays a scene (the door opening), then a countdown
            # runs: head for the door at once, never pull it again.
            self.log(s["frame"], "lever at %s of zone %d room %d pulled" % ((self.goal[1],) + key))
            room.levers_done.add(self.goal[1])
            room.unreachable.clear()
            room.failed_doors.clear()
            self.goal, self.path, self.step_start = None, [], None
        # A pit: Ashley falls (y grows downward far below any floor; 13/17:
        # y 3000, then -20 HP and back at the room entrance). x and z stay
        # put while falling, so that tile is the hole's: avoid it as a trap.
        # Not just in (24/2 from 25/0's elevator shaft: still falling from
        # the room above, the door tile became a "pit" and the room's only
        # door was out of reach for good).
        falling = ("pos" in s and s["pos"][1] > PIT_FALL_Y and key == self.last_room
                   and s["frame"] - self.entered > ENTRY_LOOK)
        if falling and not self.falling and self.gap is not None and self.gap.get("board"):
            # A jump onto the cloudstone that fell into the pit (50/18 from
            # the north: 20 HP a fall, again and again until Ashley died).
            room.board_falls += 1
            self.log(s["frame"], "jump onto the cloudstone from %s fell in (%d)"
                     % (self.gap["start"], room.board_falls))
            if room.board_falls >= BOARD_FALLS:
                room.blocked_steps |= {(self.gap["start"], ("cs", self.gap["board"][1], k)) for k in (0, 1)}
            self.gap = None
        if falling and not self.falling:
            # Every fall puts Ashley back at the door and the room's crates
            # back in place: its recipe starts over (the pit itself is
            # learnt once, below; 15/8 fell twice in the torrent).
            if room.recipe_step < len(self.recipe_steps(key, room)):
                room.recipe_step = 0
            self.plan = None
            if self.gap is not None:
                # A jump that fell in: GAP_FAILS times, then blocked (51/7:
                # off the cloudstone, in again and again; 32/16 Kesch Bridge:
                # (13, 12) -> (13, 14), 256 up over the river, short each time;
                # "jumped" may be reset by then: over the start tile in the
                # air, gap_air took the press as lost).
                st = (self.gap.get("cs") or self.gap["start"], self.gap["nxt"])
                room.gap_fails[st] = room.gap_fails.get(st, 0) + 1
                self.log(s["frame"], "jump from %s to %s fell in (%d)"
                         % (st[0], st[1], room.gap_fails[st]))
                if room.gap_fails[st] >= GAP_FAILS:
                    room.blocked_steps.add(st)
            # Back at the entrance: the old path starts elsewhere (51/7: its
            # next step was the jump off the platform; from the entrance
            # Ashley walked straight back into the pit).
            self.riding, self.gap = None, None
            self.goal, self.path, self.step_start = None, [], None
        self.falling = falling
        if falling:
            tile = self.tile_of(s["pos"])
            # (not room.traps: the fall's HP loss can come first and mark
            # the tile as a trap panel; 50/8's pit was never learnt.)
            if tile not in room.pits:
                # The hole is the floor around it at the same height (13/17:
                # the collapsed floor at 0, ledges at -384..-640): one fall
                # marks it all, not one tile per fall (7 falls, 140 HP).
                h = room.height(*tile) if room.walkable(*tile) else None
                pit, todo = {tile}, [tile]
                while todo and h is not None:
                    x, z = todo.pop()
                    for dx, dz in QUAD_STEP.values():
                        t = (x + dx, z + dz)
                        if t not in pit and room.walkable(*t) and room.height(*t) == h:
                            pit.add(t)
                            todo.append(t)
                if len(pit) > PIT_FLOOD_MAX and tuple(key) not in PIT_FLOOD_ANY:
                    # The floor around is the room's walkway (15/6: 209
                    # tiles, the whole floor; every path then crossed "pits"
                    # and Ashley fell 8 times until he died): only this tile.
                    pit = {tile}
                room.traps |= pit
                room.pits |= pit
                self.last_fall = s["frame"]
                self.path, self.goal = [], None
                self.log(s["frame"], "pit at %s in zone %d room %d (%d tiles)"
                         % ((tile,) + key + (len(pit),)))
        # A trap panel: HP drops while no enemy is alive. Avoid that tile.
        # Not while poisoned (51/4 Bandits' Hollow: the Imps' Poison Mist
        # drains HP every second; 26 floor tiles became "traps" and the
        # Imps "only reachable across a trap").
        hp = s.get("hp")
        poisoned = s.get("status", 0) & POISON
        below = ("pos" in s and room.walkable(*self.tile_of(s["pos"]))
                 and s["pos"][1] > room.height(*self.tile_of(s["pos"])) + CRATE_HEIGHT)
        if (hp and self.last_hp and key == self.last_room and hp[0] < self.last_hp and not poisoned
                and "pos" in s and not below and not any(e[1] > 0 and e[6] != ROLE_LEVER for e in s.get("enemies", []))):
            tile = self.tile_of(s["pos"])
            if tile not in room.traps:
                room.traps.add(tile)
                self.path, self.goal = [], None
                self.log(s["frame"], "trap at %s in zone %d room %d (%d HP lost)"
                         % ((tile,) + key + (self.last_hp - hp[0],)))
        if hp:
            self.last_hp = hp[0]
        room.doors = s.get("doors", room.doors)
        self.save_points = s.get("save_points", self.save_points)
        if (room.entry_door is None and "pos" in s and room.doors and key == self.last_room and not stale
                and s["frame"] - self.entered >= 10 and s.get("ui") == 1):  # (the old room's position at first)
            here = self.tile_of(s["pos"])
            near = min(((abs(d[0] - here[0]) + abs(d[1] - here[1]), (d[0], d[1])) for d in room.doors))
            # No door near: maybe still the old room's position (24/10 ->
            # 23/1: (4, 10) for 50 frames, then (2, 2) by the door), so
            # looked at again for a while.
            room.entry_door = (near[1] if near[0] <= 2
                               else () if s["frame"] - self.entered > ENTRY_LOOK else None)
            if (tuple(key), room.entry_door) in RECIPES_FROM:
                self.log(s["frame"], "came in by the door on %s: its own crate recipe" % (room.entry_door,))
        room.cloudstones = s.get("cloudstones", room.cloudstones)
        room.lockdoors = s.get("lockdoors", room.lockdoors)
        room.chests = s.get("chests", room.chests)
        if key != self.last_room:
            if self.last_door is not None:
                self.links[self.last_door] = key
                self.log(s["frame"], "door %d of zone %d room %d leads to zone %d room %d" % (
                    self.last_door[1], self.last_door[0][0], self.last_door[0][1], key[0], key[1]))
            if self.last_room is not None and self.last_room in self.rooms and \
                    self.rooms[self.last_room].reset_wanted:
                self.rooms[self.last_room].reset_wanted = False
                self.bounce = tuple(self.last_room)
            # In and straight back out to the room came from, again and
            # again: the room looks unfinished from outside but nothing in
            # it is reachable from that door (55/5 The Pear, from 55/4:
            # ~10800 crossings in 685000 frames). Not a goal for this run.
            prev = self.last_room
            if (prev is not None and key == self.came_from and self.bounce is None
                    and s["frame"] - self.entered < SHORT_VISIT):
                self.short_visits[prev] = self.short_visits.get(prev, 0) + 1
                if self.short_visits[prev] == SHORT_VISITS_MAX:
                    self.dead_rooms.add(tuple(prev))
                    self.log(s["frame"], "zone %d room %d: in and out %d times, nothing reachable: "
                             "not a goal from now on" % (tuple(prev) + (SHORT_VISITS_MAX,)))
            elif prev is not None:
                self.short_visits[prev] = 0
            self.came_from = prev
            # Ping-pong between two rooms (15/6 <-> 17/0, and 15/6 <-> 15/1:
            # from each, the other room's far side looked reachable): take
            # this room's doors back to the other one no more (until "no
            # work left" retries; failed_doors is cleared when the map comes).
            self.hops = (self.hops + [tuple(key)])[-PING_PONG:]
            if (len(self.hops) == PING_PONG and len(set(self.hops)) == 2
                    and all(a != b for a, b in zip(self.hops, self.hops[1:]))):
                back = {i for i, d in enumerate(room.doors) if self.dest(key, i, d) == tuple(prev)}
                if back - room.pong_doors:
                    room.pong_doors |= back
                    self.log(s["frame"], "ping-pong between zone %d room %d and zone %d room %d: "
                             "doors %s back not taken" % (tuple(key) + tuple(prev) + (sorted(back),)))
                self.hops = []
            self.last_room, self.last_door = key, None
            self.break_failed = False
            # The game puts a room's crates back in place each time Ashley
            # comes in: a recipe done before must be done again (15/0 on the
            # way back from 13/12: the door to 15/1 is up on the crates; the
            # crate search for it took 30000 frames of CPU).
            room.recipe_step = 0
            room.entry_door = None  # set from the first position (RECIPES_FROM)
            if self.plan is not None:
                # A crate plan belongs to its room (53/31: the leap's plan
                # ran on in 57/0 after the door and "failed").
                self.plan = None
                self.want_item = None
            self.path, self.goal, self.push, self.step_start = [], None, None, None
            self.entered = s["frame"]
            self.door_refused.clear()
            self.idle_until = 0
            self.route_want = None
            self.route_keep = None
            # (its own entries only: a room's data change while Ashley is in it)
            self.reach_memo = {m: v for m, v in self.reach_memo.items() if m[0] != tuple(key)}
            self.riding = None
            self.plan = None
            # The camera may differ here: keep the estimate, but let new
            # samples outweigh it quickly.
            self.acc = {g: (a[0] * 0.2, a[1] * 0.2, a[2] * 0.2) for g, a in self.acc.items()}
            self.probe_last = None
            self.step_tries.clear()
        elif "map" in s:
            # The map changed (the room's data finished loading, a crate
            # moved, a door opened): plan again.
            room.failed_doors.clear()
            room.unreachable.clear()
            self.path, self.goal, self.step_start = [], None, None
            self.idle_until = 0
        return key

    @staticmethod
    def tile_of(pos):
        return (pos[0] // TILE, pos[2] // TILE)

    # -- learning the camera ----------------------------------------------
    # The camera angle c relates a D-pad direction (angle phi in the camera
    # frame: Up 0, Right 90 degrees) to the world direction Ashley walks:
    # theta = c + sign * phi. Every frame Ashley walks freely with one
    # direction held gives a sample of c; the sign (a mirror between screen
    # and world axes) is the same for the whole game, so it is settled once,
    # by which hypothesis gives consistent samples.
    def observe(self, s, held):
        """Updates the camera estimate from the last frame's movement."""
        pos = (s["pos"][0], s["pos"][2])
        prev, self.prev_pos = self.prev_pos, pos
        prev_y, self.prev_y = getattr(self, "prev_y", None), s["pos"][1]
        phi = PAD_ANGLE.get(held)
        if prev is None or phi is None:
            return
        if self.riding is not None or (prev_y is not None and abs(s["pos"][1] - prev_y) > 8):
            # Carried by a cloudstone, falling or jumping: not where the
            # D-pad sent Ashley (15/8: the ride across the torrent spoilt the
            # estimate, then blind probing walked into the water).
            return
        dx, dz = pos[0] - prev[0], pos[1] - prev[1]
        if math.hypot(dx, dz) < MIN_STEP:
            return  # standing, or pressing into a wall
        theta = math.atan2(dz, dx)
        for sign in (1, -1):
            c = theta - sign * phi
            ax, az, n = self.acc[sign]
            self.acc[sign] = (ax * DECAY + math.cos(c), az * DECAY + math.sin(c), n * DECAY + 1)
        if self.sign is None:
            # Settled once both hypotheses saw several directions.
            self.seen_dirs.add(held)
            if len(self.seen_dirs) >= 2 and self.acc[1][2] > 6:  # weight tops out at 1/(1-DECAY)
                r = {g: math.hypot(a[0], a[1]) / a[2] for g, a in self.acc.items()}
                # The right sign gives ~1.00; real1 from a save state settled
                # on the wrong one at 0.75 vs 0.53 and walked mirrored into walls.
                if abs(r[1] - r[-1]) > 0.2 and max(r.values()) >= SIGN_MIN:
                    self.sign = 1 if r[1] > r[-1] else -1
                    self.log(self.frame, "camera: D-pad sign %+d (consistency %.2f vs %.2f)"
                             % (self.sign, r[self.sign], r[-self.sign]))

    def camera(self):
        """Current camera angle, or None while not known well enough."""
        sign = self.sign
        if sign is None:
            return None
        if self.cam_yaw is not None:
            # The game's own yaw (3072: the movement estimate's 0; an R1 tap
            # takes 512 off and turns it +45 degrees). The estimate swung
            # 30 degrees round it, and 53/21's diagonal leap went west.
            return ((3072 - self.cam_yaw) * 2 * math.pi / 4096 + math.pi) % (2 * math.pi) - math.pi
        ax, az, n = self.acc[sign]
        if n < 3 or math.hypot(ax, az) / n < 0.7:
            return None
        return math.atan2(az, ax)

    def pad_toward(self, vx, vz):
        """The D-pad buttons whose world direction is closest to (vx, vz)."""
        c = self.camera()
        want = math.atan2(vz, vx)
        best, best_err = 0, 9
        for bits, phi in PAD_ANGLE.items():
            err = abs((c + self.sign * phi - want + math.pi) % (2 * math.pi) - math.pi)
            if err < best_err:
                best, best_err = bits, err
        return best

    def move_toward(self, s, frame, target_x, target_z):
        """Buttons to walk toward a world point. While the camera is not
        known, walks in turn in different directions to learn it."""
        if self.camera() is None:
            return self.probe(s, frame)
        return self.pad_toward(target_x - s["pos"][0], target_z - s["pos"][2])

    def probe(self, s, frame):
        """A D-pad direction to learn the camera, in turn. Just in through
        a door Ashley stands on its tile: a probe that heads back to a door
        (under 1.5 tiles away, getting nearer) skips to the next direction
        (40/16 <-> 40/8: the probe walked him back out at once in both rooms,
        250000 frames). (Not a flip: then one direction never came, and
        left/right alone never settle the camera's sign.)"""
        room = self.rooms.get(tuple(s.get("room") or ()))
        prev, pos = self.probe_last, (s["pos"][0], s["pos"][2]) if "pos" in s else None
        self.probe_last = pos
        if room is not None and prev is not None and pos is not None and frame >= self.probe_flip_at + 8:
            for d in room.doors:
                cx, cz = d[0] * TILE + TILE // 2, d[1] * TILE + TILE // 2
                now, before = math.hypot(cx - pos[0], cz - pos[1]), math.hypot(cx - prev[0], cz - prev[1])
                if now < TILE * 1.5 and now < before - 1:
                    self.probe_flip += 1
                    self.probe_flip_at = frame
                    break
        return PROBE_ORDER[(frame // PROBE_FRAMES + self.probe_flip) % len(PROBE_ORDER)]

    # -- paths ---------------------------------------------------------------
    @staticmethod
    def docks(room):
        """Cloudstone stops: [(platform, dock, tile, height)] for the two
        waypoints a platform shuttles between."""
        out = []
        for i, c in enumerate(room.cloudstones):
            for k in range(2):
                wx, wy, wz = (v // 4096 for v in c[8][k][:3])
                out.append((i, k, (wx // TILE, wz // TILE), -wy))
        return out

    def neighbours(self, room, cur, carrying=False):
        """Steps from a node: a tile (x, z), or ("cs", platform, dock) for
        standing on a cloudstone docked at one of its stops."""
        if cur[0] == "cs":
            _, i, k = cur
            yield ("cs", i, 1 - k)  # ride to the other stop
            for pi, pk, (tx, tz), ph in self.docks(room):
                if (pi, pk) == (i, k):
                    for dx, dz in ((0, 1), (1, 0), (0, -1), (-1, 0)):
                        t = (tx + dx, tz + dz)
                        if room.walkable(*t) and abs(room.height(*t) - ph) <= CLIMB:
                            yield t
                    if self.max_up > CLIMB:
                        # A gap jump off the docked platform (50/8: its north
                        # stop is two tiles short of the ledge, over the pit).
                        for g in self.gaps(room, (tx, tz), ph):
                            # Straight only: a diagonal jump backs up for a
                            # run-up, off the platform's far side (50/8: into
                            # the pit, again and again, until Ashley died).
                            if g[0] == tx or g[1] == tz:
                                yield g
            return
        x, z = cur
        for bt, i, _, crate, *stops in BOARD_JUMPS.get(room.key, ()):
            # crate: True = a crate on the tile; a number = that stack height
            if cur == bt and (not crate or room.objects.get(cur, 0) >= (
                    CRATE_HEIGHT if crate is True else crate)) and i < len(room.cloudstones):
                # Only the stops within a jump of the tile's top (24/2: the
                # lift's upper stop is 768 over the crate; Ashley jumped
                # at it docked there and fell).
                top = room.height(*cur) - room.objects.get(cur, 0)
                for k in (stops[0] if stops else (0, 1)):
                    if top - room.cloudstones[i][8][k][1] // -4096 <= JUMP:
                        yield ("cs", i, k)
        for bt, i, *_ in BOARD_GRABS.get(room.key, ()):
            if cur == bt and i < len(room.cloudstones):
                c = room.cloudstones[i]
                top = room.height(*cur) - room.objects.get(cur, 0)
                for k in (0, 1):
                    # A lift: only a stop within a jump (24/2, as BOARD_JUMPS).
                    if c[8][0][1] == c[8][1][1] or top - c[8][k][1] // -4096 <= JUMP:
                        yield ("cs", i, k)
        levers = {t for t, _ in room.levers}  # a lever blocks its tile
        # An unlocked door object on a tile the map has as a wall (32/6, the
        # gate (1,14) down to Undercity West): Cross opens it (walk step).
        # A locked one too when Ashley carries its key or sigil, or its "used"
        # flag is set (146C.c func_80073E30; 32/13 Rue Morgue: the Bronze Key
        # gate (13, 6) to the Mines B2 was a wall, the bot stood still).
        gates = {(o[0], o[1]) for o in room.lockdoors if o[2] not in (1, 3)
                 or o[3] in self.items
                 or (o[3] + 0x1B6 < len(self.flags or []) and self.flags[o[3] + 0x1B6])}
        if room.key == self.last_room:
            # Refused DOOR_REFUSALS times this visit: not a way through
            # (real2 32/4: the gate (3,9) on the path to an exit, given up
            # 2342 times in 180000 frames; failed_doors only drops exits).
            gates -= {t for t, n in self.door_refused.items() if n >= DOOR_REFUSALS}
        for dx, dz in ((0, 1), (1, 0), (0, -1), (-1, 0), (1, 1), (1, -1), (-1, 1), (-1, -1)):
            nxt = (x + dx, z + dz)
            if nxt in levers:
                continue
            if not room.walkable(*nxt):
                if (nxt in gates and not (dx and dz)
                        and room.walkable(nxt[0] + dx, nxt[1] + dz)):  # floor past it
                    yield nxt
                    continue
                yield ("wall", nxt)
                continue
            if dx and dz and not (room.walkable(x + dx, z) and room.walkable(x, z + dz)
                                  and (x + dx, z) not in levers and (x, z + dz) not in levers):
                continue  # no corner cutting (a lever's corner stops Ashley too)
            if dx and dz:
                top = min(room.height(x, z), room.height(*nxt))  # y grows downward
                if (room.height(x + dx, z) < top - CORNER_RISE
                        or room.height(x, z + dz) < top - CORNER_RISE):
                    continue  # nor between raised corners (13/10: two crates)
                low = max(room.height(x, z), room.height(*nxt))
                if (room.height(x + dx, z) > low + CLIMB
                        or room.height(x, z + dz) > low + CLIMB):
                    continue  # nor past a deep drop: the line between the centres
                    # crosses its corner (23/2: (2,17) -> (3,18) fell 576 into (3,17))
                if any((d[0], d[1]) in ((x + dx, z), (x, z + dz)) for d in room.doors):
                    continue  # nor past a door's corner: it leads out (40/23:
                    # (8,14) -> (9,15) brushed door 1 at (8,15) and went to 40/13
                    # every time, 890000 frames of ping-pong)
            up = room.height(x, z) - room.height(*nxt)  # > 0: nxt is higher
            if carrying and up > CARRY_CLIMB:
                continue  # with a crate in his arms Ashley neither climbs nor jumps
            if up > self.max_up or (up > CLIMB and (dx and dz)):
                continue  # jumps only straight
            if up > 0 and dx and dz and nxt in room.objects:
                # Nor up onto a crate diagonally: Ashley slid back off its
                # corner for 1500 frames (15/8, (6,1) -> (5,0), 128 up).
                continue
            if self.max_up <= CLIMB and up == CLIMB and nxt in room.objects:
                # A full 256 onto crates also needs the jump (see walk_step):
                # not in a no-jump path (15/4: a chase into two crates).
                continue
            yield nxt
        if not carrying and self.max_up > CLIMB:
            for g in self.gaps(room, cur):
                yield g
        for i, k, (tx, tz), ph in self.docks(room):
            if abs(tx - x) + abs(tz - z) == 1 and abs(room.height(x, z) - ph) <= CLIMB:
                yield ("cs", i, k)
            elif (room.key not in MOVING_JUMPS  # (there: BOARD_JUMPS)
                  and (tx == x or tz == z) and abs(tx - x) + abs(tz - z) == 2
                  and self.pit_like(room, ((x + tx) // 2, (z + tz) // 2), room.height(x, z))
                  and abs(room.height(x, z) - ph) <= CLIMB):
                # Its stop two tiles off, over a pit: the platform (two tiles
                # wide) reaches the bank (51/7: from (3, 10) onto the stop
                # (5, 10)).
                yield ("cs", i, k)

    def pit_like(self, room, t, h):
        """A known pit, or a floor deeper below the bank at h than Ashley can
        walk back out of (51/7: the pit under the cloudstone, 384 down, not
        fallen in yet)."""
        return t in room.pits or (room.walkable(*t) and room.height(*t) - h > CLIMB)

    long_gaps = False  # find_path's second try: GAP_LONG jumps allowed

    def gaps(self, room, cur, h=None):
        """Gap jumps from a tile (standing at height h, default the tile's):
        straight over lower tiles to one that no ordinary step reaches from
        them (see GAP_*)."""
        x, z = cur
        # (Off a platform the tiles in between are never stood on: no
        # "no ordinary step reaches it" condition.)
        free = h is not None
        h = room.height(x, z) if h is None else h
        for dx, dz in ((0, 1), (1, 0), (0, -1), (-1, 0)):
            for n in GAP_TILES_ROOM.get(room.key, GAP_TILES):
                if n >= GAP_LONG and not self.long_gaps:
                    break
                mids = [(x + dx * k, z + dz * k) for k in range(1, n)]
                t = (x + dx * n, z + dz * n)
                if not all(room.walkable(*m) and room.height(*m) - h >= GAP_DROP for m in mids):
                    break  # a higher tile in between: no longer gap either
                # (Over a pit the tiles in between are never stood on either.)
                # Off a platform, whose edge is about a tile past its stop's
                # centre, a long jump may go up too (51/7 Subtellurian
                # Horrors: from the north stop (5, 10) onto the two-crate
                # stack (9, 10), 256 up; walkthrough: "jumping and grabbing
                # when the Cloudstone is lined up against the right-hand wall").
                if (room.walkable(*t) and (-GAP_DOWN if n < GAP_LONG else 0) <= h - room.height(*t)
                        <= (GAP_LONG_UP if n >= GAP_LONG and not free
                            else GAP_UP_ROOM.get(room.key, GAP_UP))
                        and (free or all(m in room.pits for m in mids)
                             or room.height(*mids[-1]) - room.height(*t) > JUMP)):
                    yield t
        # Diagonal, two tiles (40/23 Forest River: rock to rock over the
        # river): the three tiles in between all lower.
        for dx, dz in ((1, 1), (1, -1), (-1, 1), (-1, -1)):
            mids = [(x + dx, z + dz), (x + dx, z), (x, z + dz)]
            t = (x + 2 * dx, z + 2 * dz)
            if (all(room.walkable(*m) and room.height(*m) - h >= GAP_DROP for m in mids)
                    and room.walkable(*t) and -GAP_DOWN <= h - room.height(*t) <= GAP_UP
                    and (free or all(m in room.pits for m in mids)
                         or room.height(*mids[0]) - room.height(*t) > JUMP)):
                yield t

    def gap_step(self, s, frame, room, here, nxt, ready=None):
        """One frame of a gap jump to nxt: line up on the tile's centre
        line, walk to the drop edge (Ashley stops there), check that he
        faces straight along the jump, then Square with the direction held;
        gap_air holds it until he lands."""
        dx = (nxt[0] > here[0]) - (nxt[0] < here[0])
        dz = (nxt[1] > here[1]) - (nxt[1] < here[1])
        if s.get("drawn"):
            # Sheathe first: in battle mode Ashley cannot catch a ledge he
            # falls short of (40/23: into the river on every try, drawn
            # because of the enemies across it).
            return CROSS if frame % 20 < 3 else 0
        if self.camera() is None:  # not known (yet, or again): walk to learn it
            self.gap = None
            return self.move_toward(s, frame, here[0] * TILE + TILE // 2, here[1] * TILE + TILE // 2)
        g = self.gap
        if g is None or g["start"] != here or g["nxt"] != nxt:
            g = self.gap = {"start": here, "nxt": nxt, "off": 0, "tries": 0, "back": False,
                            "pad": 0, "last": None, "still": 0, "jumped": None}
            self.log(frame, "gap jump from %s to %s" % (here, nxt))
        x, z = s["pos"][0], s["pos"][2]
        cx, cz = here[0] * TILE + TILE // 2, here[1] * TILE + TILE // 2
        if g["back"] and abs(x - cx) + abs(z - cz) > 24:
            return self.move_toward(s, frame, cx, cz)  # away from the edge before turning
        g["back"] = False
        if dx and dz:
            # Diagonal: onto the diagonal line through the tile's centre.
            if abs((x - cx) * dz - (z - cz) * dx) > 34:
                g["still"], g["last"] = 0, None
                return self.move_toward(s, frame, cx, cz)
        elif abs((z - cz) if dx else (x - cx)) > 24:
            g["still"], g["last"] = 0, None
            return self.move_toward(s, frame, cx if dz else x, cz if dx else z)
        ring = list(PAD_ANGLE)
        g["pad"] = ring[(ring.index(self.pad_toward(dx * 100, dz * 100)) + g["off"]) % len(ring)]
        if dx and dz:
            # Diagonal: Ashley does not stop at a corner, he walks off it
            # (40/23: caught the ledge and climbed back). On the ground,
            # back up GAP_DIAG_BACK for a run-up, then jump on the way just
            # past the centre (pressed while still landing from the hop
            # before, it was lost and he walked off the rock).
            along = ((x - cx) * dx + (z - cz) * dz) / 1.414
            if abs(s["pos"][1] - room.height(*here)) > 4:
                return 0
            if not g.get("backed"):
                if along > -GAP_DIAG_BACK:
                    return self.move_toward(s, frame, cx - dx * GAP_DIAG_BACK * 0.707,
                                            cz - dz * GAP_DIAG_BACK * 0.707)
                g["backed"] = True
            if along < GAP_DIAG_RUN:
                return g["pad"]
            g["jumped"] = frame
            return g["pad"] | SQUARE
        cur = (x, z, s.get("facing"))
        stopped = g["last"] is not None and g["last"][:2] == cur[:2]
        g["still"] = g["still"] + 1 if g["last"] == cur else 0
        g["last"] = cur
        if g["still"] < GAP_STILL:
            # Stopped at the edge: let go while the facing settles (held
            # for ~6 frames there, Ashley stepped off the bank into the
            # river, 40/23, before the jump was pressed).
            return 0 if stopped else g["pad"]
        err = ((s.get("facing", 0) - GAP_FACING[(dx, dz)] + 2048) & 0xFFF) - 2048
        if abs(err) > GAP_FACING_ERR:
            # Settled at the edge off the jump line: the camera estimate
            # picked a neighbouring D-pad direction (9/13, both in the port
            # and PCSX-Redux: north-west for west). Back to the tile centre
            # (turning at the edge walks Ashley off it), then try the
            # neighbours in turn.
            g["off"] = GAP_PAD_TRIES[g["tries"] % len(GAP_PAD_TRIES)]
            g["tries"] += 1
            g["back"], g["still"], g["last"] = True, 0, None
            self.log(frame, "gap jump: facing %d, not %d; D-pad offset %+d"
                     % (s.get("facing", 0), GAP_FACING[(dx, dz)], g["off"]))
            return 0
        if ready is not None and not ready():
            # At the edge: wait for the moving target, the D-pad released
            # (held, Ashley stepped off a crate's edge after a few frames).
            return 0
        g["jumped"] = frame
        return g["pad"] | SQUARE

    def gap_air(self, frame, room, here, y=None):
        """A gap jump in the air: the same direction until Ashley lands on
        the target (a new direction mid-air bends the jump); short of it,
        the step is marked impassable."""
        g = self.gap
        if (here == g["nxt"] and not g.get("board") and y is not None
                and y < room.height(*here) - GAP_LAND_ABOVE and frame - g["jumped"] < GAP_AIR):
            # Over the target but still high above it: let go and drop onto
            # it (32/16: a diagonal jump down onto the -128 post, 330 above
            # it, was taken as landed; the next jump's direction carried him
            # past it into the water).
            return 0
        if here == g["nxt"] or (g.get("board") and self.riding is not None):
            self.gap = None
            return None
        if here == g["start"] and frame - g["jumped"] >= GAP_RETRY:
            # Still on the start tile: the jump press was not taken (in
            # PCSX-Redux a Square right after turning can be dropped). Press
            # again; JUMP_TIMEOUT ends the attempts.
            g["jumped"], g["still"], g["last"] = None, 0, None
            return None
        if frame - g["jumped"] < GAP_AIR:
            if g.get("over"):
                return 0  # (see gap_board_over)
            return g["pad"] | (SQUARE if frame - g["jumped"] < 4 else 0)
        self.log(frame, "gap jump from %s to %s fell short" % (g["start"], g["nxt"]))
        if g.get("board"):
            room.board_fails += 1
            if room.board_fails >= BOARD_TRIES:
                room.blocked_steps |= {(g["start"], ("cs", g["board"][1], k)) for k in (0, 1)}
        else:
            room.blocked_steps.add((g.get("cs") or g["start"], g["nxt"]))
        self.riding = None
        self.goal, self.path, self.step_start, self.gap = None, [], None, None
        return 0

    def safe_path(self, room, start, goals):
        """A path that never crosses a known trap or pit, or None."""
        goals = set(goals) - room.traps
        return self.bfs(room, start, goals, room.traps, False) if goals else None

    def find_path(self, room, start, goals, carrying=False):
        """Breadth-first search over walkable tiles (8 directions, no corner
        cutting, heights within a climb or a straight jump) and cloudstone
        rides. Returns the node list to the nearest goal, or None. Known
        trap tiles are crossed only when there is no other way."""
        path = self.find_path1(room, start, goals, carrying)
        if path is None and not self.long_gaps:
            self.long_gaps = True
            try:
                path = self.find_path1(room, start, goals, carrying)
            finally:
                self.long_gaps = False
        return path

    def find_path1(self, room, start, goals, carrying=False):
        goals = set(goals)
        # The floor tile of a vertical lift (both stops over one tile) is
        # crossed only when there is no other way: stepping on it is a ride
        # (im8: 24/8's path to 22/8 went over the lift at (4, 5); it took
        # Ashley up to 24/14, whose door back "does not open", and the
        # Cathedral was given up).
        # The platform reaches past its tile: Ashley was lifted on (5, 4),
        # 93 and 71 off the centre of 24/8's (4, 5); its 3x3 tiles count.
        lift = {(t[0] + dx, t[1] + dz) for i, k, t, ph in self.docks(room) if k == 0 and any(
            j == i and kk == 1 and tt == t and abs(pp - ph) > CLIMB
            for j, kk, tt, pp in self.docks(room)) for dx in (-1, 0, 1) for dz in (-1, 0, 1)}
        lift -= goals | {start}
        if lift:
            path = self.find_path2(room, start, goals, carrying, lift)
            if path is not None:
                return path
        return self.find_path2(room, start, goals, carrying, set())

    def find_path2(self, room, start, goals, carrying, lift):
        avoid = room.pits | lift
        if room.traps:
            # (never into a pit either: ngp11, 53/21 with its Paralysis
            # trap known, the walk to the save point dropped into the pit)
            path = self.bfs(room, start, goals - room.pits, (room.traps - goals) | avoid, carrying)
            if path is not None:
                return path
        # Across a trap panel only when there is no other way; never into
        # a pit (13/17: the floor left after the earthquake is one).
        return self.bfs(room, start, goals - room.pits, avoid, carrying)

    def bfs(self, room, start, goals, avoid, carrying=False):
        # A door tile is a way out, never a way through (40/16: the path to
        # the 40/18 door crossed the 40/8 door's tile; stepping on it left
        # the room, and 40/8 sent Ashley back, 250000 frames).
        avoid = set(avoid) | ({(d[0], d[1]) for d in room.doors} - set(goals) - {start})
        if start[0] != "cs" and not (0 <= start[0] < room.w and 0 <= start[1] < room.h):
            # Off the map (40/24: the boss scene moved Ashley before the
            # room's map came; height() read past the list and crashed).
            return None
        # An elevator door under a cloudstone that stops high over its tile
        # (24/13: the lift up to 23/5 waits 640 over the floor, boarded
        # from the boxes beside it): its upper stop is the goal.
        lifts = set()
        for i, k, t, ph in self.docks(room):
            if (t in goals and room.walkable(*t) and room.height(*t) - ph > CLIMB
                    and ph <= min(p for j, _, _, p in self.docks(room) if j == i)):
                lifts.add(("cs", i, k))
                goals = set(goals) - {t}  # (its floor tile is no way out)
        for t, (i, k) in LIFT_DOORS.get(room.key, {}).items():
            if t in goals:
                lifts.add(("cs", i, k))
                goals = set(goals) - {t}
        prev = {start: None}
        queue = collections.deque([start])
        while queue:
            cur = queue.popleft()
            if cur in goals or cur in lifts:
                path = []
                while cur is not None and cur != start:
                    path.append(cur)
                    cur = prev[cur]
                return path[::-1]
            for nxt in self.neighbours(room, cur, carrying):
                if nxt[0] == "wall":
                    nxt = nxt[1]
                    if nxt not in goals:
                        continue  # a door tile may be marked blocked
                if nxt in prev or nxt in avoid or (cur, nxt) in room.blocked_steps:
                    continue
                prev[nxt] = cur
                queue.append(nxt)
        return None

    def chest_goal(self, key, room, here):
        """Nearest chest not opened yet: ("chest", flag), path to the tile
        in front of its side."""
        best = None
        for c in room.chests:
            if len(c) < 8 or c[7] or (key, c[5]) in self.chests_done:
                continue
            stand = self.chest_stand(c)
            if not self.chest_height_ok(room, c):
                continue  # out of reach from that tile (a crate plan may fix it)
            path = [] if here == stand else self.find_path(room, here, [stand])
            if path is not None and (best is None or len(path) < len(best[1])):
                best = (("chest", c[5], stand, c[6]), path)
        return best

    @staticmethod
    def chest_stand(c):
        dx, dz = QUAD_STEP.get(c[6], (0, 0))
        return (c[0] - dx, c[1] - dz)

    @staticmethod
    def chest_height_ok(room, c):
        """A chest opens only with Ashley's feet 96 below its tile's top
        (146C.c func_80074950; 13/9: a crate under the niche)."""
        st = Navigator.chest_stand(c)
        if not (room.walkable(*st) and 0 <= c[0] < room.w and 0 <= c[1] < room.h):
            return False
        return room.height(*st) == room.height(c[0], c[1]) + CHEST_BELOW

    def goal_ok(self, room, start, target):
        """A wanted target (label, tile, chest or None) has a path from
        start (and, for a chest, the right height there)."""
        if target[2] is not None and not self.chest_height_ok(room, target[2]):
            return None
        return [] if start == target[1] else self.find_path(room, start, [target[1]])

    def chest_step(self, s, frame, key, room, here):
        """On the tile in front of the chest: face it and press Cross until
        its item list opens (bot.py takes the items; the game then sets the
        chest's opened flag and chest_goal stops choosing it)."""
        _, flag, stand, side = self.goal
        cx, cz = stand[0] * TILE + TILE // 2, stand[1] * TILE + TILE // 2
        if abs(s["pos"][0] - cx) > 20 or abs(s["pos"][2] - cz) > 20:
            return self.move_toward(s, frame, cx, cz)
        if self.step_start is None or self.step_start[0] != ("chest", flag):
            self.step_start = (("chest", flag), frame)
        elif frame - self.step_start[1] > CHEST_TIMEOUT:
            self.log(frame, "chest %d of zone %d room %d does not open" % ((flag,) + key))
            self.chests_done.add((key, flag))
            self.goal, self.path, self.step_start = None, [], None
            return 0
        pad = self.face(s, side, frame)
        if pad is not None:
            return pad
        return CROSS if frame % 30 == 0 else 0

    def fight_over(self):
        """Steps and doors found impassable in this room may have failed
        because an enemy hit Ashley (a jump knocked back): try them again."""
        room = self.rooms[self.last_room]
        room.blocked_steps.clear()
        # (Not jumps that fell in GAP_FAILS times: 32/16, each fall put
        # Ashley back by the door, into a new Crimson Blade fight, whose end
        # unblocked the jump again.)
        room.blocked_steps |= {st for st, n in room.gap_fails.items() if n >= GAP_FAILS}
        room.unreachable.clear()
        # A boss room keeps its doors shut until the boss falls (50/17 The
        # Smeltry: the way back, tried before the Fire Elemental appeared,
        # was given up for good).
        room.failed_doors.clear()
        self.goal, self.path, self.step_start = None, [], None
        self.idle_until = 0

    def lever_stands(self, room):
        """{stand tile: (lever tile, facing quadrant)} for levers not pulled
        yet: tiles next to the lever at its height."""
        out = {}
        for tile, y in room.levers:
            if tile in room.levers_done:
                continue
            for q, (dx, dz) in QUAD_STEP.items():
                stand = (tile[0] - dx, tile[1] - dz)
                if room.walkable(*stand) and abs(room.height(*stand) - y) <= 64:
                    out[stand] = (tile, q)
        return out

    def lever_step(self, s, frame, key, room, here):
        """On the tile next to the lever: face it and press Cross; then the
        exit door opens for a moment (the next goal is that door)."""
        _, tile, q = self.goal
        if self.step_start is None or self.step_start[0] != ("lever", tile):
            self.step_start = (("lever", tile), frame)
        elif frame - self.step_start[1] > LEVER_FRAMES:
            self.log(frame, "lever at %s of zone %d room %d pulled (or given up)" % ((tile,) + key))
            room.levers_done.add(tile)
            room.unreachable.clear()
            room.failed_doors.clear()
            self.goal, self.path, self.step_start = None, [], None
            return 0
        pad = self.face(s, q, frame)
        if pad is not None:
            return pad
        return CROSS if frame % 30 == 0 else 0

    def chest_looted(self, s):
        """bot.py closed the chest next to Ashley: no recipe leads back to it
        (48/21: an armour left for a full bag kept the Gold Key chest
        "unopened"; after a fall the two Faerie Wing jumps were done again)."""
        key = self.last_room
        x, z = self.tile_of(s["pos"]) if "pos" in s else (-99, -99)
        for c in self.rooms[key].chests:
            if len(c) > 5 and abs(c[0] - x) <= 1 and abs(c[1] - z) <= 1:
                self.chests_looted.add((key, c[5]))

    def chest_unsealed(self, key, chest):
        """Unlock opened a chest's magic seal: a goal again (it may have been
        given up as "does not open (magic lock?)")."""
        self.chests_done.discard((tuple(key), chest))
        self.goal, self.path, self.step_start = None, [], None

    def leave_and_return(self, key):
        """Out of this room by the nearest door and back (Ashley silenced at
        a chest bound by magic: leaving the room ends Silence)."""
        if tuple(key) in self.rooms:
            self.rooms[tuple(key)].reset_wanted = True
        self.goal, self.path, self.step_start = None, [], None

    def give_up_chest(self, s, frame, why):
        """Never choose the chest next to Ashley again (bot.py found it is a
        container)."""
        key = self.last_room
        x, z = self.tile_of(s["pos"]) if "pos" in s else (-99, -99)
        for c in self.rooms[key].chests:
            if abs(c[0] - x) <= 1 and abs(c[1] - z) <= 1 and (key, c[5]) not in self.chests_done:
                self.log(frame, "chest %d of zone %d room %d: %s" % ((c[5],) + key + (why,)))
                self.chests_done.add((key, c[5]))
                if len(c) >= 10 and c[8] in (2, 3):
                    self.chests_sealed.add((key, c[5]))  # (bot_state chests: lock)
        if self.goal is not None and self.goal[0] == "chest":
            self.goal, self.path, self.step_start = None, [], None

    def known(self, dest):
        """True once Ashley has walked in that room (free control there; a
        room only seen in a cutscene does not count). Room 255 is none (a
        door entry with no destination: 48/22 (1, 16), 6/0 (0, 0); never
        led anywhere, yet im7's stall teleports went to 48/21 for it, the
        nearest "untried door", instead of the Cathedral)."""
        return (dest in self.rooms and self.rooms[dest].controlled) or dest[1] == 255

    def dest(self, key, i, d):
        """Room a door leads to: where it led last time, else its entry's
        destination (one tile can hold several entries, chosen by flags)."""
        return self.links.get((key, i), (d[3], d[4]))

    def open_doors(self, room):
        """(index, door) of the doors Ashley may take: not locked (by a flag,
        or as a door object whose key or sigil he does not carry), and not
        found impassable."""
        def object_locked(d):
            # 146C.c func_80073AFC: a door object locked by a key or sigil
            # opens when Ashley carries it or when flag item + 0x1B6 (the
            # "used" flag of that key/sigil) is set; 9/17's door to The
            # Gallows has flag 0x39D set from the start of the game.
            def opens(o):
                used = o[3] + 0x1B6
                return o[3] in self.items or (used < len(self.flags) and self.flags[used])
            return any((o[0], o[1]) == (d[0], d[1]) and o[2] in (1, 3) and not opens(o)
                       for o in room.lockdoors)
        def flag_locked(d):
            # With the flags at hand, judge the door now: the room's doors
            # are as last seen (15/6's doors to 15/8 open when flag 190
            # reaches 4, after the Golem; seen before, they stayed locked).
            if len(d) > 7 and self.flags and d[6] < len(self.flags):
                return self.flags[d[6]] < d[7]
            return locked(d)
        doors, taken = [], set()
        for i, d in enumerate(room.doors):
            # One tile can hold several entries: the game takes the first
            # one not locked (146C.c, the door search when Ashley steps on
            # a tile), so a later one is never used (15/6 -> 15/7 before
            # the Golem, -> 15/8 after).
            gate = self.gate_of(room.key)
            if gate is not None and (d[0], d[1]) in gate[1]:
                continue
            if flag_locked(d) or tuple(d[:3]) in taken or (d[0], d[1]) in SHUT_DOORS.get(tuple(room.key or ()), ()):
                continue
            taken.add(tuple(d[:3]))
            if i not in room.failed_doors and i not in room.pong_doors and not object_locked(d):
                doors.append((i, d))
        return doors

    def drop_in_pit(self, s, frame, room, here):
        """Shut in, no door in reach (48/21: on the Gold Key ledge after the
        two jumps, the save point beyond the pit, a teleport wanted): walk
        into a pit; the fall puts Ashley back at the room's entrance.
        Buttons, or None when a door is in reach or no pit borders here."""
        if self.find_path(room, here, [(d[0], d[1]) for d in room.doors]) is not None:
            return None
        edge = {}
        for x, z in room.pits:
            for dx, dz in ((1, 0), (-1, 0), (0, 1), (0, -1)):
                t = (x + dx, z + dz)
                if room.walkable(*t) and t not in room.pits:
                    edge.setdefault(t, (x, z))
        if not edge:
            return None
        if getattr(self, "drop_logged", None) != (room.key, self.entered):
            self.drop_logged = (room.key, self.entered)
            self.log(frame, "shut in on %s of zone %d room %d: into the pit, back to the entrance"
                     % ((here,) + tuple(room.key)))
        if here in edge:
            t = edge[here]
        else:
            path = self.find_path(room, here, list(edge))
            if not path or path[0][0] == "cs":
                return None
            t = path[0]
        return self.move_toward(s, frame, t[0] * TILE + TILE // 2, t[1] * TILE + TILE // 2)

    def choose_goal(self, key, room, here):
        """Next door to take: one to a room not visited yet, else one on the
        way to the nearest room that has such a door. Each door's entry
        names the room it leads to, so a door to a known room is never
        taken just to find out."""
        if not room.doors:
            # Still loading (24/7 -> 22/7 down the elevator shaft: no doors
            # for a few frames; "no work left" then sent Ashley to town).
            return None, None
        if self.bounce is not None:
            back = [(i, d) for i, d in self.open_doors(room) if self.dest(key, i, d) == self.bounce]
            self.bounce = None
            for i, d in back:
                path = self.find_path(room, here, [(d[0], d[1])])
                if path is not None:
                    return ("door", i), path
        if room.reset_wanted:
            best = None
            for i, d in self.open_doors(room):
                path = self.find_path(room, here, [(d[0], d[1])])
                if path is not None and (best is None or len(path) < len(best[1])):
                    best = (i, path)
            if best is not None:
                return ("door", best[0]), best[1]
            room.reset_wanted = False
        if self.goal_room is not None:
            # --goal-room: only walk there (a workshop, a save point), the
            # shortest way through rooms already known; stay once there.
            while key == self.goal_room and self.goal_rooms:
                self.goal_room = self.goal_rooms.pop(0)  # (no fight on: done here)
                self.log(self.frame, "goal room reached; next zone %d room %d" % self.goal_room)
            if key == self.goal_room:
                return None, None
            # The shortest way's door may be out of reach from here (32/6:
            # the ridge up to door 0 is a drop only; door 2 by 34/0 joins
            # 32/7 too): then the next way, without that door.
            skip = set()
            target = self.route_to_room(key, self.goal_room)
            while target is not None and target not in skip:
                d = room.doors[target]
                path = self.find_path(room, here, [(d[0], d[1])])
                if path is not None:
                    return ("door", target), path
                skip.add(target)
                target = self.route_to_room(key, self.goal_room, skip)
            # No known way there (rooms not visited yet): explore as usual.
        chest = self.chest_goal(key, room, here)
        if chest is not None:
            return chest
        if (room.recipe_step < len(self.recipe_steps(key, room))
                and any(len(c) >= 8 and not c[7] and (key, c[5]) not in self.chests_done
                        and (key, c[5]) not in self.chests_looted for c in room.chests)
                and self.try_plan(key, room, here)):
            # A chest out of reach whose recipe leads to it (48/21: the
            # Gold Key ledge; the doors were taken first and the recipe,
            # tried only with nothing else to do, never was).
            return ("plan",), []
        if self.hidden:
            # Enemies hidden until Ashley walks somewhere (14/0 The Beast's
            # Domain: the raised far corner): walk every tile not seen yet.
            # (Its own search, so the steps given up count here too: 40/24,
            # a ridge tile tried 14 frames, given up, tried again for good.)
            doors = {(d[0], d[1]) for d in room.doors}
            prev = {here: None}
            queue = collections.deque([here])
            while queue:
                cur = queue.popleft()
                if cur not in room.visited and cur[0] != "cs":
                    path = []
                    while cur != here:
                        path.append(cur)
                        cur = prev[cur]
                    return ("tile",), path[::-1]
                for nxt in self.neighbours(room, cur, False):
                    if (nxt[0] in ("wall", "cs") or nxt in prev or nxt in room.traps
                            or nxt in doors or (cur, nxt) in room.blocked_steps):
                        continue
                    prev[nxt] = cur
                    queue.append(nxt)
        stands = self.lever_stands(room)
        if stands:
            path = [] if here in stands else self.find_path(room, here, list(stands))
            if path is not None:
                stand = here if not path else path[-1]
                return ("lever",) + stands[stand], path
            if self.try_plan(key, room, here):
                return ("plan",), []
        unknown = [(i, d) for i, d in self.open_doors(room) if not self.known(self.dest(key, i, d))
                   and (self.later_ok is not False or self.dest(key, i, d) not in self.later_rooms())]
        first = DOORS_FIRST.get(tuple(key), ())
        best = None
        for i, d in unknown:
            path = self.find_path(room, here, [(d[0], d[1])])
            # A room DOORS_FIRST names before the nearest one.
            rank = (self.dest(key, i, d) not in first, len(path) if path is not None else 0)
            if path is not None and (best is None or rank < best[2]):
                best = (i, path, rank)
        if best is not None:
            return ("door", best[0]), best[1]
        room.unreachable |= {i for i, d in unknown}
        # A door to an unvisited room here, or a chest, out of reach: a
        # crate move may open the way (the walkthrough's crate puzzles)
        # before going elsewhere.
        closed = any(len(c) >= 8 and not c[7] and (key, c[5]) not in self.chests_done
                     for c in room.chests)
        check = any(st[0] == "check" for st in self.recipe_steps(key, room)[room.recipe_step:])
        if (unknown or closed or check) and self.try_plan(key, room, here):
            return ("plan",), []
        # Head for a room a boss opened (UNLOCKS) first, else the nearest
        # room with work left (god33: from 24/8, the town through 39/0 was
        # nearer than 22/7's new elevator).
        if self.later_ok is not False and self.frame - self.later_ok > RETRY_EVERY:
            self.later_ok = False
        target = None
        if self.farm_back == tuple(key):
            self.farm_back = None
        farm_goals = ([g for g in ITEM_FARMS[self.farm[0]] if g != tuple(key)] if self.farm is not None
                      else [self.farm_back] if self.farm_back is not None else [])
        if self.teleport_want is not None:
            farm_goals = []  # (on the way to a save point: 53/29 <-> 53/31 ping-pong otherwise)
        for goal in farm_goals:
            target = self.route_to_room(key, goal, here=here)
            if target is not None:
                break
        if target is None and farm_goals and self.teleport_want is None and self.save_points \
                and self.frame - self.stall_tp_frame > RETRY_EVERY:
            self.stall_tp_frame = self.frame
            tp = self.teleport_plan(key, farm_goals)
            if tp is not None:
                self.teleport_want = tp
                self.log(self.frame, "to zone %d room %d (%s): teleport to save point %d" % (
                    farm_goals[0] + ("for item %d" % self.farm[0] if self.farm else "back", tp)))
                return self.choose_goal(key, room, here)
        if target is not None:
            d = room.doors[target]
            path = self.find_path(room, here, [(d[0], d[1])])
            if path is not None:
                return ("door", target), path
            self.route_want = target  # (a crate plan toward it first, as below)
            if self.try_plan(key, room, here):
                return ("plan",), []
            target = None
        # A door locked by a key or sigil Ashley carries, into a room not
        # visited yet: where the walkthrough goes next (g41: with the
        # Laurel Sigil carried, 24/5's door to the Arch Dragon never came
        # first; nearest-first chose forest and town leftovers for 400000
        # frames, then "no work left").
        keyed = [g for g in self.key_door_rooms() if g != tuple(key)]
        for goal in keyed:
            if goal != tuple(key):
                target = self.route_to_room(key, goal, here=here)
                if target is not None:
                    break
        tp_goals = [g for g in keyed if self.teleports_for.get(g, 0) < TELEPORTS_PER_GOAL]
        if target is None and tp_goals and self.teleport_want is None:
            # No way there on foot from here: by teleport, from a save point
            # (g45: 38/0's climb toward the town and 53/12's toward the Keep
            # both out of reach, Ashley went back to the Wine Cellar).
            # A few times per goal (23/4's key door is across its cloudstone
            # abyss: teleports 39/0 -> 24/6 -> 30/0 ..., none led there).
            tp = self.teleport_plan(key, tp_goals)
            if tp is not None:
                for g in tp_goals:
                    self.teleports_for[g] = self.teleports_for.get(g, 0) + 1
                self.teleport_want = tp
                self.log(self.frame, "no way on foot to zone %d room %d: teleport to save point %d "
                         "(zone %d room %d)" % (tp_goals[0] + (tp,) + self.save_room_of(tp)))
        if self.teleport_want is not None and self.save_room_of(self.teleport_want) == tuple(key):
            # There on foot (39/0: the walk to a save point room ended in the
            # target's own room; picking it in the list did nothing).
            self.log(self.frame, "in the room of save point %d: no teleport" % self.teleport_want)
            self.teleport_want = None
            return self.choose_goal(key, room, here)
        if self.teleport_want is not None:
            here_sp = (tuple(key) in self.save_tiles or any(
                tuple(p[2:]) == tuple(key) for p in self.save_points)) \
                and tuple(key) not in self.save_out_of_reach
            if here_sp:
                return None, None  # bot.py's teleport job (on this room's save point)
            for p in self.save_points:
                t = self.route_to_room(key, tuple(p[2:]), here=here)
                if p[1] == 1 and t is not None and self.known(tuple(p[2:])):
                    target = t  # to the nearest room with a save point
                    break
            if target is None:
                # No save point on foot from here (im11: 24/15, its way out
                # is 23/4's cloudstone run, a recipe; with the teleport kept
                # Ashley wandered there for 1200000 frames): the other goals.
                self.log(self.frame, "no save point on foot from here: teleport to %d dropped"
                         % self.teleport_want)
                self.teleport_want = None
        if target is None and self.final_ok and tuple(key) not in FINAL_ROOMS:
            # The ending decided: straight to the final room, on foot or by
            # teleport (g56: off to zone 53's leftovers first, for hours).
            for goal in sorted(FINAL_ROOMS):
                target = self.route_to_room(key, goal, here=here)
                if target is not None:
                    break
            if (target is None and self.teleport_want is None and self.save_points
                    and self.frame - self.stall_tp_frame > RETRY_EVERY):
                self.stall_tp_frame = self.frame
                tp = self.teleport_plan(key, FINAL_ROOMS)
                if tp is not None:
                    self.teleport_want = tp
                    self.log(self.frame, "on to the final room: teleport to save point %d "
                             "(zone %d room %d)" % ((tp,) + self.save_room_of(tp)))
                    return self.choose_goal(key, room, here)
        for goal in sorted(self.unlocked) if target is None else ():
            if goal != tuple(key) and self.known(goal):
                target = self.route_to_room(key, goal, here=here)
                if target is not None:
                    break
        if (target is None and self.route_keep is not None and self.route_keep < len(room.doors)
                and self.route_keep not in room.failed_doors):
            # The door chosen before in this visit, while still in reach:
            # the nearest unfinished room can change with Ashley's tile
            # (15/6 Advent Ground: door 0 toward 15/12 from (11, 21), door
            # 6 toward 48/11 from (11, 22); with each new goal he turned
            # around, ~800 times through 15/1 in 180000 frames).
            d = room.doors[self.route_keep]
            if self.find_path(room, here, [(d[0], d[1])]) is not None:
                target = self.route_keep
        if target is None:
            target = self.route_to_unfinished(key, here)
        if target is None:
            target = self.route_to_unfinished(key, here, loose=True)
        self.route_keep = target
        if (target is None and self.teleport_want is None and self.save_points
                and self.frame - self.stall_tp_frame > RETRY_EVERY):
            # Untried work a teleport away comes before retrying what failed
            # (im6: the retries kept to 13/10, 15/0 and 15/12 near the Keep
            # for 500000 frames; the Cathedral's 22/7 -> 24/7, 23/3 -> 24/11
            # and 24/13, the Laurel Sigil's 24/1, are reached from its own
            # save points: on foot only over 53/31's Faerie Wing leap).
            self.stall_tp_frame = self.frame
            goals = [k for k, r in self.rooms.items() if r.controlled and k != tuple(key) and any(
                not self.known(self.dest(k, i, d)) and i not in r.failed_doors
                and self.dest(k, i, d) not in self.later_rooms()
                for i, d in self.open_doors(r))]
            tp = self.teleport_plan(key, goals)
            if tp is not None:
                self.teleport_want = tp
                self.log(self.frame, "nothing left on foot: teleport to save point %d "
                         "(zone %d room %d) for untried doors" % ((tp,) + self.save_room_of(tp)))
                return self.choose_goal(key, room, here)
        if target is None and self.frame - self.retry_frame > RETRY_EVERY and any(
                r.failed_doors or r.pong_doors or r.blocked_steps for r in self.rooms.values()):
            # Nothing left with doors and steps that once failed: try them
            # again (50/11's door back to 50/9 "did not open" once; the rest
            # of Mines B1 beyond it was a dead end without the Fern Sigil).
            # Before LATER_ROOMS (from 17/0 with its door back to 15/6 given
            # up in a ping-pong, nothing was left: LATER_ROOMS, 28/16's
            # shut-in challenge among them, went on for good; the retry
            # found the way on). The ping-pong doors stay given up unless
            # nothing else is to retry.
            self.retry_frame = self.frame
            self.log(self.frame, "no work left: retrying failed doors and blocked steps")
            self.no_work_rounds += 1
            if self.no_work_rounds >= FINAL_AFTER and not self.final_ok:
                # The retries and stall teleports keep finding the same
                # unsolved rooms (g54: 6 rounds, 389000-502000): the ending.
                self.final_ok = True
                self.log(self.frame, "no work left %d times: on to the final battle"
                         % self.no_work_rounds)
            others = any(r.failed_doors or r.blocked_steps for r in self.rooms.values())
            for r in self.rooms.values():
                r.failed_doors.clear()
                if not others:
                    r.pong_doors.clear()
                r.blocked_steps.clear()
                r.board_fails = r.board_falls = 0
                r.gap_fails.clear()
            target = self.route_to_unfinished(key, here)
        if (target is None and self.teleport_want is None and self.save_points
                and self.frame - self.stall_tp_frame > RETRY_EVERY):
            # No work on foot from here: teleport to a save point with work
            # on foot from it (g46: shut on 53/28's north bank, its leap
            # back a walking jump, 950000 frames).
            self.stall_tp_frame = self.frame
            goals = [k for k, r in self.rooms.items() if r.controlled and k != tuple(key) and any(
                not self.known(self.dest(k, i, d)) for i, d in self.open_doors(r))]
            tp = self.teleport_plan(key, goals)
            if tp is not None:
                self.teleport_want = tp
                self.log(self.frame, "no work on foot from here: teleport to save point %d "
                         "(zone %d room %d)" % ((tp,) + self.save_room_of(tp)))
                return self.choose_goal(key, room, here)
        if target is None and self.later_ok is not False and not self.final_ok:
            # Nothing left even with LATER_ROOMS: the game's ending now.
            self.final_ok = True
            self.log(self.frame, "no work left: on to the final battle (%s)"
                     % ", ".join("zone %d room %d" % k for k in sorted(FINAL_ROOMS)))
            return self.choose_goal(key, room, here)
        if target is None and self.later_ok is False:
            # LATER_ROOMS are work for RETRY_EVERY frames, then normal goals
            # again (a ping-pong's given-up doors could leave "no work" for a
            # while; 28/16 shuts Ashley in, 55/5 is not solved).
            self.later_ok = self.frame
            self.log(self.frame, "no work left but LATER_ROOMS: going there")
            return self.choose_goal(key, room, here)
        if target is not None:
            d = room.doors[target]
            path = self.find_path(room, here, [(d[0], d[1])])
            if path is not None:
                return ("door", target), path
            # The way on is out of reach (13/15: the door back to 13/13 is
            # 640 up): a crate plan toward it, else give it up.
            self.route_want = target
            if self.try_plan(key, room, here):
                return ("plan",), []
            room.unreachable.add(target)
            self.plan_failed.add(tuple(key))
            self.plan_failed_entry[tuple(key)] = room.entry_door
        return None, None

    def save_room_of(self, sp):
        return next((tuple(p[2:]) for p in self.save_points if p[0] == sp), None)

    def teleport_plan(self, key, goals):
        """A usable save point (teleport list) in a known room other than
        this one, from whose circle a way on foot leads to one of `goals`
        (route_reached; the circle's tile once stood on, else anywhere in
        that room): the one with the fewest rooms on the way."""
        best, goals = None, set(goals)
        for p in self.save_points:
            sp, st, room = p[0], p[1], tuple(p[2:])
            if st != 1 or sp in self.teleport_failed or room == tuple(key) or not self.known(room):
                continue
            if room in goals:
                n = 0
            elif self.route_reached(room, goals, self.save_tiles.get(room)) is not None:
                n = self.reached[1]
            else:
                continue
            if best is None or n < best[0]:
                best = (n, sp)
        return best and best[1]

    def key_door_rooms(self):
        """Known rooms with a door locked by an item Ashley carries that
        leads to a room not visited yet (bot_state.c lockdoors: [x, z,
        state, item, ...])."""
        out = []
        for k, r in sorted(self.rooms.items()):
            if k in self.later_rooms() or not self.known(k):
                continue
            locked = {(ld[0], ld[1]) for ld in r.lockdoors or [] if ld[3] and ld[3] in self.items}
            if any((d[0], d[1]) in locked and not self.known(self.dest(k, i, d))
                   and (self.later_ok is not False or self.dest(k, i, d) not in self.later_rooms())
                   for i, d in self.open_doors(r)):
                out.append(k)
        return out

    def route_to_room(self, key, goal, skip=(), here=None):
        """First door to take from `key` toward the known room `goal`
        (breadth-first over the open doors to known rooms), or None.
        Doors of `key` in `skip` are left out. With `here`, only doors
        reached from where Ashley stands or comes in count."""
        if here is not None:
            return self.route_reached(key, goal, here)
        prev = {key: None}
        queue = collections.deque([key])
        while queue:
            cur = queue.popleft()
            if cur == goal:
                while prev[cur][0] != key:
                    cur = prev[cur][0]
                return prev[cur][1]
            for i, d in self.open_doors(self.rooms[cur]):
                if cur == key and i in skip:
                    continue
                dest = self.dest(cur, i, d)
                if dest == goal and dest not in prev:
                    prev[dest] = (cur, i)  # the goal itself need not be known yet
                    queue.appendleft(dest)
                elif (dest not in prev and self.known(dest)
                      and (dest not in self.later_rooms() or self.later_ok is not False)):
                    prev[dest] = (cur, i)
                    queue.append(dest)
        return None

    def route_reached(self, key, goal, here):
        """route_to_room through rooms by (room, door tile came in by): a
        door counts only with a path to it from there, or an entry recipe
        (god37: the Laurel Sigil's 24/5 was routed from 24/11 through 23/3's
        side door, whose ledge reaches no other door; with no goal there,
        bot.py's wander walked Ashley into the pit for 80000 frames)."""
        def reach(cur, entry, door):
            r = self.rooms[cur]
            if entry is None or entry == door or not r.w:
                return True
            # (not while its recipe waits for a farmed item: 53/31's pier,
            # routed through, ping-pong with 53/29)
            waits = self.farm is not None and self.farm[1] == tuple(cur)
            if (cur, entry) == start and not waits and r.recipe_step < len(self.recipe_steps(cur, r)):
                # Here with a recipe to do: choose_goal runs it toward the
                # door (23/1 from 24/9: only the door back looked reachable,
                # out and in again for good).
                return True
            steps = RECIPES_FROM.get((tuple(cur), entry), RECIPES.get(tuple(cur), ()))
            gate = self.gate_of(cur)
            if (steps and not (gate is not None and entry not in gate[1])
                    and not self.recipe_blocked(cur, entry) and not waits
                    and (tuple(cur) not in FINAL_ROOMS or self.final_ok)):
                # (unless given up in this run, as route_to_unfinished: g43,
                # the key-door route to 24/5 went through 53/12's door 0
                # after its climb failed; no goal, and bot.py's wander walked
                # Ashley into the pits for 730000 frames)
                return True
            if tuple(cur) == tuple(key):
                return self.find_path(r, entry, [door]) is not None
            # Other rooms do not change while Ashley is elsewhere: cached
            # until he enters that room (key_door_rooms routes from every
            # goal choice; g42 ran at 23 fps, 3-5 s a route).
            memo = (tuple(cur), entry, door)
            if memo not in self.reach_memo:
                self.reach_memo[memo] = self.find_path(r, entry, [door]) is not None
            return self.reach_memo[memo]
        start = (tuple(key), here)
        goals = goal if isinstance(goal, (set, frozenset)) else {goal}  # (teleport_plan: any of them)
        prev = {start: None}
        queue = collections.deque([start])
        while queue:
            node = queue.popleft()
            cur, entry = node
            if cur in goals:
                if node == start:
                    return None  # already there
                hops = 1
                while prev[node][0] != start:
                    node, hops = prev[node][0], hops + 1
                self.reached = (cur, hops)
                return prev[node][1]
            for i, d in self.open_doors(self.rooms[cur]):
                dest = self.dest(cur, i, d)
                if dest not in goals and not self.known(dest):
                    continue
                if dest not in goals and dest in self.later_rooms() and self.later_ok is False:
                    continue  # (g44: to 24/5 by 51/26's drop into Bandits' Hollow)
                if not reach(cur, entry, (d[0], d[1])):
                    continue
                dr = self.rooms.get(dest)
                # In by an elevator (door kind 2 or 3): the map has its
                # shaft, not where it stops (25/0 from 24/2): anywhere.
                back = [(e[0], e[1]) if e[2] not in (2, 3) else None for j, e in enumerate(dr.doors)
                        if self.dest(dest, j, e) == cur] if dr is not None else []
                for entry_tile in back or [None]:
                    nxt = (dest, entry_tile)
                    if nxt not in prev:
                        prev[nxt] = (node, i)
                        queue.append(nxt)
        return None

    def recipe_blocked(self, cur, entry):
        """A plan of room cur failed in this run, and coming in by entry
        holds no other recipe than that one (im12: 23/4's doors to 25/x out
        of reach from the west bank after the run west; its run east, from
        24/15's door, was left out too: stuck in 24/15 for good)."""
        cur = tuple(cur)
        if cur not in self.plan_failed:
            return False
        return not ((cur, entry) in RECIPES_FROM and self.plan_failed_entry.get(cur) != entry)

    def chest_recipe_left(self, key, r, entry):
        """Coming in by entry, the room's own recipe (RECIPES_FROM) leads to
        a chest not opened yet (48/21: the Gold Key ledge; every door known,
        it was never gone back to). Not once that recipe failed or was
        given up."""
        key = tuple(key)
        return (bool(RECIPES_FROM.get((key, entry))) and key not in self.plan_failed
                and r.recipe_starts <= RECIPE_STARTS
                and any(len(c) >= 8 and not c[7] and (key, c[5]) not in self.chests_done
                        and (key, c[5]) not in self.chests_looted for c in r.chests))

    def route_to_unfinished(self, key, here=None, loose=False):
        """First door to take from `key` toward the nearest known room that
        still has a reachable-looking door to an unvisited room
        (breadth-first over the doors' destinations). Inside each room only
        doors with a path from where Ashley comes in count (13/17: the pit
        splits the room; going through it looped between two rooms)."""
        def reach(r, entry, door):
            if entry is None or not r.w:
                return True
            # A room with a crate recipe still to do joins its parts once it
            # is done (15/8: the cloudstone across the torrent is reached
            # from a crate): count its doors as reachable.
            if r.recipe_step < len(self.recipe_steps(cur, r)):
                return True
            if cur in self.unlocked:
                return True  # a boss opened a way here (UNLOCKS)
            if (((tuple(cur), entry) in RECIPES_FROM or tuple(cur) in RECIPES)
                    and not self.recipe_blocked(cur, entry)
                    and (tuple(cur) not in FINAL_ROOMS or self.final_ok)):
                # Jumps from there (as route_reached: from 53/7 the way back
                # to 24/5's Laurel door goes over 23/1's and 23/3's leaps;
                # with none, "no work left" for 120000 frames), unless given
                # up in this run (53/12: back to its crate recipe for good).
                return True
            # loose (nothing found otherwise): a room with crates may be
            # joined by a crate plan (13/15 from 13/16: the door to 13/13 is
            # 640 up, a stack of crates there reaches it), unless a plan
            # there failed in this run.
            if loose and r.objects and tuple(cur) not in self.plan_failed:
                return True
            return entry == door or self.find_path(r, entry, [door]) is not None
        start = (key, here)
        prev = {start: None}
        queue = collections.deque([start])
        while queue:
            node = queue.popleft()
            cur, entry = node
            r = self.rooms[cur]
            # A door found unreachable was so from where Ashley stood; with a
            # known entry, reach() decides (15/6: the doors to 17/0 are on
            # the north bank, reached from 15/8 across the torrent).
            # A room whose fight was given up in an earlier run counts too
            # (New Game run: the 14/0 Lizardmen fight was lost; their chest,
            # which appears when they die, holds the Lily Sigil for 13/12's
            # door: with every door known the bot stood still for good).
            if cur != key and tuple(cur) not in self.dead_rooms and (any(not self.known(self.dest(cur, i, d))
                                   and (self.later_ok is not False or self.dest(cur, i, d) not in self.later_rooms())
                                   and (i not in r.unreachable or entry is not None)
                                   and reach(r, entry, (d[0], d[1]))
                                   for i, d in self.open_doors(r))
                               or (cur in self.fights_open and cur not in self.fights_skip)
                               or (entry is not None and self.chest_recipe_left(cur, r, entry))):
                self.unfinished_room = cur  # (for traces)
                step = node
                while prev[step][0] != start:
                    step = prev[step][0]
                return prev[step][1]
            for i, d in self.open_doors(r):
                dest = self.dest(cur, i, d)
                if not self.known(dest) or (dest in self.later_rooms() and self.later_ok is False and dest != key):
                    continue
                if cur == key and i in r.unreachable and (
                        here is None or self.find_path(r, here, [(d[0], d[1])]) is None):
                    # Marked from elsewhere in the room (15/8: from the north
                    # bank; across the torrent Ashley stood next to it and
                    # was sent back over the cloudstone, into the water).
                    continue
                if cur != key and not reach(r, entry, (d[0], d[1])):
                    continue  # (from here, choose_goal tries a crate plan first)
                dr = self.rooms[dest]
                back = [(e[0], e[1]) for j, e in enumerate(dr.doors) if self.dest(dest, j, e) == cur]
                # Several doors lead back (15/8's two doors both open into
                # 15/6, on either bank): with as many doors here to there,
                # pair them in order along the wall ((0, 2) <-> (21, 3),
                # (0, 15) <-> (21, 16)); else try every entry.
                mine = sorted((e[1], e[0]) for j, e in enumerate(r.doors) if self.dest(cur, j, e) == dest)
                if len(back) > 1 and len(mine) == len(back):
                    rank = mine.index((d[1], d[0]))
                    back = [sorted(back, key=lambda t: (t[1], t[0]))[rank]]
                for entry_tile in back or [None]:
                    nxt = (dest, entry_tile)
                    if nxt in prev or any(n[0] == dest and n[1] is None for n in prev):
                        continue
                    if (dest == key and here is not None and entry_tile is not None
                            and self.find_path(self.rooms[key], here, [entry_tile]) is not None):
                        # Back into the start room by a door Ashley can walk
                        # to anyway: no other part of it (15/6 -> 17/0 -> 15/6
                        # from beside 17/0's door, ~110 times in 48000 frames).
                        continue
                    prev[nxt] = (node, i)
                    queue.append(nxt)
        return None

    # -- driving -------------------------------------------------------------
    def explore(self, s, frame):
        """Buttons for one frame of exploring, or None when there is nothing
        left to do from here (no reachable door)."""
        key = self.update(s)
        room = self.rooms[key]
        room.key = key
        # Frames spent elsewhere (a heal or RISK menu, a fight) do not count
        # against a step's timeout (15/4 in the emulator: a RISK menu right
        # after the door step began used up its time; the door was dropped).
        if self.step_start is not None and frame - self.frame > 2:
            self.step_start = (self.step_start[0], self.step_start[1] + frame - self.frame - 1)
            sk = self.step_start[0]
            # Only with the message box up meanwhile (bot.py sets msg_frame;
            # ngp14 32/6: an enemy out of reach restarted a fight every 83
            # frames, each counted as a refusal).
            if (self.door_press is not None and sk == ("door", self.door_press[0])
                    and self.frame - self.door_press[1] < 15 and self.msg_frame > self.frame):
                t = self.door_press[0]
                self.door_refused[t] += 1
                self.door_press = None
                if self.door_refused[t] >= DOOR_REFUSALS:
                    room.failed_doors |= {i for i, d in enumerate(room.doors) if (d[0], d[1]) == t}
                    self.log(frame, "door object at %s of zone %d room %d refused %d times (opens "
                             "from the other side?): given up" % ((t,) + key + (self.door_refused[t],)))
                    self.goal, self.path, self.step_start = None, [], None
        self.frame = frame
        if room.w == 0 or frame - self.entered < SETTLE_FRAMES:
            return 0 if room.w else None
        if self.riding is None and "pos" in s:
            # Standing at a stop's height on its tile over a pit: on the
            # cloudstone (50/8: boarded 60 from its centre, over the pit).
            t = self.tile_of(s["pos"])
            for i, k, dt, ph in self.docks(room):
                if t == dt and t in room.pits and abs(s["pos"][1] - ph) < 64:
                    self.riding = ("cs", i, k)
                    if self.path and self.path[0] == self.riding:
                        self.path.pop(0)
                    break
            else:
                # Landed on it between its stops (a BOARD_JUMPS jump): riding
                # towards the stop it travels to.
                for i, c in enumerate(room.cloudstones):
                    if (abs(s["pos"][0] - c[0]) < 64 and abs(s["pos"][2] - c[2]) < 64
                            and abs(s["pos"][1] + c[1]) < 64):
                        self.riding = ("cs", i, c[4] & 1)
                        if self.path and self.path[0] == self.riding:
                            self.path.pop(0)  # (else ride on to the path's stop)
                        break
        elif (self.riding is not None and "pos" in s and self.riding[1] < len(room.cloudstones)
              and self.gap is None):
            c = room.cloudstones[self.riding[1]]
            # (Not during a gap jump: 50/8's jump off the north stop starts
            # from the platform's edge.)
            if max(abs(s["pos"][0] - c[0]), abs(s["pos"][2] - c[2])) > 2 * TILE:
                # Off the platform (15/8: stepped onto the north bank in a
                # fight; still "riding", the path to the door started from
                # the platform's far stop and walked Ashley into the torrent).
                self.log(frame, "off the cloudstone at %s" % (self.tile_of(s["pos"]),))
                self.riding, self.path, self.goal = None, [], None
        here = self.riding or self.tile_of(s["pos"])
        if self.riding is None:
            room.visited.add(here)

        if self.push is not None:
            return self.push_out(s, frame, key, room, here)
        if self.plan is not None:
            # The way to the plan's first stand tile over a cloudstone (50/8):
            # the ordinary walk below rides it (and jumps off it); the plan
            # takes over again on plain floor.
            want = self.plan.get("lift_from")
            ride = None
            if self.plan.get("phase") == "to_lift" and want is not None and here != want:
                if self.riding is not None or (self.gap is not None and self.gap["jumped"]):
                    ride = True
                else:
                    path = self.find_path(room, here, [want])
                    ride = bool(path) and path[0][0] == "cs"
            if ride:
                if self.goal != ("tile", want) or not self.path:
                    self.goal, self.path = ("tile", want), self.find_path(room, here, [want]) or []
                    self.step_start = None
            else:
                if self.goal is not None and self.goal[0] == "tile" and self.goal[1:] == (want,):
                    self.goal, self.path = None, []
                return self.crate_step(s, frame, key, room, here)

        if self.goal is None or not self.path:
            if frame < self.idle_until:
                return 0 if self.boss_wait else None
            self.boss_wait = False
            self.goal, self.path = self.choose_goal(key, room, here)
            self.step_start = None
            if (self.goal is not None and self.goal[0] == "door" and not self.boss_ready
                    and self.dest(key, self.goal[1], room.doors[self.goal[1]]) in BOSS_ROOMS
                    and self.dest(key, self.goal[1], room.doors[self.goal[1]]) not in self.bosses_done):
                # Into a boss room only at full HP and MP (bot.py sets
                # boss_ready; 40/24: in at MP 36 of 54, no item, died).
                # Standing still meanwhile (HP and MP come back): bot.py's
                # wander walked him off 23/3's side ledge into the pit.
                self.goal, self.path = None, []
                self.idle_until = frame + IDLE_RETRY
                self.boss_wait = True
                return 0
            if self.goal == ("plan",):
                self.goal = None
                return 0  # try_plan set self.plan
            if self.goal is None:
                if self.try_plan(key, room, here):
                    return 0
                # Nothing to do from here: the route search takes 0.2 s in a
                # big zone; do not run it every frame (5 frames/s in 15/0).
                self.idle_until = frame + IDLE_RETRY
                return None
        if self.path and here == self.path[0]:
            self.path.pop(0)
            self.step_start = None
        if self.gap is not None and self.gap["jumped"] is not None:
            g = self.gap
            if g.get("board") and room.key in BOARD_FLIGHT_ROOM and "pos" in s:
                # A short jump on: let go of the direction once over the
                # platform's centre (51/7: held, he flew 200 past it).
                c = room.cloudstones[g["board"][1]]
                dx, dz = g["nxt"][0] - g["start"][0], g["nxt"][1] - g["start"][1]
                if (s["pos"][0] - c[0]) * dx + (s["pos"][2] - c[2]) * dz >= 0:
                    g["over"] = True
            pad = self.gap_air(frame, room, self.tile_of(s["pos"]) if self.riding else here, s["pos"][1])
            if pad is not None:
                return pad
        if self.path and (self.path[0][0] == "cs" or here[0] == "cs"):
            return self.platform_step(s, frame, room, here)
        if self.goal is not None and self.goal[0] == "lever" and not self.path:
            return self.lever_step(s, frame, key, room, here)
        if self.goal is not None and self.goal[0] == "chest":
            if not any(c[5] == self.goal[1] and not c[7] for c in room.chests if len(c) >= 8):
                self.goal, self.path, self.step_start = None, [], None  # opened
            elif not self.path or here == self.goal[2]:
                return self.chest_step(s, frame, key, room, here)
        if self.goal is not None and self.goal[0] == "tile" and not self.path:
            self.goal = None  # explored that tile
            return 0
        if not self.path:
            # On the door tile: walk on out of the room.
            i = self.goal[1]
            d = room.doors[i]
            self.push = (i, frame, self.outward(room, d))
            self.last_door = (key, i)
            return self.push_out(s, frame, key, room, here)
        nxt = self.path[0]
        if nxt[0] != "cs" and max(abs(nxt[0] - here[0]), abs(nxt[1] - here[1])) > 1:
            self.long_gaps = True  # a planned step: any gap length
            try:
                ok = nxt in set(self.gaps(room, here))
            finally:
                self.long_gaps = False
            if not ok:
                # Fell short onto a tile in between: not a gap from here.
                # Blocked after GAP_FAILS such falls (40/23: one fall into
                # the river blocked the only way over it for the whole run).
                if self.gap is not None:
                    step = (self.gap["start"], nxt)
                    room.gap_fails[step] = room.gap_fails.get(step, 0) + 1
                    self.log(frame, "gap jump from %s to %s: landed on %s (%d)"
                             % (step[0], nxt, here, room.gap_fails[step]))
                    if room.gap_fails[step] >= GAP_FAILS:
                        room.blocked_steps.add(step)
                else:
                    # Planned, yet no gap from this tile (the route search
                    # and gaps() disagree): avoid it, or the same path comes
                    # back next frame and every step clock restarts (real1,
                    # 40/17: stuck on (7,4) for good, silently).
                    room.blocked_steps.add((here, nxt))
                    if self.step_start is not None and self.step_start[0] == ("step", nxt):
                        # Bounced back off a walking step onto the tile before
                        # (real1, 40/17: (14,8) -> (15,9) is a climb from the
                        # tile's low edge): its time counts toward giving up
                        # the tile, or each bounce restarts the clock for good.
                        self.step_tries[nxt] += frame - self.step_start[1]
                        if self.step_tries[nxt] > STEP_TIMEOUT * TILE_GIVE_UP:
                            room.blocked_steps |= {((nxt[0] + dx, nxt[1] + dz), nxt)
                                                   for dx in (-1, 0, 1) for dz in (-1, 0, 1)}
                            self.log(frame, "tile %s of zone %d room %d out of reach (%d frames "
                                     "of bounced tries)" % ((nxt,) + room.key + (self.step_tries[nxt],)))
                self.goal, self.path, self.step_start, self.gap = None, [], None, None
                return 0
            if self.step_start is None or self.step_start[0] != here:
                self.step_start = (here, frame)
            elif frame - self.step_start[1] > JUMP_TIMEOUT:
                room.blocked_steps.add((here, nxt))
                self.goal, self.path, self.step_start, self.gap = None, [], None, None
                return 0
            return self.gap_step(s, frame, room, here, nxt)
        door = [d for d in room.lockdoors if (d[0], d[1]) == nxt]
        up = room.height(*here) - room.height(*nxt) if nxt[0] != "cs" and room.walkable(*nxt) else 0
        # Too high to climb; onto crates a full 256 needs the jump too
        # (13/13: two roll cubes, Ashley walked into them for 150 frames).
        jump = up > CLIMB or (up == CLIMB and nxt in room.objects)
        timeout = (DOOR_OPEN_FRAMES if door else JUMP_TIMEOUT if jump else STEP_TIMEOUT)
        # A door step is timed by the door: turning to face it may move
        # Ashley to the next tile, and the clock must not start again (a
        # door latched from the other side, 15/12 -> 15/3, was tried forever).
        # Timed by the target too: drifting between tiles while trying it
        # must not restart the clock (40/16: the climb from (11,6) onto
        # (10,7) failed for 250000 frames, Ashley going (11,6) <-> (10,6)).
        step_key = ("door", nxt) if door else ("step", nxt)
        if self.step_start is None or self.step_start[0] != step_key:
            self.step_start = (step_key, frame)
            self.step_from = set()
        self.step_from.add(here)
        if not door and frame - self.step_start[1] > STEP_WALK:
            # Time on a tile beyond a plain walk there adds up over tries
            # from anywhere: past TILE_GIVE_UP step timeouts the tile is out
            # of reach (40/16: the ridge, tried from tile after tile, and
            # two first steps taking turns restarted each clock).
            self.step_tries[nxt] += 1
            if self.step_tries[nxt] > timeout * TILE_GIVE_UP:
                room.blocked_steps |= {((nxt[0] + dx, nxt[1] + dz), nxt)
                                       for dx in (-1, 0, 1) for dz in (-1, 0, 1)}
                self.log(frame, "tile %s of zone %d room %d out of reach (%d frames of tries)"
                         % ((nxt,) + room.key + (self.step_tries[nxt],)))
                self.goal, self.path, self.step_start = None, [], None
                return 0
        if frame - self.step_start[1] > timeout:
            # Cannot get there from here (a ledge, an object): avoid the step
            # (from every tile it was tried from).
            room.blocked_steps |= {(t, nxt) for t in self.step_from}
            if door:
                room.failed_doors |= {i for i, d in enumerate(room.doors) if (d[0], d[1]) == nxt}
                self.log(frame, "door object at %s does not open" % (nxt,))
            self.goal, self.path, self.step_start = None, [], None
            return 0
        pad = self.move_toward(s, frame, nxt[0] * TILE + TILE // 2, nxt[1] * TILE + TILE // 2)
        if door and self.camera() is not None and frame - self.step_start[1] >= 60:
            # Cross works only facing the door squarely: with the camera
            # estimate a little off, Ashley slid along the wall facing 45
            # degrees away (15/4 in the emulator). Turn between presses
            # through the directions around the door's.
            a = math.atan2(nxt[1] * TILE + TILE // 2 - s["pos"][2], nxt[0] * TILE + TILE // 2 - s["pos"][0])
            a += (0, math.pi / 4, -math.pi / 4)[(frame - self.step_start[1]) // 20 % 3]
            pad = self.pad_toward(math.cos(a), math.sin(a))
        if door and (frame - self.step_start[1]) % 20 == 10:
            # A closed door: Cross opens it when Ashley faces it (146C.c
            # func_80073AFC; a locked one only got here if open_doors found
            # its key or its "used" flag).
            # (ngp14 32/6: given up, it stayed route_keep: chosen again
            # 8600 times.)
            pad = CROSS
            self.door_press = (nxt, frame)
        if jump and not door:
            line = self.jump_line_up(s, frame, here, nxt)
            if line is not None:
                return line
        if jump and self.camera() is not None and (frame - self.step_start[1]) % 30 == 10:
            pad |= SQUARE  # too high to climb: jump at it, the grab pulls Ashley up
        return pad

    def board_step(self, s, frame, room, here, nxt, d):
        """A BOARD_JUMPS jump: to the tile's edge facing the track, then
        Square when the platform will be in line on landing (its speed
        from the last frames)."""
        c = room.cloudstones[nxt[1]]
        along = 0 if d[0] == 0 else 2      # the track runs across the jump
        line = here[0 if along == 0 else 1] * TILE + TILE // 2
        prev = getattr(self, "board_prev", None)
        v = c[along] - prev[1] if prev is not None and prev[0] == frame - 1 else 0
        self.board_prev = (frame, c[along])

        def ready():
            if c[8][0][1] != c[8][1][1]:
                # A lift (24/2): only while it waits at the stop boarded.
                return bool(c[3]) and abs(c[1] - c[8][nxt[2]][1] // 4096) < 24
            # Where it will be on landing, turned back at its stops (51/7:
            # it runs its 256-unit track in 32 frames, both ways).
            lo, hi = sorted(w[along] // 4096 for w in c[8][:2])
            at = c[along] + v * BOARD_FLIGHT_ROOM.get(room.key, BOARD_FLIGHT)
            if hi > lo:
                at = (at - lo) % (2 * (hi - lo))
                at = lo + (at if at <= hi - lo else 2 * (hi - lo) - at)
            return abs(at - line) < BOARD_WINDOW

        target = (here[0] + d[0] * 4, here[1] + d[1] * 4)
        pad = self.gap_step(s, frame, room, here, target, ready)
        self.gap["board"] = nxt
        return pad

    def grab_step(self, s, frame, room, here, nxt, delay=GRAB_PAD_DELAY):
        """A BOARD_GRABS boarding: to the tile's centre, still, Square, then
        the pad toward the platform: on once Ashley is higher than a jump
        goes; back on the tile: tried again, given up after BOARD_TRIES."""
        c = room.cloudstones[nxt[1]]
        p = s["pos"]
        g = self.gap if self.gap is not None and self.gap.get("grab") == nxt else None
        if g is None:
            g = self.gap = {"grab": nxt, "start": here, "nxt": nxt, "t0": None, "tries": 0,
                            "jumped": None}
        ctile = (c[0] // TILE, c[2] // TILE)
        top = room.height(*here) - room.objects.get(here, 0)  # (24/2: from a crate)
        if p[1] < top - 180:  # (a jump peaks ~135 up; on it he hangs over this tile)
            self.riding, self.gap, self.step_start = nxt, None, None
            self.path.pop(0)
            self.log(frame, "grabbed the cloudstone over %s" % (ctile,))
            return 0
        cx, cz = here[0] * TILE + TILE // 2, here[1] * TILE + TILE // 2
        if g["t0"] is None:
            if math.hypot(p[0] - cx, p[2] - cz) > 12:
                return self.move_toward(s, frame, cx, cz) if frame % 4 else 0
            w = [v // 4096 for v in c[8][nxt[2]][:3]]
            if c[8][0][1] != c[8][1][1] and not ((c[3] or c[:3] == w) and abs(c[1] - w[1]) < 24):
                # A lift (24/2): jump while it waits at the stop boarded.
                # One waiting for a rider has its flag at 0, resting right
                # at the stop (im9: 24/13's lift up to 23/5; Ashley stood
                # under it for 1430000 frames).
                if frame - g.setdefault("wait0", frame) > PLATFORM_TIMEOUT:
                    room.blocked_steps.add((here, nxt))
                    self.log(frame, "cloudstone over %s never came to its stop: given up" % (ctile,))
                    self.goal, self.path, self.gap = None, [], None
                return 0
            g["t0"] = frame
            return 0
        t = frame - g["t0"]
        if t < 4:
            return 0
        if t < 7:
            return SQUARE
        if t < 7 + delay + GRAB_HOLD:
            return self.move_toward(s, frame, c[0], c[2]) if t >= 4 + delay else 0
        if t > 120:
            g["tries"] += 1
            g["t0"] = None
            if g["tries"] >= BOARD_TRIES:
                room.blocked_steps.add((here, nxt))
                self.log(frame, "cloudstone grab from %s given up" % (here,))
                self.goal, self.path, self.gap = None, [], None
        return 0

    def platform_step(self, s, frame, room, here):
        """Boards, rides or leaves a cloudstone: only while it is docked."""
        nxt = self.path[0]
        if nxt[0] == "cs" and here[0] != "cs":
            for bt, i, d, *_ in BOARD_JUMPS.get(room.key, ()):
                if here == bt and nxt[1] == i:
                    return self.board_step(s, frame, room, here, nxt, d)
            for bt, i, *dly in BOARD_GRABS.get(room.key, ()):
                if here == bt and nxt[1] == i:
                    return self.grab_step(s, frame, room, here, nxt, dly[0] if dly else GRAB_PAD_DELAY)
        target = nxt if nxt[0] == "cs" else here
        i, k = target[1], target[2]
        c = room.cloudstones[i]
        wx, _, wz = (v // 4096 for v in c[8][k][:3])
        # Docked: its flag (a shuttle's pause at a stop), or resting right
        # at the stop (an elevator waiting for a rider has the flag at 0:
        # 22/7's lift up to 24/7, Ashley waited beside it for good).
        wy = c[8][k][1] // 4096
        # The height too: a lift's stops share x and z (25/1's lift to 25/3
        # docked at the top read as docked at the bottom; Ashley stood under it).
        docked_here = ((c[3] or (c[0], c[1], c[2]) == (wx, wy, wz))
                       and abs(c[0] - wx) < 24 and abs(c[2] - wz) < 24 and abs(c[1] - wy) < 48)
        if self.step_start is None or self.step_start[0] != (here, nxt):
            self.step_start = ((here, nxt), frame)
        elif frame - self.step_start[1] > PLATFORM_TIMEOUT:
            room.blocked_steps.add((here, nxt))
            self.goal, self.path, self.step_start, self.riding = None, [], None, None
            return 0
        if nxt[0] == "cs" and here[0] != "cs":       # board at stop k
            if not docked_here:
                # Wait for it, not under it: a lift coming down onto
                # Ashley stops there (im13: 25/1's lift up to 25/3 hung at
                # -296 over his head, 72 from its centre, for 3600 frames).
                p = s["pos"]
                dx, dz = p[0] - c[0], p[2] - c[2]
                dist = math.hypot(dx, dz)
                # Only one on its way to this stop, between stops: one resting
                # at its other stop comes when Ashley waits by it (22/7).
                moving = c[4] == k and not any(
                    [v // 4096 for v in w[:3]] == list(c[:3]) for w in c[8][:2])
                if moving and -c[1] < p[1] and dist < LIFT_CLEAR:
                    if dist < 1:
                        dx, dz, dist = 0, 1, 1
                    return self.move_toward(s, frame, c[0] + dx * LIFT_CLEAR / dist * 1.5,
                                            c[2] + dz * LIFT_CLEAR / dist * 1.5)
                return 0
            # On it: near its centre, or on its stop's tile (50/8: Ashley
            # stops 60 from the centre, over the pit around it).
            if (math.hypot(s["pos"][0] - c[0], s["pos"][2] - c[2]) < 40
                    or self.tile_of(s["pos"]) == (wx // TILE, wz // TILE)):
                self.riding = nxt
                self.path.pop(0)
                self.step_start = None
                return 0
            return self.move_toward(s, frame, c[0], c[2])
        if nxt[0] == "cs":                           # ride to stop k
            if docked_here:
                self.riding = nxt
                self.path.pop(0)
                self.step_start = None
            return 0
        # Leave the platform onto tile nxt (here is the stop it is at).
        if self.tile_of(s["pos"]) == nxt and (self.gap is None or self.gap["jumped"] is None):
            self.riding = None
            self.gap = None
            self.path.pop(0)
            self.step_start = None
            return 0
        dock = (wx // TILE, wz // TILE)
        if (abs(nxt[0] - dock[0]) + abs(nxt[1] - dock[1]) > 1 and room.key in MOVING_JUMPS
                and here[0] == "cs"):
            return self.moving_jump(s, frame, here, dock, nxt, c, (wx, wz))
        if abs(nxt[0] - dock[0]) + abs(nxt[1] - dock[1]) > 1:
            # A gap jump off the platform: start only while it is docked.
            if not docked_here and (self.gap is None or self.gap.get("cs") != here):
                return 0
            pad = self.gap_step(s, frame, room, dock, nxt)
            if self.gap is not None:  # (gap_step clears it when it gives the jump up)
                self.gap["cs"] = here
            return pad
        if not docked_here:
            return 0
        if self.tile_of(s["pos"]) == nxt:
            self.riding = None
            self.path.pop(0)
            self.step_start = None
            return 0
        return self.move_toward(s, frame, nxt[0] * TILE + TILE // 2, nxt[1] * TILE + TILE // 2)

    def moving_jump(self, s, frame, here, dock, nxt, c, stop):
        """A jump off a cloudstone that does not wait (MOVING_JUMPS): walk to
        the platform's edge facing the target (Ashley stops there, as at a
        ledge; held on, he walks off), let go and ride there until it
        carries him onto the target's line, then Square with the direction.
        gap_air does the rest."""
        dx = (nxt[0] > dock[0]) - (nxt[0] < dock[0])
        dz = (nxt[1] > dock[1]) - (nxt[1] < dock[1])
        if s.get("drawn"):
            return CROSS if frame % 20 < 3 else 0
        if self.camera() is None:
            return 0  # (not learnt on a platform; PLATFORM_TIMEOUT ends the wait)
        along, perp = (0, 2) if dx else (2, 0)
        d = dx or dz
        line = (nxt[1] if dx else nxt[0]) * TILE + TILE // 2
        g = self.gap
        if g is None or g.get("cs") != here or g["nxt"] != nxt:
            g = self.gap = {"start": dock, "nxt": nxt, "cs": here, "jumped": None, "prev": None,
                            "pad": self.pad_toward(dx * 100, dz * 100)}
            self.log(frame, "jump off the moving cloudstone toward %s" % (nxt,))
        if self.last_room in MOVING_JUMP_ITEM and not g.get("item"):
            # An item first (guide, 51/7: "if your agility is low then use
            # Invigorate or Faerie Wings"; without one the jump fell short
            # three times in a row, ngp7).
            item = MOVING_JUMP_ITEM[self.last_room]
            if item not in self.items:
                g["item"] = "none"
            elif not g.get("item_asked"):
                self.want_item, self.item_used, g["item_asked"] = item, None, frame
                self.log(frame, "asking for item %d before the jump" % item)
                return 0
            elif self.item_used is None and frame - g["item_asked"] < 900:
                return 0
            else:
                self.want_item, g["item"] = None, "used"
        pa, pp = s["pos"][along], s["pos"][perp]
        rel = pa - c[along]  # (55/5: the platform also moves along the jump)
        prev, g["prev"] = g["prev"], rel
        if rel * d < MOVE_EDGE:
            # Not at the edge: there, on the platform the stop puts on the
            # line (51/7: Ashley rode 57 off its centre).
            want_p = c[perp] + line - stop[0 if perp == 0 else 1]
            if abs(pp - want_p) > 24:
                v = ((c[along] + d * MOVE_EDGE // 2) - pa, want_p - pp)
                return self.pad_toward(*(v if along == 0 else v[::-1]))
            return g["pad"]
        if prev != rel:
            return 0  # stopping at the edge (let go: held, he walks off)
        err = ((s.get("facing", 0) - GAP_FACING[(dx, dz)] + 2048) & 0xFFF) - 2048
        cprev, g["cprev"] = g.get("cprev"), (c[0], c[2])
        if (c[3] or cprev is None or cprev == (c[0], c[2])
                or (c[along] - cprev[along // 2]) * d < 0):
            # Docked or still, or moving away from the target: no momentum (55/5
            # waits 60 at a stop and runs north-west, the jump goes west:
            # from the stopped platform Ashley caught the far ledge or fell;
            # leaving it, he fell short): the next pass.
            return 0
        if abs(pp - line) < MOVE_WINDOW and abs(err) <= GAP_FACING_ERR:
            g["jumped"] = frame
            return g["pad"] | SQUARE
        return 0

    # -- crates ----------------------------------------------------------------
    def later_rooms(self):
        """LATER_ROOMS without those whose LATER_UNTIL items are carried."""
        return {k for k in LATER_ROOMS
                if not (k in LATER_UNTIL and all(i in self.items for i in LATER_UNTIL[k]))}

    def wanted_doors(self, key, room):
        """Doors worth opening a way to: to a room not visited yet."""
        return [(i, d) for i, d in self.open_doors(room) if not self.known(self.dest(key, i, d))]

    def plan_crate(self, key, room, here):
        """Looks for one crate move (lift it from a side, carry it, put it
        down on the tile in front) after which a wanted door has a path.
        Returns the plan, or None."""
        doors = self.wanted_doors(key, room)
        if self.route_want is not None and self.route_want < len(room.doors) and all(
                i != self.route_want for i, _ in doors):
            doors.append((self.route_want, room.doors[self.route_want]))
        wanted = [("door %d" % i, (d[0], d[1]), None) for i, d in doors]
        wanted += [("lever at %s" % (v[0],), t, None) for t, v in self.lever_stands(room).items()]
        wanted += [("chest %d" % c[5], self.chest_stand(c), c) for c in room.chests
                   if len(c) >= 8 and not c[7] and (key, c[5]) not in self.chests_done
                   and (key, c[5]) not in self.chests_looted
                   and not (self.chest_height_ok(room, c)
                            and self.find_path(room, here, [self.chest_stand(c)]) is not None)]
        if not wanted and not any(st[0] == "check" for st in
                                  self.recipe_steps(key, room)[room.recipe_step:]):
            return None  # (a "check" is work of its own: 25/4's stairs trigger)
        plan = self.recipe_plan(key, room)  # (also in rooms with no crate: 30/0's leap)
        if plan is not None:
            return plan
        if not room.crates:
            return None
        if room.crate_moves >= MAX_CRATE_MOVES:
            return None  # the planner's model does not match this room
        saved = dict(room.objects)
        best = None
        try:
            # One try per stack: only its top crate can be lifted.
            stacks = {(c[4], c[5]) for c in room.crates if c[9] in LIFTABLE}
            for src in stacks:
                for dx, dz in QUAD_STEP.values():
                    lift_from = (src[0] - dx, src[1] - dz)
                    if not room.walkable(*lift_from) or lift_from in room.objects:
                        continue
                    to_lift = self.find_path(room, here, [lift_from])
                    if to_lift is None and lift_from != here:
                        continue
                    breaks = self.breaks_to_lift(room, src, lift_from, saved)
                    if breaks is None:
                        continue
                    room.objects = dict(saved)
                    room.objects[src] -= CRATE_HEIGHT * (breaks + 1)
                    if room.objects[src] <= 0:
                        del room.objects[src]
                    for z in range(room.h):
                        for x in range(room.w):
                            drop_from = (x, z)
                            if not room.walkable(*drop_from) or drop_from in room.objects:
                                continue
                            for ex, ez in QUAD_STEP.values():
                                dst = (x + ex, z + ez)
                                if (src, dst) in room.failed_plans or dst == src:
                                    continue
                                if (not room.walkable(*dst) or dst in room.objects
                                        or room.height(*dst) != room.height(*drop_from)
                                        or any((d[0], d[1]) == dst for d in room.doors)):
                                    continue
                                carry = self.find_path(room, lift_from, [drop_from], True)
                                if carry is None and drop_from != lift_from:
                                    continue
                                room.objects[dst] = CRATE_HEIGHT
                                for target in wanted:
                                    i = target[0]
                                    after = self.goal_ok(room, drop_from, target)
                                    if after is not None:
                                        cost = (len(to_lift or []) + len(carry or []) + len(after)
                                                + 5 * breaks)
                                        if best is None or cost < best[0]:
                                            best = (cost, dict(src=src, dst=dst, lift_from=lift_from,
                                                               drop_from=drop_from, target=i,
                                                               breaks=breaks))
                                del room.objects[dst]
                    room.objects = dict(saved)
        finally:
            room.objects = saved
        if best is None:
            best = self.plan_stack(key, room, here, wanted)
        if best is None and room.pushes < MAX_PUSHES:
            best = self.plan_push(room, here, wanted)
        if best is None:
            return None
        plan = best[1]
        plan.update(phase="to_lift", start=self.frame,
                    left=saved[plan["src"]] - CRATE_HEIGHT * plan["breaks"])
        return plan

    def try_plan(self, key, room, here):
        """Looks for a crate plan (sets self.plan, returns True). The search
        is slow: it runs again only when the room changes (a crate moved, a
        door opened) or Ashley stands elsewhere."""
        sig = (key, here, tuple(sorted(room.objects.items())), json.dumps(room.doors),
               json.dumps(room.lockdoors), tuple(sorted(self.items)), self.route_want)
        if sig == self.no_plan:
            return False
        # Failed searches with the crates as they are, from any tile: after
        # PLAN_MISS_MAX, none more (each takes up to seconds; after a death
        # the loose route led back through 13/3 and 13/9 and the run did
        # 1000 frames a minute).
        layout = (key, sig[2], sig[3], sig[4], sig[5], sig[6])
        if self.plan_misses.get(layout, 0) >= PLAN_MISS_MAX:
            return False
        self.plan = self.plan_crate(key, room, here)
        if self.plan is None:
            self.no_plan = sig
            self.plan_misses[layout] = self.plan_misses.get(layout, 0) + 1
            return False
        if self.plan.get("recipe"):
            self.log(self.frame, "crate recipe step %d: %s the crate on %s to %s"
                     % (room.recipe_step, "push" if self.plan.get("push") else
                        "break" if self.plan.get("break_only") else "carry",
                        self.plan["src"], self.plan["dst"]))
            return True
        if self.plan.get("break_only"):
            self.log(self.frame, "crate plan: break the crate on %s (from %s) to push another, "
                     "toward the %s" % (self.plan["src"], self.plan["lift_from"], self.plan["target"]))
            return True
        if self.plan.get("push"):
            self.log(self.frame, "crate plan: push the crate on %s to %s (from %s) toward the %s"
                     % (self.plan["src"], self.plan["dst"], self.plan["lift_from"], self.plan["target"]))
            return True
        self.log(self.frame, "crate plan: move the crate on %s to %s (stand on %s, then %s) to "
                 "reach the %s%s" % (self.plan["src"], self.plan["dst"], self.plan["lift_from"],
                                      self.plan["drop_from"], self.plan["target"],
                                      ", after breaking %d crate(s) under it" % self.plan["breaks"]
                                      if self.plan["breaks"] else ""))
        return True

    def gate_of(self, key):
        """The room's ITEM_GATES entry while it holds (item not carried, the
        room beyond not known yet), else None."""
        gate = ITEM_GATES.get(tuple(key or ()))
        if gate is None or gate[0] in self.items or (len(gate) > 2 and self.known(gate[2])):
            return None
        return gate

    def recipe_steps(self, key, room):
        """The room's recipe: by the door tile Ashley came in by, else RECIPES."""
        if tuple(key) in FINAL_ROOMS and not self.final_ok:
            return ()
        gate = self.gate_of(key)
        if gate is not None and room.entry_door not in gate[1]:
            if gate[0] in ITEM_FARMS and self.farm is None and self.farm_back is None:
                self.farm = (gate[0], tuple(key))
                self.log(self.frame, "zone %d room %d waits for item %d: to %s for it"
                         % (tuple(key) + (gate[0], ITEM_FARMS[gate[0]])))
            return ()
        return RECIPES_FROM.get((tuple(key), room.entry_door), RECIPES.get(tuple(key), ()))

    def recipe_plan(self, key, room):
        """The next step of a hand-written crate solution (RECIPES), while
        the crates are where it expects; else None (back to the planner)."""
        steps = self.recipe_steps(key, room)
        if room.recipe_step >= len(steps):
            if room.recipe_starts < RECIPE_STARTS:
                room.recipe_starts = 0  # finished: the next visit starts afresh
            return None
        need = [st[3] for st in steps if st[0] == "runjump" and st[3] not in self.items
                and st[3] in ITEM_FARMS]
        if need and room.recipe_step == 0:
            # Its item first (the pushes would be undone by the way there)
            if self.farm is None:
                self.farm = (need[0], tuple(key))
                self.log(self.frame, "crate recipe of zone %d room %d needs item %d: to %s for it"
                         % (tuple(key) + (need[0], ITEM_FARMS[need[0]])))
            return None
        if room.recipe_step == 0:
            room.recipe_starts += 1
            if room.recipe_starts > RECIPE_STARTS:
                # Started over and over without finishing (god31: 53/21's
                # leap fell for 1000000 frames; god32: 53/28's jump off the
                # cloudstone fell short 1000000 frames): give it up.
                self.log(self.frame, "crate recipe of zone %d room %d: %d starts, given up"
                         % (tuple(key) + (RECIPE_STARTS,)))
                room.recipe_step = len(steps)
                return None
        st = steps[room.recipe_step]
        if st[0] == "leap" and len(st) > 3:
            # From the floor (no crate under the stand tile), Square at
            # "edge" past its centre.
            return dict(src=st[1], dst=st[2], lift_from=st[1], drop_from=st[1], breaks=0,
                        target="recipe step %d" % room.recipe_step, leap=True, edge=st[3],
                        aim=st[4] if len(st) > 4 else None,
                        steer=st[5] if len(st) > 5 else 0,
                        recipe=True, phase="to_lift", start=self.frame, left=0)
        if st[0] == "runjump":
            return dict(src=st[1], dst=st[2], lift_from=st[1], drop_from=st[1], breaks=0,
                        target="recipe step %d" % room.recipe_step, leap=True, item=st[3], edge=20,
                        recipe=True, phase="to_lift", start=self.frame, left=0)
        if st[0] == "check":
            return dict(src=st[1], dst=st[1], lift_from=st[1], drop_from=st[1], breaks=0,
                        target="recipe step %d" % room.recipe_step, check=st[2],
                        recipe=True, phase="to_lift", start=self.frame, left=0)
        if st[0] == "csrun":
            return dict(src=st[1], dst=st[2], lift_from=st[1], drop_from=st[1], breaks=0,
                        target="recipe step %d" % room.recipe_step, csrun=True, run=st[3],
                        recipe=True, phase="run_bank", start=self.frame, left=0)
        if st[0] == "csleap":
            return dict(src=st[1], dst=st[2], lift_from=st[1], drop_from=st[1], breaks=0,
                        target="recipe step %d" % room.recipe_step, csleap=True,
                        recipe=True, phase="cs_wait", start=self.frame, left=0)
        base = [t for t in RECIPE_BASES.get(tuple(key), ()) if t not in room.objects]
        if base:
            # A base crate no step moves is gone (ngp4, 15/0: the bat fight
            # broke the push crate on (7, 2); the last carry crate then had
            # to go 256 up from the floor, which Cross never does).
            if not room.reset_done:
                self.log(self.frame, "crate recipe of zone %d room %d: no base crate on %s, "
                         "leaving to reset the crates" % (tuple(key) + (base[0],)))
                room.reset_done = True
                room.reset_wanted = True
                room.recipe_step = 0
                return None
            self.log(self.frame, "crate recipe of zone %d room %d: no base crate on %s, "
                     "recipe dropped" % (tuple(key) + (base[0],)))
            room.recipe_step = len(steps)
            return None
        if st[1] not in room.objects and st[0] != "leap":
            # Done already (a fall restarts the recipe, but 50/8's fall
            # leaves the crates as they were): go on from the first later
            # step whose crate is in place.
            later = next((j for j in range(room.recipe_step + 1, len(steps))
                          if steps[j][1] in room.objects), None)
            if later is not None:
                self.log(self.frame, "crate recipe of zone %d room %d: resuming at step %d"
                         % (tuple(key) + (later,)))
                room.recipe_step = later
                return self.recipe_plan(key, room)
        if st[1] not in room.objects and st[0] != "leap":
            # A crate the recipe needs is gone (15/0: a strike at an enemy
            # broke one). The game puts a room's crates back when Ashley
            # comes in again: step out and back, then start over, once.
            if not room.reset_done:
                self.log(self.frame, "crate recipe of zone %d room %d: no crate on %s, "
                         "leaving to reset the crates" % (tuple(key) + (st[1],)))
                room.reset_done = True
                room.reset_wanted = True
                room.recipe_step = 0
                return None
            self.log(self.frame, "crate recipe of zone %d room %d: no crate on %s, "
                     "recipe dropped" % (tuple(key) + (st[1],)))
            room.recipe_step = len(steps)
            return None
        if st[0] == "push":
            _, src, dst, stand = st
            plan = dict(src=src, dst=dst, lift_from=stand, drop_from=stand,
                        target="recipe step %d" % room.recipe_step, breaks=0, push=True)
        elif st[0] == "break":
            _, src, stand = st
            plan = dict(src=src, dst=src, lift_from=stand, drop_from=stand,
                        target="recipe step %d" % room.recipe_step, breaks=1, break_only=True)
        elif st[0] == "leap":
            _, stand, to = st
            src = stand
            plan = dict(src=stand, dst=to, lift_from=stand, drop_from=stand,
                        target="recipe step %d" % room.recipe_step, breaks=0, leap=True)
        else:
            _, src, dst, lift_from, drop_from = st
            plan = dict(src=src, dst=dst, lift_from=lift_from, drop_from=drop_from,
                        target="recipe step %d" % room.recipe_step, breaks=0)
        plan.update(recipe=True, phase="to_lift", start=self.frame,
                    left=room.objects.get(src, 0) - CRATE_HEIGHT)
        return plan

    def plan_stack(self, key, room, here, wanted):
        """Two-crate stairs (13/10: an exit 640 above the floor = a stack of
        two (256, climbed) + a jump (384)). Searched from the goal: for any
        tile, would a stack of 1 or 2 crates
        there give a path? Then plan the first crate move onto that tile;
        once done, the next plan (this or plan_crate) adds the next crate.
        Returns (cost, plan) like plan_crate's best, or None."""
        saved = dict(room.objects)
        stacks = {(c[4], c[5]) for c in room.crates if c[9] in LIFTABLE}
        best = None
        try:
            for target in wanted:
                i = target[0]
                for tz in range(room.h):
                    for tx in range(room.w):
                        t = (tx, tz)
                        if (not room.walkable(*t)
                                or any((d[0], d[1]) == t for d in room.doors)):
                            continue
                        have = saved.get(t, 0) // CRATE_HEIGHT
                        spare = sum(1 for c in room.crates
                                    if c[9] in LIFTABLE and (c[4], c[5]) != t)
                        for k in range(1, min(STACK_MAX - have, spare) + 1):
                            room.objects = dict(saved)
                            room.objects[t] = (have + k) * CRATE_HEIGHT
                            if self.goal_ok(room, here, target) is None:
                                continue
                            # Stack works: first move = a crate from another
                            # stack onto t, put down from a tile beside t on
                            # t's floor (a crate on a crate: at most one below).
                            room.objects = dict(saved)
                            for src in stacks - {t}:
                                for dx, dz in QUAD_STEP.values():
                                    lift_from = (src[0] - dx, src[1] - dz)
                                    if not room.walkable(*lift_from) or lift_from in room.objects:
                                        continue
                                    to_lift = self.find_path(room, here, [lift_from])
                                    if to_lift is None and lift_from != here:
                                        continue
                                    breaks = self.breaks_to_lift(room, src, lift_from, saved)
                                    if breaks is None:
                                        continue
                                    room.objects = dict(saved)
                                    room.objects[src] -= CRATE_HEIGHT * (breaks + 1)
                                    if room.objects[src] <= 0:
                                        del room.objects[src]
                                    for ex, ez in QUAD_STEP.values():
                                        drop_from = (t[0] - ex, t[1] - ez)
                                        # Put down on a tile at most 128 above
                                        # the feet (38C1C.c func_800A38E0).
                                        if (not room.walkable(*drop_from) or drop_from in room.objects
                                                or not (room.height(*drop_from) - CRATE_HEIGHT
                                                        <= room.height(*t) <= room.height(*drop_from))
                                                or (src, t) in room.failed_plans):
                                            continue
                                        carry = self.find_path(room, lift_from, [drop_from], True)
                                        if carry is None and drop_from != lift_from:
                                            continue
                                        cost = (len(to_lift or []) + len(carry or []) + 5 * breaks
                                                + 20 * k)
                                        if best is None or cost < best[0]:
                                            best = (cost, dict(src=src, dst=t, lift_from=lift_from,
                                                               drop_from=drop_from, target=i,
                                                               breaks=breaks))
                                    room.objects = dict(saved)
        finally:
            room.objects = saved
        return best

    def plan_push(self, room, here, wanted):
        """Push-crate moves (cube types 0-2, Cross pushes one tile; 13/8:
        push the crate under the ledge, put a carried crate on it, jump).
        Breadth-first over the positions of one push crate; a position
        is good when, with 0-2 crates more on it (lifted later by
        plan_stack), a wanted target has a path. Failing that, a position
        that opens floor Ashley cannot reach now (13/9: roll the cube
        under the raised floor, then push the crate there under the chest).
        A push crate on the tile Ashley must push from is broken first
        (13/9). Returns the first step as a plan, or None. The game
        (func_800A38E0) pushes when the crate's base is 128 above to 64
        below the feet, the tile beyond is not higher than the base and
        holds no crate; it drops if lower."""
        saved = dict(room.objects)
        lifts = len({(c[4], c[5]) for c in room.crates if c[9] in LIFTABLE})
        types = {(c[4], c[5]): c[9] for c in room.crates}
        reach0 = self.reachable(room, here)
        best = None   # (cost, plan) reaching a wanted target
        opener = None  # (-new tiles, cost, plan) opening new floor
        try:
            for c in room.crates:
                p0 = (c[4], c[5])
                if c[9] not in PUSHABLE or saved.get(p0) != CRATE_HEIGHT:
                    continue  # one crate alone on its tile
                rest = dict(saved)
                del rest[p0]
                prev = {p0: None}
                first_break = {}  # first position -> push crate to break first
                queue = collections.deque([(p0, 0)])
                while queue:
                    q, n = queue.popleft()
                    room.objects = dict(rest)
                    room.objects[q] = CRATE_HEIGHT
                    if q != p0:
                        first = q
                        while prev[first] != p0:
                            first = prev[first]
                        d = (first[0] - p0[0], first[1] - p0[1])
                        stand = (p0[0] - d[0], p0[1] - d[1])
                        brk = first_break.get(first)
                        if brk is not None:
                            room.objects.pop(brk, None)
                        for target in wanted:
                            for k in range(0, min(STACK_MAX, lifts) + 1):
                                room.objects[q] = CRATE_HEIGHT * (k + 1)
                                if self.goal_ok(room, here, target) is not None:
                                    break
                            else:
                                continue
                            cost = n + 20 * k
                            if best is None or cost < best[0]:
                                best = (cost, self.push_plan(room, p0, first, stand, brk, target[0]))
                            break
                        room.objects[q] = CRATE_HEIGHT
                        if best is None:
                            new = len(self.reachable(room, here) - reach0 - {q})
                            if new and (opener is None or (-new, n) < opener[:2]):
                                opener = (-new, n, self.push_plan(room, p0, first, stand, brk,
                                                                  "new floor"))
                        if brk is not None:
                            room.objects[brk] = CRATE_HEIGHT
                    if n >= PUSH_DEPTH:
                        continue
                    base = room.height(*q) + CRATE_HEIGHT  # floor under the crate
                    for d in QUAD_STEP.values():
                        stand = (q[0] - d[0], q[1] - d[1])
                        far = (q[0] + d[0], q[1] + d[1])
                        if (far in prev or not room.walkable(*stand) or not room.walkable(*far)
                                or far in room.objects
                                or any((dd[0], dd[1]) == far for dd in room.doors)):
                            continue
                        brk = None
                        if stand in room.objects:
                            # Only for the first push: break a lone push
                            # crate standing there.
                            if (q != p0 or room.objects[stand] != CRATE_HEIGHT
                                    or types.get(stand) not in BREAKABLE):
                                continue
                            brk = stand
                            room.objects.pop(stand)
                        feet = room.height(*stand)
                        ok = (feet - CRATE_HEIGHT <= base <= feet + 64
                              and room.height(*far) >= base  # not higher than the base
                              and (stand == here or self.find_path(room, here, [stand]) is not None
                                   or brk is not None))
                        if brk is not None:
                            room.objects[brk] = CRATE_HEIGHT
                        if not ok:
                            continue
                        prev[far] = q
                        if brk is not None:
                            first_break[far] = brk
                        queue.append((far, n + 1))
        finally:
            room.objects = saved
        if best is None and opener is not None:
            return (opener[1], opener[2])
        return best

    def push_plan(self, room, src, dst, stand, brk, target):
        """The first step of a push sequence: break the crate on the push
        tile (from a free side), or push."""
        if brk is not None:
            for d in QUAD_STEP.values():
                frm = (brk[0] - d[0], brk[1] - d[1])
                if room.walkable(*frm) and frm not in room.objects and frm != src:
                    return dict(src=brk, dst=brk, lift_from=frm, drop_from=frm, target=target,
                                breaks=1, break_only=True)
        return dict(src=src, dst=dst, lift_from=stand, drop_from=stand, target=target,
                    breaks=0, push=True)

    def reachable(self, room, start):
        """Tiles with a path from start."""
        seen = {start}
        queue = collections.deque([start])
        while queue:
            cur = queue.popleft()
            for nxt in self.neighbours(room, cur, False):
                if nxt[0] == "wall":
                    continue
                if nxt not in seen:
                    seen.add(nxt)
                    queue.append(nxt)
        return seen

    def breaks_to_lift(self, room, src, lift_from, objects):
        """How many crates of the stack on src must be broken (attacked)
        before its top crate can be lifted from lift_from, or None if it
        never can. The game (38C1C.c func_800A38E0) lifts a crate whose
        base is at most 128 above Ashley's feet and 64 below them; a hit
        breaks the bottom crate and the ones above drop by 128."""
        stack = objects.get(src, 0) // CRATE_HEIGHT
        ground = room.height(*src) + room.objects.get(src, 0)  # floor under the stack
        feet = room.height(*lift_from)
        for breaks in range(stack):
            base = ground - (stack - breaks - 1) * CRATE_HEIGHT  # y grows downward
            if feet - CRATE_HEIGHT <= base <= feet + 64:
                return breaks
        return None

    def wants_weapon(self):
        """True while a plan needs the weapon drawn (to break crates)."""
        return self.plan is not None and self.plan["phase"] == "break"

    def face(self, s, target_quad, frame):
        """Buttons that turn Ashley toward a quadrant (taps, so he does not
        walk off), or None once he faces it."""
        if quadrant(s.get("facing", 0)) == target_quad:
            return None
        if self.camera() is None:  # walk around first: the D-pad mapping is not known yet
            return self.probe(s, frame)
        if frame % 4:
            return 0
        # The closest pad direction first; it may leave him on a quadrant's
        # edge (30/2: facing 514 for 1800 frames, the camera estimate 2
        # degrees off a diagonal): every 16 frames still not facing it, the
        # next-closest one.
        vx, vz = QUAD_STEP[target_quad]
        c, want = self.camera(), math.atan2(vz, vx)
        pads = sorted(PAD_ANGLE, key=lambda b: abs((c + self.sign * PAD_ANGLE[b] - want + math.pi)
                                                   % (2 * math.pi) - math.pi))
        return pads[(frame // 16) % 3]

    def jump_line_up(self, s, frame, here, nxt):
        """Before a straight jump-grab: buttons that bring Ashley onto the
        middle line of her tile across the jump, or None when she is on it.
        Jumping from near the tile's edge grabbed the higher block beside
        the target (15/0: (11,5) -> (10,5) jumped in place for 150 frames
        at z 656, next to the 448 of (10,4); from z 679 it worked)."""
        dx, dz = nxt[0] - here[0], nxt[1] - here[1]
        cx, cz = here[0] * TILE + TILE // 2, here[1] * TILE + TILE // 2
        off = s["pos"][2] - cz if dx else s["pos"][0] - cx
        if abs(off) <= JUMP_LINE:
            return None
        return self.move_toward(s, frame, cx, cz)

    def csleap_step(self, s, frame, key, room, here, p):
        """A CS_LEAPS step (see there). A fall into the pit puts Ashley back at
        the door and the plan away (update)."""
        L = CS_LEAPS[tuple(key)]
        cs = (s.get("cloudstones") or [None])[0]
        if cs is None or s.get("ui") != 1:
            return 0
        c, pos = cs[:3], s["pos"]
        prev, p["prev_cs"] = p.get("prev_cs"), c
        rising = prev is not None and c[1] > prev[1]
        falling = prev is not None and c[1] < prev[1]
        ph = p["phase"]
        pad = self.pad_toward(*L["pad"]) if self.camera() is not None else 0
        if ph == "cs_wait":
            sx, sz = L["stand"]
            if abs(pos[0] - sx) > 10 or abs(pos[2] - sz) > 12:
                if here != tuple(p["src"]) and abs(pos[0] - sx) + abs(pos[2] - sz) > TILE:
                    path = self.find_path(room, here, [tuple(p["src"])])
                    if path and len(path[0]) == 2 and path[0][0] != "cs":
                        nx, nz = path[0]
                        return self.move_toward(s, frame, nx * TILE + TILE // 2, nz * TILE + TILE // 2)
                return self.move_toward(s, frame, sx, sz)
            if c[0] == L["x"] and rising and c[1] >= L["on"]:
                p["phase"], p["t"] = "cs_board", frame
                self.log(frame, "onto the cloudstone (y %d)" % c[1])
            return 0
        if ph == "cs_board":
            if frame - p["t"] < 3:
                return pad | SQUARE
            if frame - p["t"] < L["board"]:
                return pad
            if frame - p["t"] >= 10 and abs(pos[1] + c[1]) < 48:  # stands on it
                p["phase"] = "cs_ride"
            elif frame - p["t"] > 40:
                p["phase"] = "cs_wait"  # back on the bank
            return 0
        if ph == "cs_ride":
            ox, oz = L["spot"]
            there = abs(pos[0] - c[0] - ox) <= 16 and abs(pos[2] - c[2] - oz) <= 16
            if abs(pos[0] - c[0] - ox) > 12 or abs(pos[2] - c[2] - oz) > 12:
                step = self.pad_toward(c[0] + ox - pos[0], c[2] + oz - pos[2])
            else:
                step = 0
            # (On the spot only: just landed, a jump fell short; else the
            # next loop, ~264 frames.)
            if there and c[0] == L["x"] and falling and L["off"] - 60 < c[1] <= L["off"]:
                p["phase"], p["t"] = "cs_jump", frame
                self.log(frame, "jump off the cloudstone toward %s" % (p["dst"],))
                return 0
            return step
        if ph == "cs_jump":
            if frame - p["t"] < 3:
                return pad | SQUARE
            if frame - p["t"] < 50:
                return pad
            if frame - p["t"] > 120 and here[1] >= p["dst"][1]:
                self.log(frame, "across from the cloudstone, on %s" % (here,))
                room.recipe_step += 1
                room.unreachable.clear()
                self.plan, self.path, self.goal = None, [], None
            return 0
        return 0

    def csrun_step(self, s, frame, key, room, here, p):
        """A CS_RUNS step (see there). A fall puts Ashley back at the door,
        the stones back at their start and the plan away (update)."""
        R = CS_RUNS[(tuple(key), p["run"])]
        cs = s.get("cloudstones") or []
        if s.get("ui") != 1 or self.camera() is None:
            return 0
        pos, z, ph, d = s["pos"], R["z"], p["phase"], R["dir"]
        xs = [c[0] for c in cs]
        go = lambda tx: self.pad_toward(tx - pos[0], z - pos[2])
        on = lambda a, b: (a - b) * d >= 0   # a at or beyond b, going d
        if any(c[0] >= len(xs) for c in R["chain"]) or R["first"][0] >= len(xs):
            return 0
        i0 = R["first"][0]
        if ph == "run_bank":
            if R.get("wing") and not p.get("wing"):
                # A Faerie Wing first (a longer run and jump; bot.py heal()
                # uses nav.want_item)
                if self.want_item is None and not p.get("wing_asked"):
                    self.want_item, p["wing_asked"] = 345, True
                if self.want_item is not None:
                    return 0
                p["wing"] = True
            if abs(pos[0] - R["bank"]) > 10 or abs(pos[2] - z) > 10:
                return self.move_toward(s, frame, R["bank"], z)
            p["phase"], p["k"] = "run_wait", -1
            return 0
        k = p["k"]  # -1: on the bank; 0: on the first stone; j + 1: on chain[j]'s stone
        cur = i0 if k <= 0 else R["chain"][k - 1][0]
        if ph == "run_wait":
            prev, p["p0"] = p.get("p0"), xs[i0]
            if "jump_on" in R:
                # Its x, coming toward the bank, that starts the run-up
                if prev is not None and on(prev, xs[i0]) and xs[i0] != prev and on(R["first"][1], xs[i0]):
                    p["phase"] = "run_leap"
                    self.log(frame, "cloudstone run: run and jump onto stone %d" % i0)
                return 0
            if on(xs[i0], R["first"][1]) if d > 0 else xs[i0] >= R["first"][1]:
                p["phase"] = "run_to"
                self.log(frame, "cloudstone run: onto stone %d" % i0)
            return 0
        if ph == "run_leap":
            if not p.get("t"):
                if on(pos[0], R["jump_on"]):
                    p["t"] = frame
                    return go(pos[0] + d * 4000) | SQUARE
                return go(pos[0] + d * 4000)
            t = frame - p["t"]
            if t < 3:
                return go(pos[0] + d * 4000) | SQUARE
            if t < 60:
                if t > 25 and abs(pos[1] + R["y"]) < 24 and abs(pos[0] - xs[i0]) < 100:
                    p["phase"], p["k"], p["t"] = "run_on", 0, None
                    p["start"] = frame
                    return 0
                return go(pos[0] + d * 4000)
            return 0
        if ph == "run_to":  # walking onto the next stone (k: the one left)
            tgt = cur if k < 0 else R["chain"][k][0]
            if on(pos[0], xs[tgt] - d * 8):
                p["phase"], p["k"] = "run_on", k + 1
                p["start"] = frame  # (the next meeting may be ~1500 frames off)
                return 0
            return go(xs[tgt] + (0 if k < 0 else d * 40))
        if ph == "run_on":
            if pos[1] > -R["y"] + 56:
                return 0  # (falling: update() takes the plan away)
            if k >= len(R["chain"]):  # on the last stone
                prev = p.get("px"); p["px"] = xs[cur]
                if "exit" in R:  # walk off at its stop by the far bank
                    if on(xs[cur], R["exit"]):
                        p["phase"] = "run_off"
                        return go(pos[0] + d * 4000)
                    return go(xs[cur]) if abs(pos[0] - xs[cur]) > 20 else 0
                if (prev is not None and on(xs[cur], prev) and xs[cur] != prev and on(xs[cur], R["jx"])
                        and not on(xs[cur], R["jx"] + d * 64)):  # (later: the next pass)
                    p["phase"], p["t"] = "run_jump", frame
                    self.log(frame, "cloudstone run: jump off stone %d at x %d" % (cur, xs[cur]))
                    return go(pos[0] + d * 4000) | SQUARE
                return go(xs[cur]) if abs(pos[0] - xs[cur]) > 20 else 0
            nxt, stop, nstop, edge, tol = R["chain"][k]
            came = p.get("pn"); p["pn"] = xs[nxt]
            if (xs[cur] == stop and abs(xs[nxt] - nstop) <= tol
                    and came is not None and abs(xs[nxt] - nstop) < abs(came - nstop)):
                # (arriving, not about to leave: its stop lasts ~5 frames)
                p["phase"] = "run_to"
                self.log(frame, "cloudstone run: onto stone %d" % nxt)
                return go(xs[nxt])
            stand = xs[cur] + d * edge
            return go(stand) if abs(pos[0] - stand) > 10 else 0
        if ph in ("run_jump", "run_off"):
            if ph == "run_jump":
                t = frame - p["t"]
                if t < 3:
                    return go(pos[0] + d * 4000) | SQUARE
                if t < R["jh"]:
                    return go(pos[0] + d * 4000)
            if here == tuple(p["dst"]) and pos[1] <= -R["y"] + 24:
                self.log(frame, "cloudstone run: across, on %s" % (here,))
                room.recipe_step += 1
                room.unreachable.clear()
                self.plan, self.path, self.goal = None, [], None
                return 0
            return go(p["dst"][0] * TILE + TILE // 2) if ph == "run_off" else 0
        return 0

    def crate_step(self, s, frame, key, room, here):
        p = self.plan
        # Frames spent elsewhere (fighting: 9/10's bats keep coming back)
        # do not count against the plan.
        if frame - p.get("seen", frame) > 1:
            p["start"] += frame - p["seen"] - 1
        p["seen"] = frame
        if any(e[1] > 0 for e in s.get("enemies") or []) and p.get("paused", 0) < PLAN_TIMEOUT:
            # Nor frames with enemies about, out of reach and left to the
            # plan (51/4: an Imp flying over the floor; both tries ran out
            # of time, the second with 360 frames left to break the crate),
            # up to one more PLAN_TIMEOUT (51/4 again: Imps that stayed up
            # on the ledge held the plan for 850000 frames).
            p["start"] += 1
            p["paused"] = p.get("paused", 0) + 1
        if frame - p["start"] > PLAN_TIMEOUT:
            self.log(frame, "crate plan failed in phase %s" % p["phase"])
            if p["phase"] == "break":
                self.break_failed = True  # bot.py: a longer weapon for the next try
            room.failed_plans.add((p["src"], p["dst"]))
            if p.get("recipe"):
                # 50/18 entered again from above (the crates reset, Ashley on
                # the upper level): its first step cannot be done from there
                # and was tried for 350000 frames. Twice: drop the recipe.
                room.recipe_fails = getattr(room, "recipe_fails", 0) + 1
                if room.recipe_fails >= 2:
                    self.log(frame, "crate recipe of zone %d room %d given up" % tuple(key))
                    room.recipe_step = len(self.recipe_steps(key, room))
            self.plan, self.path, self.goal = None, [], None
            return 0
        ph = p["phase"]
        if ph.startswith("cs_"):
            return self.csleap_step(s, frame, key, room, here, p)
        if ph.startswith("run_"):
            return self.csrun_step(s, frame, key, room, here, p)
        if ph == "check":
            # A map trigger (4DEA8.c requestEvent, "interact facing tile"):
            # face it and press Cross a few times (23/2's lever).
            pad = self.face(s, p["check"], frame)
            if pad is not None:
                return pad
            p["presses"] = p.get("presses", 0) + (frame % 30 == 0)
            if p["presses"] > 4:
                self.log(frame, "checked the tile beside %s (quadrant %d)" % (p["src"], p["check"]))
                room.recipe_step += 1
                for r in self.rooms.values():
                    # A trigger opens doors elsewhere (23/2's lever: 23/4's
                    # door to 25/2, given up on before): try them again.
                    r.failed_doors.clear()
                    r.unreachable.clear()
                    r.blocked_steps.clear()  # (a door object's failure blocks its steps too)
                self.step_tries.clear()
                self.plan, self.path, self.goal = None, [], None
                return 0
            return CROSS if frame % 30 == 0 else 0
        if ph == "leap":
            # Walk at the target until the edge stops Ashley, then Square
            # with the direction held (gap_air's way); landed on it: done.
            tx, tz = p["dst"][0] * TILE + TILE // 2, p["dst"][1] * TILE + TILE // 2
            pos = tuple(s["pos"])
            # "steer": in the air, on toward "aim" until the centre is over
            # the target tile's column or row, then at its centre (23/1:
            # steered at it at once, the leap ran into the rim's corner and
            # a blocked move in the air loses all speed).
            # (STEER_IN inside it: 23/1 from 24/9, turned at 31 in, his
            # diagonal collision point still caught the rim tile, he stopped
            # 40 short of the ledge, too far to grab it, and fell.)
            m = STEER_IN
            late = (p.get("steer") and p.get("jumped") is not None
                    and not (p["dst"][0] * TILE + m < pos[0] < p["dst"][0] * TILE + TILE - m
                             or p["dst"][1] * TILE + m < pos[2] < p["dst"][1] * TILE + TILE - m))
            pad = self.move_toward(s, frame, tx, tz)
            if p.get("aim") and (p.get("jumped") is None or late):
                # Run-up toward "aim" (straight, at full speed), then steer
                # at the target in the air (53/21: diagonal into the wall
                # behind the stand tile he only crept along it, and fell).
                tx, tz = p["aim"][0] * TILE + TILE // 2, p["aim"][1] * TILE + TILE // 2
                pad = self.move_toward(s, frame, tx, tz)
            if p.get("jumped") is None:
                p["still"] = p.get("still", 0) + 1 if pos == p.get("last") else 0
                p["moved"] = p.get("moved", 0) + (pos != p.get("last") and p.get("last") is not None)
                p["last"] = pos
                # Off a ledge nothing stops him (53/31: the pit is lower; he
                # walked off and "jumped" from its floor): there, Square at
                # "edge" units past the stand tile's centre toward the target.
                sx, sz = p["src"][0] * TILE + TILE // 2, p["src"][1] * TILE + TILE // 2
                dx, dz = (tx > sx) - (tx < sx), (tz > sz) - (tz < sz)
                past = p.get("edge") is not None and (pos[0] - sx) * dx + (pos[2] - sz) * dz >= p["edge"]
                # (Not still at the start; but after an item, against a wall
                # already: 30/2's climb.)
                if past or (p["still"] >= GAP_STILL and (p["moved"] >= 3 or p.get("item"))):
                    p["jumped"] = frame
                    self.log(frame, "leap from %s to %s" % (p["src"], p["dst"]))
                    # Square on this very frame: a frame later he was past
                    # the 30/0 edge (22 a frame) and fell into the dip.
                    return pad | SQUARE
                return pad
            if frame - p["jumped"] < 3:
                return pad | SQUARE
            if frame - p["jumped"] > GAP_AIR and here == p["dst"]:
                self.log(frame, "leap landed on %s" % (p["dst"],))
                if p.get("recipe"):
                    room.recipe_step += 1
                self.plan, self.path, self.goal = None, [], None
                return 0
            if frame - p["jumped"] > GAP_AIR + 30 and p.get("tries", 0) < 3:
                # Landed elsewhere and still on his feet (not a pit: that
                # restarts the recipe): back to the stand tile, again (god24:
                # the 30/0 leap waited out PLAN_TIMEOUT, then the recipe was
                # given up).
                p["tries"] = p.get("tries", 0) + 1
                self.log(frame, "leap missed (on %s): again" % (here,))
                for k in ("jumped", "still", "moved", "last"):
                    p.pop(k, None)
                p["phase"], p["start"] = "to_lift", frame
                return 0
            return pad if frame - p["jumped"] < GAP_AIR else 0
        if ph == "break" and here != p["lift_from"]:
            p["phase"] = "to_lift"  # moved off the stand tile (a fight): walk back
            return 0
        if ph == "break":
            # Face the stack, weapon drawn, attack (Circle opens the target
            # sphere, Circle again strikes) until enough crates broke.
            if room.objects.get(p["src"], 0) <= p["left"]:
                if p.get("break_only"):
                    self.log(frame, "crate on %s broken" % (p["src"],))
                    room.pushes += 1
                    room.unreachable.clear()  # a moved crate changes what is in reach (15/8: door 0 stayed out of reach after the recipe was redone)
                    if p.get("recipe"):
                        room.recipe_step += 1
                    self.plan, self.path, self.goal = None, [], None
                    return CROSS  # sheathe
                p["phase"] = "face_lift"
                return CROSS  # sheathe: crates are lifted bare-handed
            ddx, ddz = p["src"][0] - p["lift_from"][0], p["src"][1] - p["lift_from"][1]
            q = [k for k, v in QUAD_STEP.items()
                 if v == ((ddx > 0) - (ddx < 0), (ddz > 0) - (ddz < 0))][0]
            # A crate flush with the floor (30/2: sunk in a hole) does not
            # stop a facing tap: Ashley walked onto it, again and again. The
            # sphere picks by range, not facing: no facing then.
            flush = abs(room.height(*p["src"]) - room.height(*p["lift_from"])) <= 64
            pad = None if flush else self.face(s, q, frame)
            if pad is not None:
                return pad
            if not s.get("drawn"):
                return CIRCLE if frame % 30 == 0 else 0
            # Circle opens the target sphere, Circle again strikes. The
            # sphere may pick an unbreakable block ("Cube Indestructable",
            # 9/11) first: each attempt presses Up a different number of
            # times (0, 1, 2) to switch target before striking.
            # Switch targets only after a strike that broke nothing: cycling
            # on a timer broke the wrong crate (15/0: a carry crate the
            # puzzle needs, next to the push crate to break).
            t = frame % BREAK_PERIOD
            # The sphere's list names its targets (bot_state.c: actor slots):
            # Up until the cursor is on the crate to break (the top one of
            # its stack), then strike (30/2: the timed Ups broke the
            # neighbour the recipe pushes next).
            sph = s.get("sphere")
            mine = [c for c in room.crates if (c[4], c[5]) == tuple(p["src"])]
            want = min(mine, key=lambda c: c[7])[0] if mine else None
            if (t > 0 and sph and len(sph) == 3 and sph[2] != 0xFF and sph[2] < len(sph[1])
                    and want is not None and any(e[0] & 0x1F == want for e in sph[1])):
                if sph[1][sph[2]][0] & 0x1F == want:
                    return CIRCLE if t % 6 == 0 else 0
                return UP if t % 12 == 0 and s.get("ui") == UI_TARGET else 0
            if t == 0:
                snap = dict(room.objects)
                if p.get("snap") == snap:
                    # (0-3 Ups: 53/21's sphere lists two indestructible
                    # cubes and two crates.)
                    p["k"] = (p.get("k", 0) + 1) % 4
                p["snap"] = snap
            k = p.get("k", 0)
            if t == 0 or t == 20 + 12 * k:
                return CIRCLE
            if 0 < t < 20 + 12 * k and t >= 20 and (t - 20) % 12 == 0:
                # Only in the sphere: in free control Up walked Ashley off
                # the stand tile (55/5 The Pear: the plan started over and
                # over, and the crate never broke).
                return UP if s.get("ui") == UI_TARGET else 0
            return 0
        if ph in ("to_lift", "to_drop"):
            want = p["lift_from"] if ph == "to_lift" else p["drop_from"]
            if here == want:
                cx, cz = want[0] * TILE + TILE // 2, want[1] * TILE + TILE // 2
                tol = 8 if p.get("tight") else 20
                if abs(s["pos"][0] - cx) < tol and abs(s["pos"][2] - cz) < tol:
                    if ph == "to_lift" and p.get("leap") and p.get("item") and "item_asked" not in p:
                        # ("runjump") the item first (bot.py uses it), then the leap
                        if p["item"] in self.items:
                            self.want_item, self.item_used = p["item"], None
                            p["item_asked"] = frame
                            self.log(frame, "asking for item %d before the jump" % p["item"])
                            return 0
                        p["item_asked"] = None
                    if ph == "to_lift" and p.get("leap") and p.get("item_asked"):
                        if self.item_used is None and frame - p["item_asked"] < 900:
                            p["start"] = frame  # (not against PLAN_TIMEOUT)
                            return 0
                        self.want_item = None
                        p["item_asked"] = None
                        p["phase"] = "leap"
                        return 0
                    if ph == "to_lift" and p.get("check") is not None:
                        p["phase"] = "check"
                    elif ph == "to_lift" and p.get("leap"):
                        p["phase"] = "leap"
                    elif ph == "to_lift" and p["breaks"] and room.objects.get(p["src"], 0) > p["left"]:
                        p["phase"] = "break"
                    else:
                        p["phase"] = "face_lift" if ph == "to_lift" else "face_drop"
                    return 0
                if p.get("tight") and frame % 4:
                    return 0  # taps: a held step overshoots the small window
                return self.move_toward(s, frame, cx, cz)
            path = self.find_path(room, here, [want], ph == "to_drop")
            if not path:
                return 0
            nxt = path[0]
            # A step that does not happen (15/0 from the 15/1 side: the 128
            # step (11,3) -> (10,3) has a wall the heights do not show) is
            # avoided, as in a walk; else the plan pushed into it until it
            # timed out, and then started again.
            # Frames spent on each step, counted only while walking it (53/21:
            # 1500 frames of equip menus counted against (15, 12) -> (14, 12),
            # which got blocked; the way round, a diagonal past a corner,
            # bobbed between two tiles and restarted its timer for good).
            step_key = ("plan", here, nxt)
            p["step"] = (step_key, frame)
            spent = p.setdefault("step_frames", {})
            spent[step_key] = spent.get(step_key, 0) + 1
            if spent[step_key] > JUMP_TIMEOUT:
                room.blocked_steps.add((here, nxt))
                del spent[step_key]
                return 0
            pad = self.move_toward(s, frame, nxt[0] * TILE + TILE // 2, nxt[1] * TILE + TILE // 2)
            # Too high to climb (13/9: the rolled cube to the raised floor):
            # jump at it, as in walk_step.
            if (nxt[0] != "cs" and ph == "to_lift" and room.walkable(*nxt)
                    and room.height(*here) - room.height(*nxt) > CLIMB):
                line = self.jump_line_up(s, frame, here, nxt)
                if line is not None:
                    return line
                if self.camera() is not None and frame % 30 == 10:
                    pad |= SQUARE
            return pad
        if ph in ("face_lift", "face_drop"):
            target = p["src"] if ph == "face_lift" else p["dst"]
            stand = p["lift_from"] if ph == "face_lift" else p["drop_from"]
            if here != stand:
                # Moved off the stand tile (a fight in between): walk back.
                p["phase"] = "to_lift" if ph == "face_lift" else "to_drop"
                return 0
            q = [k for k, v in QUAD_STEP.items() if v == (target[0] - stand[0], target[1] - stand[1])][0]
            pad = self.face(s, q, frame)
            if pad is not None:
                return pad
            if p.get("push"):
                # Pushed: its stack lower or the far tile's higher than
                # before the first Cross (50/8 pushes the top crate of three;
                # "!= one crate" called that pushed before any Cross).
                if "src_before" not in p:
                    p["src_before"] = room.objects.get(p["src"], 0)
                    p["dst_before"] = room.objects.get(p["dst"], 0)
                arrived = room.objects.get(p["dst"], 0) > p["dst_before"]
                if room.objects.get(p["src"], 0) < p["src_before"] and not arrived:
                    # Off its tile but not on dst yet (a sliding cube on its
                    # way: 30/4's next step saw its crate missing and skipped
                    # ahead): wait for it, 90 frames at most.
                    p.setdefault("moving", frame)
                if arrived or ("moving" in p and frame - p["moving"] > 90):
                    self.log(frame, "crate pushed from %s to %s" % (p["src"], p["dst"]))
                    room.pushes += 1
                    room.unreachable.clear()  # a moved crate changes what is in reach (15/8: door 0 stayed out of reach after the recipe was redone)
                    if p.get("recipe"):
                        room.recipe_step += 1
                    self.plan, self.path, self.goal = None, [], None
                    return 0
                if frame % 30 == 0:
                    p["presses"] = p.get("presses", 0) + 1
                    if p["presses"] > 3 and not p.get("tight"):
                        # As for a lift (below): Cross did nothing 8 off the
                        # tile's centre (30/2: z 840, the line 832); from
                        # the centre it pushed.
                        p["tight"], p["presses"] = True, 0
                        p["phase"] = "to_lift"
                        return 0
                    return CROSS
                return 0
            want_carry = ph == "face_lift"
            if bool(s.get("carrying")) == want_carry:
                if want_carry:
                    p["phase"] = "to_drop"
                else:
                    self.log(frame, "crate put down on %s" % (p["dst"],))
                    # The model said this would work: if it did not, the next
                    # plan must not just carry the crate back (9/11 ping-pong).
                    room.failed_plans.add((p["dst"], p["src"]))
                    room.crate_moves += 1
                    room.unreachable.clear()  # a moved crate changes what is in reach (15/8: door 0 stayed out of reach after the recipe was redone)
                    if p.get("recipe"):
                        room.recipe_step += 1
                    self.plan, self.path, self.goal = None, [], None
                return 0
            if frame % 30 == 0:
                p["presses"] = p.get("presses", 0) + 1
                if p["presses"] > 3 and not p.get("tight"):
                    # Cross does nothing: Ashley is off the crate's line (15/0:
                    # 18 units off at (842, 82) after dropping from the crates;
                    # the lift worked 15 off). Centre on the tile closer first.
                    p["tight"], p["presses"] = True, 0
                    p["phase"] = "to_lift" if want_carry else "to_drop"
                    return 0
                return CROSS
            return 0
        return 0

    def next_to_boss(self, key):
        """A BOSS_ROOMS room not beaten yet behind a door of room key, or None."""
        room = self.rooms.get(tuple(key))
        if room is None:
            return None
        for i, d in enumerate(room.doors):
            dest = self.dest(tuple(key), i, d)
            if dest in BOSS_ROOMS and dest not in self.bosses_done:
                return dest
        return None

    def outward(self, room, door):
        """World direction from the room into the door tile and beyond."""
        x, z = door[0], door[1]
        for dx, dz in ((0, -1), (0, 1), (-1, 0), (1, 0)):
            if not room.walkable(x + dx, z + dz) and room.walkable(x - dx, z - dz):
                return (dx, dz)
        if x == 0:
            return (-1, 0)
        if z == 0:
            return (0, -1)
        if x == room.w - 1:
            return (1, 0)
        return (0, 1)

    def push_out(self, s, frame, key, room, here):
        i, start, (dx, dz) = self.push
        if frame - start > DOOR_PUSH_FRAMES:
            room.failed_doors.add(i)
            self.log(frame, "door %d of zone %d room %d does not open" % (i, key[0], key[1]))
            self.push, self.goal, self.path, self.last_door = None, None, [], None
            return 0
        d = room.doors[i]
        if all(room.walkable(d[0] + ex, d[1] + ez) for ex, ez in ((0, -1), (0, 1), (-1, 0), (1, 0))):
            # Floor all round: a lift in the floor (31/1's podium to the City
            # Center). Wait on its centre: walking on, Ashley stepped off the
            # rising podium onto (4, 15) and it sank back (god30).
            cx, cz = d[0] * TILE + TILE // 2, d[1] * TILE + TILE // 2
            if abs(s["pos"][0] - cx) <= 24 and abs(s["pos"][2] - cz) <= 24:
                return 0
            return self.move_toward(s, frame, cx, cz)
        if self.camera() is None:
            return PROBE_ORDER[(frame // PROBE_FRAMES) % len(PROBE_ORDER)]
        return self.pad_toward(dx, dz)
