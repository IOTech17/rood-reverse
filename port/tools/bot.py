#!/usr/bin/env python3
"""Combat test bot for the PC port: plays the game through the lockstep bot
link (--bot-state / --bot-input) and fights the enemies it meets.

Every shown frame the game sends one line of JSON state
(port/game/bot_state.c: HP, positions, weapon drawn, enemies) and waits for
the buttons to hold. The bot is a small state machine:

  - no fight (title, cutscene, dialogue): press circle at intervals, which
    starts a New Game and advances text and scenes;
  - enemies alive, target out of reach: walk toward the nearest one. The
    D-pad moves relative to the camera, which the bot cannot see, so it
    finds the right direction by feedback: hold a direction, keep it while
    the distance shrinks, otherwise try the next one;
  - target in reach: circle opens the attack (the game shows the targeting
    sphere), circle again confirms; the enemy's HP tells whether it landed.

It records kills, damage dealt and taken, deaths, and the game's exit
(crashes come with the game's backtrace), in build-pc/qa/bot/report.md and
report.json. The game runs --deterministic, so a run with the same options
always plays out the same way.

    tools/python/bin/python port/tools/bot.py --frames 20000
"""
import argparse
import itertools
import json
import math
import os
import shutil
import signal
import subprocess
import sys
import tempfile
import threading
import time

import forge
import guard
import navigator
import roomnames

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))

# PC_BTN_* bits (port/include/psxsys/pc_pad.h).
BTN = {"l2": 1 << 0, "r2": 1 << 1, "l1": 1 << 2, "r1": 1 << 3, "triangle": 1 << 4, "circle": 1 << 5, "cross": 1 << 6, "square": 1 << 7,
       "start": 1 << 11, "up": 1 << 12,
       "right": 1 << 13, "down": 1 << 14, "left": 1 << 15}
# The 8 D-pad directions, in rotation order (used by the direction search).
DIRECTIONS = [("up",), ("up", "right"), ("right",), ("down", "right"),
              ("down",), ("down", "left"), ("left",), ("up", "left")]

NEW_GAME_FRAME = 1760   # title screen accepts Start from here
START_RETRY = 600       # frames between Start presses while still on the title
REACH = 330             # world units: starting guess for the attack reach
MIN_REACH = 96          # never close in further than this
MISSES_TO_SHRINK = 2    # attacks in a row that hurt nobody before closing in
BODY_HEIGHT = 160       # enemy up to this far above Ashley's feet: level with him
ENEMY_BELOW = 128       # enemy this far below Ashley: approach by path, not straight
ATTACK_PERIOD = 45      # frames between attack attempts
KEEP_BAND = 60          # --keep-distance: tolerance around the distance
TRY_FRAMES = 12         # frames to hold a direction before judging it
MIN_FIGHT_FRAMES = 30   # shorter "fights" are scene-transition noise
EXPLORE_TURN = 240      # frames before picking a new exploration direction
STUCK_FRAMES = 24       # frames without moving that count as blocked
TILE = 128              # world units per floor tile (used to track visits)
LOOT_WAIT = 30          # frames before taking a chest's items (the list must be up)
LOOT_TRIES = 8          # Square presses (30 frames apart) before closing anyway
STORY_HP = 999          # max HP of story actors (not to be fought unless they hurt)
# Break arts (main.c artsActionIds; exp/artsall.py): ids per weapon
# category (row = category % 10), HP cost per level (vs_main_actions).
ART_IDS = [[220, 221, 222, 223]] + [[184 + 4 * r + k for k in range(4)] for r in range(9)]
ART_COST = (25, 40, 55, 75)
ART_HP_KEEP = 0.6
SORCERER_SPELLS = (0x3C, 0x36, 0x3D, 0x37, 0x3E, 0x38, 0x3F, 0x39, 0x4B, 0x4C, 0x52, 0x53,
                   0x55, 0x4F, 0x50, 0x5C, 0x5D, 0x3A)  # battleUi.c, list order
DEGENERATE, DEGENERATE_MP = 0x36, 7
# A chest sealed by magic (bot_state chests lock 2 or 3: 50/1 Miner's
# Resting Hall, 37/0 The House Khazabas): Unlock (Sorcerer list) aimed at
# the chest's sphere entry (actor 0x20 | its index; 146C.c func_8006CE70
# clears the lock with a (RISK + 150) * 100 / 256 % chance), then Cross.
UNLOCK, UNLOCK_MP, UNLOCK_TRIES = 0x5C, 3, 10
GRIMOIRE_CLEF = 446     # teaches Unlock; read at such a chest (its sphere needs one)
UNLOCK_NEAR = 1
UNLOCK_LATER = 12000    # frames a sealed chest is tried again while Unlock cannot be cast
UNLOCK_LATER_STEP = 600  # frames waited by it between those tries         # tiles from the chest to cast from (its stand: facing it)
UNLOCK_WAIT = 400       # frames for one cast (list, sphere, effect)
UNLOCK_DRAWN = 30       # frames for the weapon to come out before L2+Square
# battleUi.c vs_battle_warlockSpellIds order (L2+Circle list); single-target
# attack spells the bot casts, with their MP (vs_main_actions.h .cost).
WARLOCK_SPELLS = (0x61, 0x62, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69, 0x6A, 0x6E,
                  0x72, 0x76, 0x7A, 0x7E, 0x82, 0x5E, 0x5F)
ATTACK_SPELLS = {0x66: 28}  # Spirit Surge
# Elementals take next to nothing from blades (53/25 Excavated Hollow: a
# Water Elemental, no damage for 9000 frames, and the room's door stays
# locked while it lives: "The door is locked!"): the spell of the opposite
# element (vs_main_actions .affinity: 1 physical 2 air 3 fire 4 earth
# 5 water 6 light 7 dark), with its MP.
ELEMENT_SPELL_RANGE = 180  # Flame Sphere's reach (range 15) missed a floating elemental 276-317 away
ELEMENT_SPELLS = {"Water Elemental": (0x72, 36),   # Flame Sphere
                  "Fire Elemental": (0x7A, 36),    # Avalanche
                  "Earth Elemental": (0x6E, 36),   # Thunderburst
                  "Air Elemental": (0x76, 36),     # Gaea Strike
                  "Dark Elemental": (0x7E, 38)}    # Radial Surge
SPELL_RANGE = 700        # cast at a target this near (spells have a long reach)
STR_DOWN, SILENT = 0x20, 0x1000  # actor.h statuses       # no art that leaves Ashley below this share of his HP
ART_WAIT = 300          # frames for an art to play out after it is picked
POISON_FIGHT_ABOVE = 0.5  # poisoned in a fight above this HP share: attack, cure later
POST_EVENT = 240        # frames after a scripted event spent walking on (no menus)
SWAP_AFTER_FIGHT = 3000  # frames after a fight before the out-of-fight weapon comes back
LOW_HIT = 10            # a target whose best body part has a lower hit chance: spells
SPHERE_WAIT = 40        # attack steps for the sphere to list a target
SPHERE_OPEN = 16        # attack steps before the sphere takes the D-pad
PART_HP_CAP = 30        # aim: a body part's HP above this does not count more
STALL_ATTACK = 90       # frames not getting closer before attacking from where Ashley is
NEVER_IGNORE = 300      # an enemy this near is never ignored
HURT_NEAR = 400         # nor one this near while Ashley lost HP in the last
HURT_RECENT = 900       # this many frames
CHASE_GIVE_UP = 300     # frames without getting closer to an enemy before ignoring it
CHASE_PATH_AFTER = 150  # frames without getting closer before following a path to it
IGNORE_FRAMES = 1800    # how long such an enemy is ignored
HEAL_BELOW = 0.5        # heal when HP drops under this share of max HP
HEAL_COOLDOWN = 600     # frames before trying again after a failed heal

# Healing through the Items shortcut: holding L2 (only accepted with free
# control and no action delay) enters the shortcut state, where D-pad Up
# opens the item list (146C.c vs_battle_exec, 5BF94.c
# validateShortcutSelection: shortcut 5). Circle picks the highlighted item
# and circle confirms Ashley as the target. The bot follows the game's UI
# state ("ui": 1 = free control, 6 = shortcut, 5 = menu open) and watches
# HP to know whether the heal worked. (The COMMAND menu's ITEMS entry only
# leads to equipment, so it cannot be used for this.)
UI_FREE, UI_MENU, UI_SHORTCUT = 1, 5, 6
UI_MESSAGE = 3            # a message box ("The door will not open from this side!")
ROLE_LEVER = 8  # a lever is an actor with HP too (9/11): not an enemy
HIDDEN_ROLE = 0x8000  # role bit: the game does not target it yet (146C.c);
                      # 14/0's Lizardmen until Ashley explores the room
UI_BATTLE = (2, 10, 12)  # target sphere open, drawing the weapon, a hit landing
UI_TARGET = 2             # the target sphere (also an enemy spell banner)
# Cross on a chest-like object gives ui 9: menu 12 is a chest's item list
# (Circle get, Square all, Cross end); menus 7 then 14 are the storage
# container ("Check the container?", then Remove/Store), nothing to loot.
UI_CHEST, MENU_LOOT, MENU_CONTAINER, MENU_NONE = 9, 12, (7, 14), 63
# Storing in the container (MENUD 234.c func_80107490): STORE, then per
# category tab (Left/Right; bot state transfer_cat: 0 weapons, 3 shields,
# 4 armour) the list in bag order: Circle picks a row, Circle on it again
# opens STORE/DISCARD/SORT, Circle stores it (the row leaves the list).
# Cross ends ("Are these the items you want to store?" YES), OK ends the
# transfer and saves to the card (MENU7 260.c: a cancelled save puts the
# bag back, so nothing is lost on a failure). Kept: what is worn, plus per
# armour category the best by gear_score (STORE_ARMOR_KEEP, worn included;
# one spare to combine), the best shields, the best weapon per damage type.
STORE_ARMOR_KEEP = {2: 2, 3: 2, 4: 2, 5: 3, 7: 2}  # head, body, legs, arms, accessory
STORE_SHIELDS_KEEP = 2
STORE_WEAPONS_KEEP = 5
STORE_GRIPS_KEEP = 1     # loose grips kept per grip category (the rest stored)
STORE_CATS = {"weapons": 0, "grips": 2, "shields": 3, "armor": 4}
STORE_STEP = 30        # frames between presses
STORE_TIMEOUT = 6000   # give the whole job up after this long (Cross out: nothing moves)
STORE_ROW_FRAMES = 700  # more time for each row to store (scrolled to from row 0)
CHEST_MSG_WAIT = 100   # frames a chest may show no list (a lid opens in 64; 50/1 magic lock: 155)
HEAL_OPEN_FRAMES = 60   # give up if the menu has not opened by then
HEAL_PRESS_GAP = 30     # frames between circle presses inside the menu
HEAL_PRESSES = 4        # circle presses before judging the attempt
HEAL_DOWN_GAP = 30      # frames between Down taps (the cursor ignores input while it moves)
HEAL_MENU_SETTLE = 20   # frames after the item list opens before the first tap
# HP items (Cure Root, Bulb, Tonic, Potion; Acolyte's and Saint's Nostrum,
# HP and MP, last: 40/23 gives 3 Acolyte's, 40/20 Ashley died with them in
# the bag). 327-330 are the Mana items, 331-334 Vera (Root: "Lowers RISK by
# 25 points"), seen in the item menu.
CURE_ITEMS = (323, 324, 325, 326, 335, 336)
CURE_ITEMS_BEST = (336, 326, 325, 335, 324, 323)  # Saint's, Cure Potion, Tonic, Acolyte's, Bulb, Root
# Actors with the enemies' role that fight on Ashley's side (40/24: Sydney
# against Grissom and the Dark Crusader; the bot spent Degenerate and its
# break arts on him).
ALLIES = ("Sydney",)
ROOM_SETTLE = 60        # frames after a room change before its fight state counts
FLEE_BELOW = 0.6        # with no HP item and no MP for Heal, leave a fight below this share of HP
REST_MP, REST_HP = 40, 0.9  # with no HP item, rest up to this MP and share of HP
BREAK_REST_RISK = 50    # no --rest-risk rest below this while breaking a crate for a plan
HEAL_BOSS_BELOW = 0.9   # with a boss (SHIELD_FOE_HP) alive, heal below this share
HEAL_HIT_MARGIN = 10    # heal below the biggest hit seen in the room + this
HEAL_CRITICAL = 0.3     # in a fight below this share of max HP: a strong item before the Heal spell
# High RISK raises the damage Ashley takes (a fire breath at RISK 98 took
# 214 HP in one go): out of fights, lower it with a Vera item.
RISK_ITEMS = (331, 332, 333, 334)
RISK_ABOVE = 60
DEATH_FRAMES = 60       # HP at 0 this long is a death (a fall reads 0 a moment)
HEAL_CALM_BELOW = 0.8   # out of fights, heal below this share of max HP...
HEAL_CALM_SPELL_BELOW = 0.95  # with the Heal spell (MP comes back): the Earth Dragon's
                        # first breath (~250 of 279) killed Ashley who came in at ~80%
HEAL_CALM_CURES = 4     # ...while carrying at least this many cure items
# Poison (Poison Slime's sneeze, actor.h vsBattleStatusPoison in the stats'
# statuses): HP drains every second until it wears off; cure it with a
# Faerie Chortle.
POISON = 1 << 14
# Strongest first: Faerie Chortle; Grimoire Antidote (reading it cures and
# teaches Antidote); Panacea (cures every status, keep it for last). 50/17:
# out of Faerie Chortles with both in the bag, the poison killed Ashley.
POISON_ITEMS = (340, 427, 343)
# The Shaman list (battleUi.c vs_battle_shamanSpellIds) in its fixed order;
# a learned spell's row = learned spells before it. Antidote costs 3 MP
# (vs_main_actions[88].cost).
SHAMAN_SPELLS = (96, 87, 88, 90, 91, 77)
# Paralysis (Goblin Leader's Stun Cloud, 50/19): no attacks until it wears
# off (2000+ frames, cast again meanwhile). Yggdrasil's Tears cures it
# (ITEMHELP), Panacea too.
PARALYSIS = 1 << 13
PARALYSIS_ITEMS = (339, 343)
# Curse (Harpies' Howl, Curse traps): every attribute lowered until cured
# (guide); with Agility down Ashley crept and 53/21's leap fell short
# (god31). Angelic Paean (342) cures it, Blessing too (late).
CURSE = 1 << 16
CURSE_ITEMS = (342,)
STATUS_NAMES = {POISON: "poison", PARALYSIS: "paralysis", CURSE: "curse"}
ANTIDOTE_SPELL, ANTIDOTE_MP = 88, 3
# Mana Root, Bulb, Tonic, Potion (327-330): with no HP item left and too
# little MP for Heal, MP first (The Dark Tunnel in PCSX-Redux: 4 Mana
# Roots in the bag, Ashley died at MP 6).
MANA_ITEMS = (327, 328, 329, 330)
# Used out of fights as soon as held: stat elixirs (346 STR, 347 INT, 348
# AGL, 349 HP, 350 MP: ITEMHELP lines 206-210) and grimoires (386-456: the
# spell is learned; one already known is not used up, then given up).
STAT_ITEMS = (346, 347, 348, 349, 350)
BOOST_TRIES = 3
GRIMOIRE_FIGHT_MP = 0.6
GRIMOIRES = tuple(range(386, 396)) + tuple(range(399, 423, 4)) + tuple(range(423, 457))
HEAL_GRIMOIRE = 425     # Grimoire Guerir: reading it teaches Heal
HEAL_SPELL = 96         # Heal (Shaman list, first spell)
HEAL_SPELL_MP = 6       # its MP cost (exp/spells.py)
DEGENERATE_STR = 120    # also on any enemy this strong (STR is its defense: the 50/22 Ogre took 1-9 a hit)
DEGENERATE_TRIES = 2    # casts per enemy and fight (32/3: 5 casts, StrDown never seen)
HEAL_RESERVE = 3        # Heals' worth of MP that Degenerate leaves
HEAL_SPELL_WAIT = 450   # frames for a cast to show on HP
HEAL_SPELL_OFF = 6000   # after a failed cast, use items for this long
STUCK_FRAMES = 2400     # watch_stuck: a fight with no free control and no HP change
HEAL_BACK_OUT = 12      # cross presses (every 10 frames) at most to leave menus


# Saving (--save CARD): only possible on a save point (state "save_point" is
# its id). Triangle opens the main menu (146C.c, free control and no action
# delay); Data is one of its entries (MAINMENU.PRG submenu 7, state "menu"
# = 7 once it is open). The entry is found by trial: K presses of Down then
# Circle, backing out with Cross when the wrong submenu opened. Inside Data,
# Circle walks Save -> slot 1 -> file 1 -> confirm; the save is done when the
# card image changed and holds the save file. With --save-room Z/R the bot
# saves only on that room's save point, which it finds by walking the room's
# tiles until the state reports one (--load + --save: the loaded card is
# copied to the --save card first, so the input card is never written).
# Equipping (after a chest): Triangle opens COMMAND (Items first), Circle
# opens Items with the cursor on Options > Equip, Circle opens the slot list
# (Weapon, Shield, R.Arm, L.Arm, Head, Body, Legs, Accessory; cursor on
# Weapon). Down x slot, Circle opens that slot's list [current or NONE,
# others...], Down, Circle equips the first other item. Cross backs out to
# the field. Closed loop: the "equip" state ([shield, accessory, [armour of
# the 6 limbs]]) must change, else one retry, then the slot is given up.
EQUIP_SLOTS = (
    # name, Downs from Weapon, still wanted (on the equip state), done
    ("shield", 1, lambda e: e[0] == 0, lambda e: e[0] != 0),  # nothing on the shield slot
    # R.Arm is limbs[1] in the state (the glove from 9/16 lands there).
    ("right arm", 2, lambda e: e[2][0] == 191 and e[2][1] == 191,  # starting Bandages
     lambda e: e[2][1] not in (0, 191)),
)
DEFAULT_EQUIP_SLOTS = EQUIP_SLOTS  # experiments replace EQUIP_SLOTS (a weapon row)
# Armour rows of Items > EQUIP: (row, body part = armor.limb when worn,
# armor.category, name); MENU3 16C.c equipArmorMenu bodyPartCategories.
GEAR_ROWS = ((2, 1, 5, "right arm"), (3, 2, 5, "left arm"), (4, 3, 2, "head"),
             (5, 4, 3, "body"), (6, 5, 4, "legs"))
# Chain abilities (vs_battle_chainAbilityOffsets) and their buttons.
CHAIN_IDS = (0x16, 0x17, 0x18, 0x19, 0x1A, 0x1B, 0x1C, 0x1D, 0x1E, 0x1F, 0x20, 0x22, 0x23, 0x25)
CHAIN_BUTTONS = ("circle", "triangle", "square")
# Raging Ache first: its damage is Ashley's lost HP / 10 + the chain length
# (146C.c hpLostFactor), whatever the target's defense; Heavy Shot is 70% of
# the hit before it (previousHitFactor0): 1-3 on the 50/19 Goblin Leaders,
# whose defense (120-148) is above Ashley's attack (93-111).
# Temper (28) gives back 2x the previous hit in weapon DP (effect 65,
# previousHitFactor2): about the wear of one hit (~18 DP), so it keeps a
# blade from wearing out between workshops.
CHAIN_PREFER = (26, 28, 22)  # Raging Ache, Temper, Heavy Shot
# Durability (worn_weapon_swap, repair): score = (STR + blade STR) *
# (100 + (base - DP loss %) / 4); swap when another weapon beats the one
# worn by this factor. Staff and crossbow kept for their own uses.
ASHLEY_STR, WEAPON_BASE = 105, 15
WORN_SWAP_GAIN = 1.03
WORN_SWAP_SKIP = (6, 9)  # Staff, Crossbow
TWO_HANDED = (3, 5, 7, 8, 9)  # 2D10.c vs_mainMenu_weaponHands
REPAIR_BELOW = 0.9
FORGE_MAX = 8            # combines per workshop visit
FORGE_STEP = 24          # frames between Downs in a combine list
BAG_KEYS = {10: "weapons", 20: "blades", 21: "shields", 22: "armor"}
MENU_NAME_ENTRY = 8      # state "menu" of the weapon name entry
GRIP_FITS = {1: 0xE, 2: 0xF0, 3: 0x100, 4: 0x200}  # MENUC 168.c isValidGrip: grip category -> blade categories
WORN_CHECK = 600         # frames between durability checks
# Mid-fight weapon choice (target_weapon_swap): the blade whose damage
# type the target's limbs resist least (50/19: Goblin Leader limbs Blunt
# -7, Edged +35, Piercing +20; the great axe (Edged) did 1-5 a hit).
FINISH_HP, FINISH_SHARE = 40, 0.2
TARGET_STICK = 0.7      # a new nearest target must be this much nearer than the one fought
CASTER_STICK = 15      # HP %: stay on the caster fought unless another is this much lower
FIGHT_NO_DAMAGE = 9000  # frames of a fight with no enemy HP lost before leaving its enemies
CROSSBOW = 9
IMP_WAIT = {(51, 4): ((5, 5), 30000)}  # room: (crate tile the enemies break, frames to wait)
FIGHT_RESET_MIN = 600   # a fight with no kill resets the room's blocked steps only if this long
FIGHT_GIVE_UP = 20000   # frames of a fight without a kill before leaving its enemies
SHIELD_PROBE = 3000      # frames of a boss fight with the shield kept on
SHIELD_FOE_HP = 300     # an enemy with this max HP: keep the shield on
HIT_LANDS = 60          # frames after an attack in which its damage shows
CASTER_PROBE, CASTER_MIN_HIT = 4, 15  # hits to judge a caster by, least mean damage  # an enemy this low is finished before the casters
TARGET_SWAP_GAIN = 8     # estimated damage a hit to gain before swapping
TARGET_SWAP_GAP = 900    # frames between mid-fight swaps
BREAK_REACH = (8, 9)     # Polearm, Crossbow (best last): weapons for crates out of reach
NO_WEAPON_ROW = 1       # equip list row of the first weapon when none is worn (row 0: the empty hand)
TARGET_SWAP_SKIP = (9,)  # crossbow: its reach is not the bot's
CHAIN_EARLIEST = 2      # press when the timer reads window + this ...
CHAIN_LATEST = 4        # ... up to window + this (margin 2-10, shrinks with the chain)
# Each chain link raises RISK, and RISK scales Ashley's agility in the hit
# roll (146C.c: agility * (100 - risk) / 100 against the target's): at RISK
# 60+ agile enemies dodge every strike (50/19 goblins, and the same in
# PCSX-Redux in 50/17: a goblin left at 1 HP for 3000 frames).
CHAIN_RISK_MAX = 20     # no attack chains from this RISK (one link adds ~14;
                        # 50/19 goblins dodge everything from RISK ~25; with
                        # no chains at all RISK still drifts there, slower kills)
DEFENSE_RISK_MAX = 30   # no defense abilities from this RISK (they raise it too)
# Fallback: a fight with no kill for this long chains at any RISK (14/0
# Beast's Domain from New Game: two Lizardmen hit ~100, Heal gives ~65,
# capped chains did ~12 a hit and the fight went on for 200000 frames;
# uncapped, an older run killed one in 900 frames).
CHAIN_UNCAP_AFTER = 5000
RISK_FIGHT_MAX = 80     # RISK at which Vera items are used during a fight
UNTOUCH_RISK_DROP = 40  # RISK fall that makes an "untouchable" enemy worth trying again
CHAIN_QUIET = 20        # no other presses until the timer reads window + this
DEFENSE_IDS = tuple(range(0x28, 0x36))
DEFENSE_PREFER = (46, 43, 40)  # Impact Guard, Reflect Damage, Ward: first mapped one is used
# Against a spell (chain state's action type): Ward first (blocks magic and
# its status effects: the Goblin Leader's Stun Cloud), then Reflect Damage.
DEFENSE_PREFER_SPELL = (40, 43, 46)
ACTION_SPELL = 1  # actions.h actionTypeSpell
MAP_TRIES = 2
LIST_SETTLE = 8         # frames the ability list must stay unchanged before a press
MAP_STEP_TIMEOUT = 300  # frames for one mapping step before backing out
MENU_SETTLE = 25        # frames between a menu move and the next press
MENU_TAP = 20           # frames between taps while moving a menu cursor
TELEPORT_TIMEOUT = 1500  # frames for the teleport menus and scene
EQUIP_STEP = 60         # frames between presses in the equip menus (lists slide in ~60)
EQUIP_TRIES = 2
EQUIP_TIMEOUT = 3000    # the whole job (both tries): given up past this
# Time challenges: entering the first room starts a clock to the second
# (50/11 The Passion of Lovers: 15 s to The Dark Tunnel through The Hall
# of Hope; late, the Hall of Hope's door says "The door is locked!").
# Only when coming in from the start side (from 50/12 it is the way back).
# 13/1 The Last Blessing (guide): "get through both corridors to the
# Persecution Hall before the timer expires and the door at the end shuts
# tight" (ngp3: fought on, 13/2's door at (2, 15) never opened again).
TIME_CHALLENGES = {(50, 11): ((50, 9), (50, 13)),  # room: (entered from, None = any; target)
                   (13, 1): ((13, 0), (13, 3))}
RUSH_FRAMES = 3000      # give a rush up after this long
ROOM_FREE_SLOTS = 2     # keep this many weapon slots free (Tircolas Flow drops 2 new kinds in a row)
ROOM_STEP = 60          # frames between presses while disassembling
ROOM_TIMEOUT = 2400     # give up disassembling after this many frames
# The MISC bag holds 64 kinds; full, a chest's key stays in it (ngp14, 48/21:
# the Gold Key, 461, left behind with 29 kinds of grimoire in the bag, every
# spell known in New Game+). From this many kinds on, a grimoire that could
# not be read (boost_given_up: its spell known) is discarded.
MISC_FREE_AT = 60
# Misc item -> action (MAINMENU 2D10.c vs_mainMenu_miscItemToActionMap, from
# item 323): a grimoire's spell. Actions 106-133 come in tiers (C48.c: each
# tier learned moves the grimoire on to the next, three at most).
MISC_ACTION = bytes((
    0xE0, 0xE1, 0xE2, 0xE3, 0xE4, 0xE5, 0xE6, 0xE7, 0xF3, 0xF4, 0xF5, 0xF6, 0xE8, 0xE9, 0xEA,
    0xEB, 0xEC, 0xED, 0xEF, 0xEE, 0xF0, 0xF2, 0xF7, 0xF8, 0xF9, 0xFA, 0xFB, 0xFC, 0xF8, 0xF9,
    0xFA, 0xFB, 0xFC, 0xF1, 0x00, 0xFE, 0xFD, 0xFB, 0xF4, 0xFE, 0xFB, 0xF6, 0xF3, 0xF3, 0xFC,
    0xFD, 0xFF, 0xFB, 0xF5, 0xFE, 0xFD, 0xFF, 0xFD, 0xFD, 0xFF, 0xFD, 0xFE, 0xFE, 0xFF, 0xFE,
    0xFC, 0xFF, 0xFD, 0x61, 0x62, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69, 0x6A, 0x00, 0x00,
    0x00, 0x6E, 0x00, 0x00, 0x00, 0x72, 0x00, 0x00, 0x00, 0x76, 0x00, 0x00, 0x00, 0x7A, 0x00,
    0x00, 0x00, 0x7E, 0x00, 0x00, 0x00, 0x82, 0x00, 0x00, 0x00, 0x5E, 0x5F, 0x60, 0x57, 0x58,
    0x5A, 0x5B, 0x4D, 0x3C, 0x36, 0x3D, 0x37, 0x3E, 0x38, 0x3F, 0x39, 0x4B, 0x4C, 0x52, 0x53,
    0x55, 0x4F, 0x50, 0x5C, 0x5D, 0x3A, 0x42, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49))


def grimoire_known(item, learned):
    """A grimoire whose spell (its last tier) is learned already: reading it
    teaches nothing."""
    if item not in GRIMOIRES or not 0 <= item - 323 < len(MISC_ACTION):
        return False
    a = MISC_ACTION[item - 323]
    if a == 0:
        return False
    if 106 <= a < 134:
        for _ in range(3):
            if a in learned:
                a += 1
    return a in learned
MISC_TIMEOUT = 2400
MISC_TRIES = 3


def x_name(weapon):
    """A state "weapons" entry for the log: blade id (ITEMNAME.BIN order)."""
    return "blade %d, category %d" % (weapon[0], weapon[1])

SAVE_NAME = b"BASLUS-01040VAG1"
MENU_DATA = 7
CLEAR_SETTLE = 600      # frames the card stays unchanged before the clear save counts as done
SAVE_STEP = 40          # frames between presses in the save menus
SAVE_MAX_DOWNS = 10     # Data entry search: give up after this many tries
SAVE_TIMEOUT = 3000     # frames for the whole save
SAVE_WALK_FRAMES = 1800 # walking straight at a save point off the map's paths: give up after this


def card_has_save(path):
    try:
        with open(path, "rb") as f:
            return SAVE_NAME in f.read(8192)  # block 0: the directory
    except OSError:
        return False


def weapon_points(b, enemy_class):
    """What a blade's use adds to weaponDamage (146C.c, ~line 11445): its
    class points against the target's class (state evasion[6]; None:
    unknown), its Physical affinity, and PP * factor / max PP (D_800E82F4:
    100, 50 for crossbows). weaponDamage / 4 + 100 is the attack's %."""
    if len(b) < 15:
        return 0
    pp = b[12] * (50 if b[2] == 9 else 100) // b[9] if b[9] > 0 else 0
    klass = b[13][enemy_class] if enemy_class is not None and 0 <= enemy_class < 6 else 0
    return klass + b[14][0] + pp


def gear_score(strength, intelligence, dp, max_dp):
    """Armour and shields: the defense a hit meets is STR * (100 + types -
    DP loss % / 4) (146C.c armorStatFactor, shieldStatFactor); INT only
    counts against spells. So STR with its wear first, INT to break ties
    (STR + INT put a Wizard Robe, 3/25, over a Cuirass, 7/13, and
    Bandages, 1/13, over Knuckles, 7/6: the Ogre then hit for ~100)."""
    loss = (max_dp - dp) * 100 // max_dp if max_dp > 0 else 0
    return (strength * (400 - loss), intelligence)


def buttons(*names):
    mask = 0
    for n in names:
        mask |= BTN[n]
    return mask


class Bot:
    def __init__(self):
        self.dir_index = 0
        self.dir_since = 0
        self.dir_start_dist = None
        self.next_attack = 0
        self.attack_step = 0
        self.last_hp = {}
        self.last_ashley_hp = None
        self.stats = {"kills": 0, "damage_dealt": 0, "damage_taken": 0, "attacks": 0,
                      "deaths": 0, "fights": 0, "frames_in_fight": 0,
                      "heals": 0, "heals_failed": 0, "hp_healed": 0, "risk_lowered": 0, "stuck": 0,
                      "missed_attacks": 0, "rooms": 0, "tiles_explored": 0,
                      "chain_inputs": 0, "chain_links": 0, "defense_inputs": 0, "defenses": 0}
        self.defended = False      # the current window's defense already counted
        self.chain_hits = 0        # links of the current chain (state "chain"[0])
        self.events = []
        self.in_fight = False
        self.stuck_sig, self.stuck_since = None, 0  # watch_stuck
        self.heal_start = None     # frame a heal attempt started
        self.heal_items = CURE_ITEMS
        self.heal_risk = None      # RISK when a Vera item use started (None: HP heal)
        self.heal_poison = 0       # status bit the item in use cures (POISON, PARALYSIS)
        self.heal_mana = False     # the item in use restores MP (for Heal)
        self.heal_boost = None     # (item, count held) of a stat elixir or grimoire in use
        self.boost_given_up = set()
        self.boost_need_enemy = set()  # grimoires that failed out of fights
        self.boost_fails = {}
        self.heal_on_cure = False  # the item list's cursor reached a cure item
        self.heal_hp = 0           # HP when it started
        self.heal_retry = 0        # no new attempt before this frame
        self.backing_out = 0       # frames of menu back-out left
        self.reach = REACH         # adapts: shrinks while attacks hurt nobody
        self.misses = 0
        self.miss_run = 0          # attacks in a row that hurt nobody
        self.attack_aimed = self.attack_targeted = False
        self.aim_press = 0
        self.aim_down = 0
        self.art_job = None        # [start, list row, frame picked, target slot, L2 + this opens the list]
        self.repair_job = None
        self.repaired_in = set()   # workshop rooms repaired in (one try per run)
        self.casters = set()       # enemy slots seen casting spells (until the fight ends)
        self.confirm_frame = 0     # frame of the last attack's confirming Circle
        self.attack_hp = None      # enemy HP total when an attack started
        self.visited = set()       # (room, tile x, tile z) seen while exploring
        self.rooms = set()
        self.save_points = set()   # save point ids Ashley has stood on
        self.save_card = None      # --save: card image to save to
        self.read_card = None      # --emu: the emulator's card, read only
        self.save_start = None     # frame the save attempt started
        self.save_downs = 0        # Data entry search: Down presses this try
        self.save_step = 0         # press counter inside the current phase
        self.save_done = False
        self.save_menu_seen = None
        self.save_room = None      # --save-room: (zone, room) to save in
        self.save_after = 0        # --save-after: no saving before this frame
        self.save_every = None     # --save-every: folder for a card copy per room saved in
        self.saved_rooms = set()   # rooms saved in (--save-every)
        self.stop_reason = None    # set: end the run now
        self.credits_seen = False  # zone 68 (credits): the clear save follows
        self.clear_presses = 0
        self.clear_before = None
        self.zero_hp_since = None  # frame Ashley's HP first read 0 (-1: death counted)
        self.map_job = None        # [kind, state key, steps, step, since] while mapping abilities
        self.list_seen = (None, 0)  # (ability list scroll, rows, cursor), frame first seen
        self.map_tries = [0, 0]    # chain, defense
        self.equip_wanted = True   # a chest was looted (or start): try the equipment
        self.equip_job = None      # [slot index, try, start frame, sequence]
        self.room_job = None       # make_room: disassembling a weapon
        self.misc_job = None       # misc_room: discarding a known grimoire
        self.misc_failed = set()   # items misc_room could not discard
        self.misc_tries = {}
        self.misc_targeted = set()  # grimoires whose spell needs a target (kept, used at one)       # item: failed misc_room attempts
        self.room_done = False     # nothing (more) to disassemble
        self.equip_given_up = set()
        self.fight_target = None   # slot of the enemy the fight aims at
        self.forge_job = None
        self.forged_in = set()     # workshop rooms forged in this run
        self.forge_count = 0
        self.degenerate_casts = {}  # enemy slot -> Degenerate casts this fight
        self.unlock_job = None      # Unlock on a sealed chest (unlock())
        self.chest_later = None  # frame a sealed chest was put off (Silence, MP)
        self.unlock_tries = {}      # (room, chest id) -> Unlock casts
        self.unlock_ready = None    # (room, chest id) whose "bound by magic" just showed
        self.hits_on = {}          # enemy slot -> [HP drops, damage] this fight
        self.untouchable = set()   # enemy slots the weapon almost never hits (LOW_HIT)
        self.untouch_risk = None   # RISK when the last slot was found untouchable
        self.fight_room = None     # room of the last frame with enemies alive
        self.last_kill = 0
        self.last_damage = 0       # frame an enemy last lost HP
        self.left_rooms = set()    # rooms whose fight was given up
        self.came_from = None      # the room before room_now
        self.fight_names = []      # enemy names at the fight start (state "names")
        self.flee = None           # (room fled, navigator goal_room and goal_rooms before)
        self.enemy_hp_was = {}
        self.reach_floor = MIN_REACH  # longest distance a hit landed from, this fight
        self.attack_from = None       # (frame, distance) of the last attack started
        self.qa_hp = None          # --qa-hp N, and --qa-hp-room (zone, room) or None
        self.qa_hp_room = None
        self.fight_swap_at = -TARGET_SWAP_GAP
        self.data_presses = 0      # presses since the Data menu opened
        self.save_card_before = None  # card bytes before saving
        self.save_seek = set()     # tiles of the save room walked while seeking
        self.save_walk = None      # (room, frame of the last new tile, tiles) of a walk to a save point
        self.tp_job = None         # [start frame, room, phase, phase frame] of a teleport
        self.save_unreach = set()  # rooms whose save point was out of reach (in saved_rooms)
        self.load_card = None      # --load: card image to continue from
        self.load_logged = False
        self.explore_dir = 0
        self.explore_since = 0
        self.last_pos = None
        self.still_frames = 0
        import random
        self.rng = random.Random(1)  # fixed seed: runs stay reproducible
        self.fight_start = self.fight_enemies = 0
        self.keep = None           # --keep-distance: hold this distance, no attacks
        self.keep_zone = None      # --keep-zone: only in this zone (fight normally elsewhere)
        self.keep_min_hp = 0       # --keep-min-hp: only from enemies with this max HP
        self.rest_risk = None      # --rest-risk: wait for RISK to fall to this
        self.rush = None           # (target room, start frame, goal_room before) in a time challenge
        self.rush_room = None      # room of the last frame (to see a room entered)
        self.resting = None
        self.keep_frames = None    # --keep-frames: then fight normally
        self.keep_started = {}     # enemy slot -> frame keeping distance began
        self.keep_dir = {1: 0, -1: 0}  # learned direction to move away / closer
        self.keep_since = 0
        self.keep_start_dist = None
        self.keep_want = 0
        self.last_dist = None
        self.last_effect = None
        self.nav = navigator.Navigator(self.log)
        self.save_tiles = self.nav.save_tiles  # (zone, room) -> tile of its save point (nav memory)
        self.big_hits = self.nav.big_hits      # enemy model ids present -> biggest hit seen (nav memory)
        self.fight_end = -10 ** 9              # frame the last fight ended
        self.event_end = -10 ** 9              # last frame a scripted event (event 4) ran
        self.held = 0              # buttons sent for the previous frame
        self.chase = None          # [enemy slot, frame, best distance] while approaching
        self.loot_start = None     # frame a chest's item list appeared
        self.store_job = None      # container storing: dict (store_step)
        self.store_done = set()    # rooms whose container was tidied
        self.removed_in = set()    # workshops whose container was checked for forge partners
        self.loot_discard_logged = False
        self.chest_wait = None     # frame a chest showed no list yet (ui 9, menu 63)
        self.loot_items = None     # the items when it appeared
        self.loot_seen = None      # the last loot list seen (to log what was left)
        self.heal_downs = 0        # Down taps to the Cure item in the item menu
        self.heal_spell = False    # this heal casts Heal
        self.big_hit, self.big_hit_hp, self.big_hit_room = 0, None, None  # biggest HP drop in the room
        self.heal_spell_off = 0    # no Heal casts before this frame (one failed)
        self.out_of_cures = False
        self.ignored = {}          # enemy slot -> frame until which it is ignored
        self.imp_wait_start = {}   # IMP_WAIT room -> frame the wait began
        self.pit_ignored = set()   # (room, enemy slot) Ashley fell into a pit going for
        self.last_hurt = -10 ** 9  # frame Ashley last lost HP
        self.room_now, self.room_frame = None, 0  # room of the last state, since when

    def log(self, frame, text):
        self.events.append("%d: %s" % (frame, text))
        print("E %s" % self.events[-1], flush=True)  # live, for long runs (report.md comes at the end)

    def track(self, s, frame):
        """Bookkeeping: damage, kills, deaths, fight start/end, rooms."""
        room = tuple(s["room"]) if s.get("room") else None
        if room and s.get("in_game") and room not in self.rooms:
            self.rooms.add(room)
            self.stats["rooms"] = len(self.rooms)
            name = roomnames.name(*room)
            self.log(frame, "entered zone %d room %d%s" % (room + ((" (%s)" % name) if name else "",)))
        if room and room[0] == 68 and not self.credits_seen:
            self.credits_seen = True
            self.log(frame, "credits: the clear-data save follows")
        if room != self.room_now:
            self.nav.unlocked.discard(room)  # in again: its map is fresh
            if self.room_now in self.nav.fights_open and self.room_now not in self.nav.fights_skip:
                # Left a room of an open fight with it still open: not a
                # goal again in this run (40/23 Forest River: sent there for
                # its open fight, Ashley found the Basilisk out of reach and
                # walked out by the door he came in, toward 40/16, which sent
                # him back to 40/23 for 575000 frames).
                self.nav.fights_skip.add(self.room_now)
                self.log(frame, "left zone %d room %d with its fight still open" % self.room_now)
            self.came_from, self.room_now, self.room_frame = self.room_now, room, frame
        sp = s.get("save_point", 0)
        if sp and room and s.get("pos"):
            self.save_tiles[room] = self.nav.tile_of(s["pos"])
        elif room and room not in self.save_tiles and s.get("save_tiles") and frame - self.room_frame > navigator.STALE_MAX:
            # The room's save points from the room data (bot_state.c): no
            # need to step on one first (13/12's was never stepped on, so
            # --save-every passed it by).
            x, z = s["save_tiles"][0][:2]
            self.save_tiles[room] = (x, z)
        if sp and sp not in self.save_points:
            self.save_points.add(sp)
            self.log(frame, "on save point %d (zone %d room %d, pos %s)"
                     % ((sp,) + (room or (0, 0)) + (s.get("pos"),)))
        hp = s.get("hp")
        if hp:
            if self.last_ashley_hp is not None and hp[0] < self.last_ashley_hp:
                self.stats["damage_taken"] += self.last_ashley_hp - hp[0]
                self.last_hurt = frame
                if self.keep is not None:
                    self.log(frame, "Ashley hit: -%d HP (effect %s, distance %s)" % (
                        self.last_ashley_hp - hp[0], s.get("effect"),
                        None if self.last_dist is None else int(self.last_dist)))
            # A death is HP at 0 for a while: a fall in water (15/6, 15/8)
            # reads 0 for a moment while Ashley is put back on the bank.
            if hp[0] > 0:
                self.zero_hp_since = None
            elif self.zero_hp_since is None:
                self.zero_hp_since = frame
            elif self.zero_hp_since >= 0 and frame - self.zero_hp_since >= DEATH_FRAMES:
                self.zero_hp_since = -1  # counted
                self.stats["deaths"] += 1
                self.log(frame, "Ashley died")
                if self.save_every is not None:
                    # The game goes back to the last save; the next run
                    # resumes from its card copy and memory.
                    self.stop_reason = "Ashley died"
                # The game goes back to the last save: gear looted since
                # then is gone, so a pending equip would pick the wrong item.
                self.equip_wanted, self.equip_job = False, None
            self.last_ashley_hp = hp[0]
        if self.keep is not None and s.get("effect") != self.last_effect:
            self.last_effect = s.get("effect")
            self.log(frame, "action effect %s (distance %s)" % (
                self.last_effect, None if self.last_dist is None else int(self.last_dist)))
        alive = 0
        for slot, ehp, emax, *rest in s.get("enemies", []):
            if rest and (rest[-1] == ROLE_LEVER or rest[-1] & HIDDEN_ROLE):
                continue
            prev = self.last_hp.get(slot)
            if prev is not None and ehp < prev:
                self.stats["damage_dealt"] += prev - ehp
                self.last_damage = frame
                if ehp == 0:
                    self.stats["kills"] += 1
                    self.last_kill = frame
                    self.log(frame, "enemy in slot %d defeated" % slot)
            self.last_hp[slot] = ehp
            alive += ehp > 0
        fight = s.get("in_game") == 1 and s.get("event") != 4 and alive > 0
        room = tuple(s.get("room") or ())
        nroom = self.nav.rooms.get(room)
        if (fight and room in self.left_rooms and nroom is not None and nroom.doors
                and len(nroom.failed_doors) >= len(nroom.doors)):
            # Left for later, but no door opens (53/25 Excavated Hollow:
            # "The door is locked!" while its Water Elemental lives; the bot
            # tried the door for 440000 frames): fight on.
            self.left_rooms.discard(room)
            self.nav.fights_skip.discard(room)
            self.last_damage = frame
            self.locked_rooms = getattr(self, "locked_rooms", set()) | {room}
            self.log(frame, "no door of zone %d room %d opens while its enemies live: fighting on"
                     % room)
        if not fight and nroom is not None and room in getattr(self, "locked_rooms", ()):
            self.locked_rooms.discard(room)
            nroom.failed_doors.clear()  # the enemies are dead: the doors open now
        # Never a boss not beaten yet: its arena is shut, and leaving only
        # walked Ashley about (g56, 27/1: Guildenstern given up after 9000
        # frames of missed spells, the ending never came).
        boss = room in navigator.BOSS_ROOMS and room not in self.nav.bosses_done
        if (fight and self.in_fight and room not in self.left_rooms and not boss
                and frame - max(self.fight_start, self.last_kill, self.last_damage) > FIGHT_NO_DAMAGE):
            # Not one point of damage for that long (15/5 after the Golem:
            # two Skeletons stayed at full HP for 13000 frames while they
            # took Ashley's cures one by one until he died): leave them for
            # a later visit.
            self.left_rooms.add(room)
            self.nav.fights_open.add(room)
            self.nav.fights_skip.add(room)
            self.log(frame, "no damage dealt for %d frames: leaving the enemies of zone %d room %d"
                     % (FIGHT_NO_DAMAGE, room[0], room[1]))
        hp = s.get("hp") or [1, 1]
        if (fight and self.in_fight and room not in self.left_rooms and hp[0] > 0
                and frame - self.room_frame > ROOM_SETTLE and self.flee is None
                and hp[0] < hp[1] * FLEE_BELOW
                and not any(it[0] in CURE_ITEMS for it in s.get("items") or [])
                and (s.get("mp") or [0])[0] < 2 * HEAL_SPELL_MP):
            # No HP item, at most one Heal left (real1, 40/18: MP 6, a Heal
            # at a time as MP came back, 28000 frames on the edge until two
            # Ichthious killed him), and hurt: get out and rest (MP and
            # HP come back in the field; 40/2, 48/8: Ashley fought on with
            # nothing left and died). Back to the room he came from (its
            # enemies are dead) until rested (48/8: left alone, the
            # navigator took him on into the next room's enemies).
            self.left_rooms.add(room)
            self.nav.fights_open.add(room)
            self.nav.fights_skip.add(room)
            self.log(frame, "nothing left to heal with at %d/%d HP: leaving the enemies of zone %d room %d"
                     % (hp[0], hp[1], room[0], room[1]))
            if self.came_from and self.came_from[0] and self.came_from in self.nav.rooms:
                self.flee = (room, self.nav.goal_room, list(self.nav.goal_rooms))
                self.nav.goal_room, self.nav.goal_rooms = self.came_from, []
                self.log(frame, "back to zone %d room %d to rest" % self.came_from)
        if (fight and self.in_fight and room not in self.left_rooms and not boss
                and frame - max(self.fight_start, self.last_kill) > FIGHT_GIVE_UP):
            # No kill for that long (50/10: a Goblin Leader on a 384 ledge
            # out of reach healed and paralysed Ashley for 37000 frames until
            # he ran out of HP items): leave that room's enemies.
            self.left_rooms.add(room)
            self.nav.fights_open.add(room)
            self.nav.fights_skip.add(room)
            self.log(frame, "no kill for %d frames: leaving the enemies of zone %d room %d"
                     % (FIGHT_GIVE_UP, room[0], room[1]))
        # Every HP drop of an enemy (Ashley's hits land some frames after
        # the attack is judged, so count them here).
        hp_now = {e[0]: e[1] for e in s.get("enemies", []) if e[1] is not None}
        for slot, hp in hp_now.items():
            was = self.enemy_hp_was.get(slot)
            if was is not None and 0 < was - hp and hp > 0:
                h = self.hits_on.setdefault(slot, [0, 0])
                h[0] += 1
                h[1] += was - hp
                if (slot == self.fight_target and self.attack_from is not None
                        and frame - self.attack_from[0] <= ATTACK_PERIOD + HIT_LANDS):
                    # The attack started from there hit: misses never close
                    # in nearer than that (50/10: hits from 185 below a
                    # ledge, then misses shrank the reach to 96, which the
                    # ledge never allows).
                    self.reach_floor = max(self.reach_floor, int(self.attack_from[1]) + 8)
        self.enemy_hp_was = hp_now
        if fight and not self.in_fight:
            self.fight_start, self.fight_enemies = frame, alive
            self.fight_names = sorted({n[1] for n in s.get("names") or []})
        if not fight and self.in_fight:
            # Enemies are briefly visible outside fights during scene
            # transitions: only count fights that last a moment.
            if frame - self.fight_start >= MIN_FIGHT_FRAMES:
                self.stats["fights"] += 1
                self.log(self.fight_start, "fight started: %d enemies (%s)"
                         % (self.fight_enemies, ", ".join(self.fight_names)))
                self.log(frame, "fight over after %d frames" % (frame - self.fight_start))
                self.fight_end = frame
                self.casters.clear()
                self.degenerate_casts.clear()
                self.hits_on.clear()
                self.untouchable.clear()
                self.reach_floor = MIN_REACH
                self.art_job = None
                if (room not in self.left_rooms
                        and (self.last_kill >= self.fight_start
                             or frame - self.fight_start >= FIGHT_RESET_MIN)):
                    # (Not for enemies left alone: 51/4's Imps came and went
                    # every ~100 frames, and each reset wiped the walk to the
                    # door and its give-up timer for 260000 frames. Nor after
                    # a short fight with no kill: ngp5, 32/3, a Crimson Blade
                    # caster in a pit started 2300 fights of 170-290 frames,
                    # each end un-blocking the tiles round the pits.)
                    self.nav.fight_over()
        if (self.untouchable and self.untouch_risk is not None
                and (s.get("risk") or 0) <= self.untouch_risk - UNTOUCH_RISK_DROP):
            # The hit chance was that low at that RISK (14/0: 6% at RISK
            # 99); with RISK down (Vera items, rest) fight again, else the
            # enemy left alone hits Ashley while he heals for good.
            self.log(frame, "RISK down from %d to %s: fighting slots %s again" % (
                self.untouch_risk, s.get("risk"), sorted(self.untouchable)))
            self.untouchable.clear()
            self.untouch_risk = None
            self.left_rooms.discard(room)
            self.nav.fights_skip.discard(room)
        if not fight and room in self.nav.fights_open and s.get("in_game") == 1 \
                and s.get("enemies") is not None and alive == 0 and self.last_hp \
                and room == self.fight_room and frame - self.last_kill < 120:
            self.nav.fights_open.discard(room)  # won after all
            self.log(frame, "the fight of zone %d room %d is won" % room)
        if (not fight and self.in_fight and room in navigator.BOSS_ROOMS and room not in self.nav.bosses_done
                and alive == 0 and self.last_hp and frame - self.last_kill < 120):
            self.nav.bosses_done.add(room)
            self.log(frame, "boss of zone %d room %d (%s) beaten" % (room + (navigator.BOSS_ROOMS[room],)))
            # A boss's death opens ways (40/22 Earth Dragon: the Snowflies
            # leave 40/11's door to 40/13; tried before the fight, its
            # tiles stayed "out of reach" and the forest was left for good).
            for r in self.nav.rooms.values():
                r.blocked_steps.clear()
                r.unreachable.clear()
                r.failed_doors.clear()
                r.gap_fails.clear()
            self.nav.unlocked |= set(navigator.UNLOCKS.get(room, ()))
            if self.nav.teleport_want is not None and getattr(self, "tp_job", None) is None:
                # Chosen while the boss still barred the way (im10: 24/0's
                # Djinn, "nothing left on foot" mid-fight; its death works
                # 24/5's bridge, yet Ashley went on to 13/0).
                self.nav.teleport_want = None
                self.log(frame, "teleport dropped: the boss opened ways")
        if fight:
            self.fight_room = room
        self.in_fight = fight
        self.stats["frames_in_fight"] += fight

    def heal(self, s, frame):
        """Runs the heal sequence; returns buttons, or None when not healing."""
        hp = s.get("hp")
        ui = s.get("ui")
        if self.backing_out > 0:
            # Leave any open menu: cross until free control comes back.
            self.backing_out -= 1
            if ui == UI_FREE:
                self.backing_out = 0
                return 0
            return buttons("cross") if self.backing_out % 10 < 3 else 0
        room = tuple(s.get("room") or ())
        el_mana = self.element_mana(s)
        if (self.qa_hp and (self.qa_hp_room is None or room == self.qa_hp_room)
                and self.nav.want_item is None and self.heal_start is None and not el_mana
                and not (s.get("status", 0) & PARALYSIS
                         or (s.get("status", 0) & CURSE and any(it[0] in CURSE_ITEMS for it in s.get("items") or [])))):
            # --qa-hp refills HP itself (bot_state.c): heals would only take
            # Ashley's turns (50/22: heal, Ogre hit, heal ... no attack).
            # (Not an item the navigator asked for.) Paralysis still gets
            # cured: Kali's Caesar's Thrust kept Ashley paralysed for 640000
            # frames with 21 Yggdrasil's Tears in the bag (god29).
            return None
        if room != self.big_hit_room:
            self.big_hit_room, self.big_hit = room, 0
        # The same enemies elsewhere hit as hard (40/9-40/10: a Basilisk's
        # Acid Breath, 213, first seen as the hit that killed Ashley at 213
        # HP: the room's own record had been reset by the door between).
        kinds = frozenset(a[1] for a in s.get("actors") or [] if a[0] > 0 and len(a) > 1
                          and any(e[0] == a[0] and e[1] > 0 for e in s.get("enemies") or []))
        if hp and self.big_hit_hp is not None and hp[0] < self.big_hit_hp:
            self.big_hit = max(self.big_hit, self.big_hit_hp - hp[0])
            if kinds:
                self.big_hits[kinds] = max(self.big_hits.get(kinds, 0), self.big_hit)
        if kinds:
            self.big_hit = max(self.big_hit, self.big_hits.get(kinds, 0))
        self.big_hit_hp = hp[0] if hp else None
        if self.heal_start is None:
            if (self.room_job is not None or self.equip_job is not None or self.map_job is not None
                    or self.repair_job is not None):
                return None  # another menu job is under way (its menu may still be opening)
            if (not hp or hp[1] <= 0 or hp[0] <= 0
                    or frame < self.heal_retry or not s.get("items")
                    or s.get("event") == 4 or ui != UI_FREE or s.get("delay", 1) != 0):
                return None
            ids = [it[0] for it in s["items"]]
            risk = s.get("risk", 0)
            self.heal_poison, self.heal_spell, self.heal_mana = 0, False, False
            self.heal_boost = None
            cures_held = sum(it[1] for it in s["items"] if it[0] in CURE_ITEMS)
            learned = s.get("learned") or []
            # After a failed cast items come first for a while; with none
            # held the spell stays (15/6: a cast at 249/269 "did not rise",
            # then 6000 frames with no Heal and no item; Ashley died at MP 36).
            spell = (HEAL_SPELL in learned and (s.get("mp") or [0])[0] >= HEAL_SPELL_MP
                     and (frame >= self.heal_spell_off or not cures_held))
            calm = not self.hostile(s, frame)
            poisoned = s.get("status", 0) & POISON
            if poisoned and not calm and hp[0] >= hp[1] * POISON_FIGHT_ABOVE:
                # In a fight, finish the enemy first (15/11: a 44 HP enemy
                # poisoned Ashley again after each cure; he cured and healed
                # for 6000 frames, used up the Faerie Chortles and died).
                poisoned = 0
            # Danger: below half, or below the biggest hit seen in this room
            # (the Wyvern's breath took 222-239 of 260 at RISK 0: at 199 HP
            # after a bite, the next breath killed Ashley).
            danger = max(hp[1] * HEAL_BELOW, min(self.big_hit + HEAL_HIT_MARGIN, hp[1] * 0.95))
            if any(e[1] > 0 and e[2] >= SHIELD_FOE_HP for e in s.get("enemies") or []):
                # A boss: its special can take most of the HP before any hit
                # was seen here (50/6 from a new game: in at 211/265, the
                # Wyvern's breath does 222-239; Ashley died in 236 frames).
                danger = max(danger, hp[1] * HEAL_BOSS_BELOW)
            elif self.nav.next_to_boss(s.get("room") or ()) is not None and not self.hostile(s, frame):
                danger = max(danger, hp[1] * HEAL_BOSS_BELOW)  # before the boss's door
            if self.nav.want_item is not None and calm and self.nav.want_item in ids:
                # An item the navigator asked for, first (a Faerie Wing
                # before a long jump: a "runjump" recipe step; 53/31: a cure
                # and two Heals first, and the wait for it ran out).
                item = self.nav.want_item
                self.heal_items, self.heal_risk = (item,), None
                self.heal_boost = (item, sum(it[1] for it in s["items"] if it[0] == item), calm)
                self.log(frame, "using item %d for the navigator" % item)
            elif hp[0] < danger:
                # Heal (~65 for 6 MP, MP comes back) while MP lasts; items,
                # strongest first, without it or when HP is critical and a
                # Bulb or better is held. (Items first used every cure on the
                # way: Ashley reached the 40/24 bosses with none, and their
                # spell drained his MP to 0, so he died with nothing.)
                have = any(i in CURE_ITEMS for i in ids)
                strong = any(i in CURE_ITEMS_BEST[:5] for i in ids)
                item = have and (not spell or (hp[0] < hp[1] * HEAL_CRITICAL and strong))
                self.heal_items, self.heal_risk, self.heal_spell = CURE_ITEMS_BEST, None, spell and not item
                if (not have and not spell and HEAL_SPELL in learned
                        and (s.get("mp") or [0])[0] < HEAL_SPELL_MP
                        and any(i in MANA_ITEMS for i in ids)):
                    self.heal_items, self.heal_mana = MANA_ITEMS, True
            elif (DEGENERATE in learned and any(i in MANA_ITEMS for i in ids)
                    and (s.get("mp") or [0])[0] < DEGENERATE_MP + HEAL_SPELL_MP * HEAL_RESERVE
                    and any(e[1] > 0 and e[2] >= SHIELD_FOE_HP and len(ev_e) > 5
                            and ev_e[5] >= DEGENERATE_STR and not ev_e[4] & STR_DOWN
                            for e in s.get("enemies") or []
                            for ev_e in [next((x for x in s.get("evasion") or [] if x[0] == e[0]), [])])):
                # A strong boss without StrDown and too little MP for
                # Degenerate (50/6: MP 11, the Wyvern killed Ashley; with
                # Degenerate at once he won): a mana item first.
                self.heal_items, self.heal_risk, self.heal_mana = MANA_ITEMS, None, True
            elif el_mana:
                # An elemental (blades do next to nothing) and too little MP
                # for its ELEMENT_SPELLS spell: a mana item.
                self.heal_items, self.heal_risk, self.heal_mana = MANA_ITEMS, None, True
            elif (poisoned and ANTIDOTE_SPELL in learned and frame >= self.heal_spell_off
                    and (s.get("mp") or [0])[0] >= ANTIDOTE_MP):
                # Antidote (MP comes back by itself) before the items.
                self.heal_items, self.heal_risk, self.heal_poison = POISON_ITEMS, None, POISON
                self.heal_spell = ANTIDOTE_SPELL
            elif s.get("status", 0) & PARALYSIS and any(i in PARALYSIS_ITEMS for i in ids):
                self.heal_items, self.heal_risk, self.heal_poison = PARALYSIS_ITEMS, None, PARALYSIS
            elif s.get("status", 0) & CURSE and any(i in CURSE_ITEMS for i in ids):
                self.heal_items, self.heal_risk, self.heal_poison = CURSE_ITEMS, None, CURSE
            elif poisoned and any(i in POISON_ITEMS for i in ids):
                # Before the top-up: poisoned, a top-up drains again (50/7:
                # 12 HP per 60 frames, healed to full 30 times in a row).
                # Poison never wears off (146C.c func_80087EF4 re-arms its
                # timer every tick): only Faerie Chortle cures it.
                self.heal_items, self.heal_risk, self.heal_poison = POISON_ITEMS, None, POISON
            elif calm and hp[0] < hp[1] and HEAL_SPELL not in learned and HEAL_GRIMOIRE in ids:
                # Grimoire Guerir: reading it heals and teaches Heal (MP,
                # which comes back by itself, instead of cure items).
                self.heal_items, self.heal_risk = (HEAL_GRIMOIRE,), None
                self.log(frame, "reading Grimoire Guerir (Heal)")
            elif calm and hp[0] < hp[1] * HEAL_CALM_SPELL_BELOW and spell:
                self.heal_items, self.heal_risk, self.heal_spell = CURE_ITEMS, None, True
            elif (hp[0] < hp[1] * HEAL_CALM_BELOW and cures_held >= HEAL_CALM_CURES
                    and calm and not poisoned):
                # (Poisoned with no cure left: no top-up, the poison drains
                # it again; 50/7 used up every cure item that way.)
                # Out of fights with cures to spare, top up: a boss special
                # can take more than half (the 17/0 dragon's breath took
                # 148 of 254, Ashley entered at 147).
                self.heal_items, self.heal_risk = CURE_ITEMS, None
            elif (risk > RISK_ABOVE and (not self.hostile(s, frame) or self.risk_blocks_hits(s))
                    and any(i in RISK_ITEMS for i in ids)):
                # In a fight too when RISK is what stops the hits (14/0: 6%
                # at RISK 99; left alone, the Lizardman killed Ashley at
                # the locked door).
                self.heal_items, self.heal_risk = RISK_ITEMS, risk
            elif (not poisoned and self.boost_items(ids, calm, s.get("mp"))
                    and not any(e[1] > 0 and e[2] >= SHIELD_FOE_HP for e in s.get("enemies") or [])):
                # Not with a boss alive (50/6: a grimoire read at 700 away,
                # in the Wyvern's breath range, ~300 frames for nothing).
                item = self.boost_items(ids, calm, s.get("mp"))[0]
                self.heal_items, self.heal_risk = (item,), None
                self.heal_boost = (item, sum(it[1] for it in s["items"] if it[0] == item), calm)
                self.log(frame, "using item %d (%s)" % (item, "stat elixir" if item in STAT_ITEMS
                                                        else "grimoire"))
            else:
                return None
            cures = [i for i, item in enumerate(ids) if item in self.heal_items]
            if self.heal_items in (CURE_ITEMS_BEST, POISON_ITEMS, PARALYSIS_ITEMS):
                order = self.heal_items
                best = next((c for c in order if c in ids), None)
                self.heal_items = (best,) if best is not None else (
                    CURE_ITEMS if order is CURE_ITEMS_BEST else order)
                cures = [i for i, item in enumerate(ids) if item in self.heal_items]
            if self.heal_spell:
                cures = [0]  # cast, no item needed
            if not cures:
                if not self.out_of_cures:
                    self.out_of_cures = True
                    self.log(frame, "no HP item left (items %s)" % s["items"])
                return None
            self.out_of_cures = False
            # The item menu lists the items in this order, cursor on the first.
            self.heal_downs = cures[0]
            self.heal_start, self.heal_hp = frame, hp[0]
            self.heal_mp = (s.get("mp") or [0])[0]
            if self.heal_mana:
                self.log(frame, "MP %d: drinking a mana item" % self.heal_mp)
            self.heal_presses, self.heal_menu_frame, self.heal_on_cure = 0, None, False
            if self.heal_spell == ANTIDOTE_SPELL:
                self.log(frame, "casting Antidote, MP %d" % s["mp"][0])
            elif self.heal_spell:
                self.log(frame, "casting Heal at %d/%d HP, MP %d" % (hp[0], hp[1], s["mp"][0]))
            elif self.heal_poison:
                self.log(frame, "curing %s" % STATUS_NAMES.get(self.heal_poison, "status"))
            elif self.heal_risk is None and not self.heal_boost:
                self.log(frame, "healing at %d/%d HP" % (hp[0], hp[1]))
            else:
                self.log(frame, "lowering RISK %d" % risk)
        t = frame - self.heal_start
        # Vera Root takes 25: more than RISK falls by itself meanwhile.
        if self.heal_risk is not None and s.get("risk", 0) < self.heal_risk - 10:
            self.stats["risk_lowered"] += 1
            self.log(frame, "RISK lowered to %d" % s["risk"])
            self.heal_start = None
            self.backing_out = HEAL_BACK_OUT * 10
            return 0
        if self.heal_boost:
            item, count = self.heal_boost[:2]
            if sum(it[1] for it in s.get("items") or [] if it[0] == item) < count:
                self.stats["items_used"] = self.stats.get("items_used", 0) + 1
                self.log(frame, "used item %d (hp %s mp %s)" % (item, hp, s.get("mp")))
                if item == self.nav.want_item:
                    self.nav.want_item, self.nav.item_used = None, (item, frame)
                self.heal_start = self.heal_boost = None
                self.backing_out = HEAL_BACK_OUT * 10
                return 0
        elif self.heal_poison:
            if not s.get("status", 0) & self.heal_poison:
                what = STATUS_NAMES.get(self.heal_poison, "status")
                self.stats[what + "_cured"] = self.stats.get(what + "_cured", 0) + 1
                self.log(frame, what + " cured")
                self.heal_start = None
                self.backing_out = HEAL_BACK_OUT * 10
                return 0
        elif self.heal_mana:
            if (s.get("mp") or [0])[0] > self.heal_mp:
                self.log(frame, "MP up to %d" % s["mp"][0])
                self.heal_start = None
                self.backing_out = HEAL_BACK_OUT * 10
                return 0
        elif self.heal_risk is None and hp and hp[0] > self.heal_hp and (
                not self.heal_spell or (s.get("mp") or [0])[0] < self.heal_mp):
            # (A cast shows as MP spent: HP alone also rises by itself.)
            self.stats["heals"] += 1
            self.stats["hp_healed"] += hp[0] - self.heal_hp
            self.log(frame, "healed to %d/%d HP" % (hp[0], hp[1]))
            self.heal_start = None
            self.backing_out = HEAL_BACK_OUT * 10
            return 0
        if self.heal_spell:
            # Shaman list (L2+Triangle), Circle on its first spell (Heal),
            # Circle on the target (Ashley), as exp/spells.py.
            spell = HEAL_SPELL if self.heal_spell is True else self.heal_spell
            downs = sum(1 for x in SHAMAN_SPELLS[:SHAMAN_SPELLS.index(spell)]
                        if x in (s.get("learned") or []))
            base = 60 + 20 * downs
            if t < 12:
                return buttons("l2", "triangle") if 4 <= t < 8 else buttons("l2")
            if any(40 + 20 * k <= t < 43 + 20 * k for k in range(downs)):
                return buttons("down")  # (the list opens on its first row)
            if any(k <= t < k + 3 for k in (base, base + 40, base + 80)):
                return buttons("circle")
            if t < HEAL_SPELL_WAIT:
                return 0
            self.heal_spell_off = frame + HEAL_SPELL_OFF  # items for a while
            return self.heal_failed(frame, "Heal spell: HP did not rise")
        if self.heal_menu_frame is None:
            if ui == UI_MENU:
                self.heal_menu_frame = frame
            elif t >= HEAL_OPEN_FRAMES:
                return self.heal_failed(frame, "the menu did not open")
            elif ui == UI_SHORTCUT:
                return buttons("l2", "up") if t % 10 < 3 else buttons("l2")
            else:
                return buttons("l2")
        ml = s.get("misc_list")
        if ml is not None and not self.heal_on_cure:
            # The list remembers its cursor and follows its own order
            # (bot_state.c misc_list): move to the first cure item (the list
            # wraps), then confirm from there.
            row, ids = ml
            target = next((k for k, i in enumerate(ids) if i in self.heal_items), None)
            if target is None:
                return self.heal_failed(frame, "no cure item in the list")
            if row != target:
                down = (target - row) % len(ids)
                key = "down" if down <= len(ids) - down else "up"
                return buttons(key) if (frame - self.heal_menu_frame) % HEAL_DOWN_GAP < 3 else 0
            self.heal_on_cure, self.heal_downs = True, 0
            self.heal_menu_frame = frame - HEAL_MENU_SETTLE
        since = frame - self.heal_menu_frame - HEAL_MENU_SETTLE - self.heal_downs * HEAL_DOWN_GAP
        if since < 0 and frame - self.heal_menu_frame < HEAL_MENU_SETTLE:
            return 0  # the list ignores input while it opens
        if since < 0:
            # Down to the Cure item first (one tap every HEAL_DOWN_GAP frames).
            # Held 3 frames: the game does not read the pad every frame.
            return buttons("down") if (-since) % HEAL_DOWN_GAP < 3 else 0
        if self.heal_presses >= HEAL_PRESSES and since >= (HEAL_PRESSES + 2) * HEAL_PRESS_GAP:
            return self.heal_failed(frame, "HP did not rise")
        if since > 0 and since % HEAL_PRESS_GAP == 0 and self.heal_presses < HEAL_PRESSES:
            self.heal_presses += 1
        return buttons("circle") if since % HEAL_PRESS_GAP < 3 and since >= HEAL_PRESS_GAP else 0

    def boost_items(self, ids, calm, mp):
        """Held stat elixirs and grimoires not given up, in bag order. Out
        of fights all of them but the grimoires that failed there (an attack
        spell needs an enemy target: Degenerate); in fights only those.
        A grimoire also casts its spell (Flame Sphere took 36 MP): read
        only at full MP out of fights, GRIMOIRE_FIGHT_MP of it in fights
        (two read in a row left 6 MP and no Heal: Ashley died in 50/17)."""
        mp_ok = mp and mp[0] >= mp[1] * (1 if calm else GRIMOIRE_FIGHT_MP)
        return [i for i in ids if (i in STAT_ITEMS or (i in GRIMOIRES and i != HEAL_GRIMOIRE
                                                       and i not in POISON_ITEMS and mp_ok))
                and i not in self.boost_given_up and (i in self.boost_need_enemy) != calm]

    def heal_failed(self, frame, why):
        if self.heal_boost:
            item, _, calm = self.heal_boost
            if item in GRIMOIRES and calm:
                self.boost_need_enemy.add(item)  # try it in the next fight
            else:
                # In a fight it can also fail for want of MP (Spirit Surge
                # takes 28): a few tries before giving it up.
                self.boost_fails[item] = self.boost_fails.get(item, 0) + 1
                if item in STAT_ITEMS or self.boost_fails[item] >= BOOST_TRIES:
                    self.boost_given_up.add(item)
            self.heal_boost = None
        self.stats["heals_failed"] += 1
        self.log(frame, "heal attempt failed: %s" % why)
        self.heal_start, self.heal_retry = None, frame + HEAL_COOLDOWN
        self.backing_out = HEAL_BACK_OUT * 10
        return 0

    def equip(self, s, frame):
        """After a chest: put new gear on the slots of EQUIP_SLOTS that
        still want it (gear_slots when the state lists armour and shields).
        Returns the buttons to hold, or None when idle."""
        e = s.get("equip")
        self.cur = s
        if self.equip_job is None:
            # Not with enemies alive in the room (40/9-40/10: each fight put
            # the spear on and each pause the sword back, ~900 frames of
            # menus a swap, every few hundred frames).
            if (not self.equip_wanted and frame % WORN_CHECK == 0 and EQUIP_SLOTS is DEFAULT_EQUIP_SLOTS
                    and not any(e[1] > 0 for e in s.get("enemies") or [])
                    and frame - self.fight_end > SWAP_AFTER_FIGHT
                    and self.worn_weapon_swap(s) is not None):
                self.equip_wanted = True  # the worn blade lost its edge
            fight = self.hostile(s, frame)
            swap = self.target_weapon_swap(s, frame) if fight else None
            if fight and swap is None:
                return None
            if (not self.equip_wanted and swap is None) or e is None or s.get("ui") != UI_FREE \
                    or "pos" not in s:
                return None
            if s.get("carrying") or self.nav.wants_weapon():
                return None
            if swap is not None:
                self.fight_swap_at = frame
                self.log(frame, "weapon for slot %d: %s" % (self.fight_target, swap[6]))
            slots = [swap] if swap is not None else None
            if slots is None and EQUIP_SLOTS is DEFAULT_EQUIP_SLOTS:
                slots = self.gear_slots(s)
            if slots is None:
                slots = EQUIP_SLOTS
            todo = [slot for slot in slots if slot[2](e) and slot[0] not in self.equip_given_up]
            if not todo:
                self.equip_wanted = False
                return None
            slot = todo[0]
            # From Items in the COMMAND menu (command_row): Equip, the slot.
            # In the item list, Down slot[4] times (default 1: the entry
            # after the one worn).
            pick = slot[4] if len(slot) > 4 else 1
            # Every row is chosen by its highlight (bot_state.c rows): the
            # Items submenu (EQUIP = item 20, SETUP 21), the slot list
            # (items 10-17: Weapon, Shield, R.Arm ... Accessory) and the
            # item list (items 20+, 20 = the one worn) all remember their
            # cursor (after make_room Items sat on SETUP; a second equip
            # started on the Shield row and changed the wrong slot).
            plan = [("items", 20), ("slot", 10 + slot[1]), ("item", 20 + pick)]
            self.equip_job = [slot, 1, plan, 0, e, None]
            self.equip_t0 = frame
            self.log(frame, "equipping the %s (equip %s)" % (slot[0], e))
        slot, tries, plan, k, before, press = self.equip_job[:6]
        name, _, want, done = slot[:4]
        if frame - self.equip_t0 > EQUIP_TIMEOUT:
            # (ngp17, 13/10: a retry found another screen up, ui 3 menu 15,
            # which command_row waits out for ever: 100000+ frames.)
            self.log(frame, "equip given up for the %s after %d frames (ui %s menu %s)"
                     % (name, EQUIP_TIMEOUT, s.get("ui"), s.get("menu")))
            self.equip_given_up.add(name)
            self.equip_job = None
            self.backing_out = HEAL_BACK_OUT * 10
            return 0
        if press is None:
            if s.get("ui") not in (UI_FREE, UI_MENU):
                return buttons("cross") if frame % 30 == 0 else 0  # another screen: out first
            there = self.command_row(s, frame, "items")
            if there is not True:
                return there
            self.equip_job[5] = frame
            return buttons("circle")  # into Items
        r = (frame - press) % EQUIP_STEP
        if k < len(plan):
            if frame - press < EQUIP_STEP:
                return 0
            step, item = plan[k]
            rows = {x[0]: (x[1], x[2]) for x in s.get("rows") or []}
            if step == "items" and any(x[0] == 22 and len(x) > 3 and x[3] < 300
                                       for x in s.get("rows") or []):
                # A list tab remembered (the storage container left one:
                # im5, 15/6, two equips failed): Right to OPTIONS
                # (EQUIP/SETUP only), the tab bar's last.
                self.equip_job[5] = frame
                return buttons("right")
            # The item list's first row is item 20 too: wait for it at the
            # top (y 18), not the Items submenu's EQUIP (y 50).
            if (min(item, 24) if step == "item" else item) not in rows or (step == "item" and rows.get(20, (0,))[0] != 18):
                if frame - press > EQUIP_STEP * 8:
                    self.equip_job[3] = k = len(plan)  # lost: back out, try again
                return 0  # sliding in
            self.equip_job[5] = frame
            # The item list shows six rows (20-25) and scrolls: past the
            # fifth item the cursor stays on row 24, so count the Downs;
            # it moves on to row 25 only on the list's last item.
            if step == "item" and item > 24 and rows.get(25, (0, 0))[1]:
                self.equip_job[3] = k + 1
                return buttons("circle")
            if step == "item" and item > 24 and rows.get(24, (0, 0))[1]:
                scrolled = self.equip_job[6] if len(self.equip_job) > 6 else 0
                if scrolled < item - 24:
                    self.equip_job[6:] = [scrolled + 1]
                    return buttons("down")
                self.equip_job[3] = k + 1
                return buttons("circle")
            if not (step == "item" and item > 24) and rows[item][1]:
                self.equip_job[3] = k + 1
                return buttons("circle")
            lo, hi = (20, 39) if step != "slot" else (10, 17)
            lit = [x for x in rows if rows[x][1] and lo <= x <= hi]
            if step == "items":
                lit = [x for x in rows if rows[x][1] and x in (20, 21)]
            return buttons("down" if not lit or lit[0] < item else "up")
        if frame - press < EQUIP_STEP:
            return 0
        if s.get("ui") != UI_FREE:
            return buttons("cross") if r == 0 else 0  # back out to the field
        if e is not None and done(e):
            self.log(frame, "equipped the %s: equip %s -> %s" % (name, before, e))
            self.equip_job = None
        elif tries < EQUIP_TRIES:
            self.equip_job = [slot, tries + 1, plan, 0, before, None]
        else:
            self.log(frame, "equip failed for the %s (equip %s)" % (name, e))
            self.equip_given_up.add(name)
            self.equip_job = None
        return 0

    def worn_weapon_swap(self, s):
        """Weapon choice out of fights (also the shield trade-off: score
        adds the best shield's STR to one-handed weapons). Durability: a worn blade loses (maxDp - DP) * 100 / maxDp points of
        weapon damage (146C.c; Fandango at 26% DP lost 73 and hit the 50/19
        Goblin Leaders for the random 1-5 only). When the worn weapon's
        score (blade STR, DP loss) is beaten by WORN_SWAP_GAIN by another
        weapon, equip that one (weapon list row 0 = the one worn, then the
        others in bag order). Repair in a workshop puts DP back (repair)."""
        weapons, blades = s.get("weapons"), s.get("blades")
        if not weapons or not blades or len(blades[0]) < 13:
            return None
        def blade(w):
            return next((b for b in blades if b[4] and b[1] == w[0] and b[2] == w[1]), None)
        boss_next = self.nav.next_to_boss(s.get("room") or ()) is not None
        # A one-handed weapon leaves the hand for the shield, whose STR
        # meets every hit while the weapon is drawn (146C.c shieldStat):
        # count the best shield's STR (with its wear) with it.
        shield = max((x[3] * (400 - ((x[7] - x[6]) * 100 // x[7] if x[7] else 0)) / 400
                      for x in s.get("shields") or [] if len(x) > 7), default=0)
        def score(w):
            b = blade(w)
            if b is None or b[8] <= 0:
                return 0
            loss = (b[8] - b[11]) * 100 // b[8] - weapon_points(b, None)
            hand = 0 if w[1] in TWO_HANDED else shield
            if w[1] in TWO_HANDED and boss_next and s.get("shields"):
                return 0  # a boss behind the door: the shield on (navigator.BOSS_ROOMS)
            return (ASHLEY_STR + b[5] + hand) * (100 + (WEAPON_BASE - loss) // 4)
        worn = [w for w in weapons if w[3]]
        if self.nav.break_failed:
            # A crate strike that broke nothing for a whole plan (53/21:
            # the stack's breakable crates sit 256+ above the island, out of
            # the Sabre Mace's reach; walkthrough: "a spear or crossbow to
            # pick them off, aiming high"): the longest reach for the next try.
            if worn and worn[0][1] in BREAK_REACH:
                return None
            far = [w for w in weapons if not w[3] and w[1] in BREAK_REACH]
            if not far:
                self.nav.break_failed = False
                return None
            best = max(far, key=lambda w: BREAK_REACH.index(w[1]))
            bid = best[0]
            rest = [w for w in weapons if not w[3]]
            return ("weapon %d (reach)" % bid, 0, lambda e: True,
                    lambda e, bid=bid: any(w[0] == bid and w[3] for w in self.cur.get("weapons") or []),
                    (1 if worn else NO_WEAPON_ROW) + rest.index(best), bid)
        free = [w for w in weapons if not w[3] and w[1] not in WORN_SWAP_SKIP]
        if not free:
            return None
        best = max(free, key=score)
        if worn and score(best) <= score(worn[0]) * WORN_SWAP_GAIN:
            return None
        bid = best[0]
        return ("weapon %d" % bid, 0,
                lambda e: True,
                lambda e, bid=bid: any(w[0] == bid and w[3] for w in self.cur.get("weapons") or []),
                (1 if worn else NO_WEAPON_ROW) + free.index(best)
                + sum(1 for w in weapons if not w[3] and w[1] in WORN_SWAP_SKIP
                      and weapons.index(w) < weapons.index(best)), bid)

    def blade_damage(self, b, foe):
        """Estimated damage a hit of blade b (state blades) on foe (state
        evasion entry): 146C.c attack - defense without the armour and
        affinity terms. attack = (STR + blade STR) * weaponDamage / 100,
        weaponDamage = 100 + (base - DP loss %) / 4; defense = (target STR
        - 20) * (100 + its limbs' mean defense vs the blade's damage type)."""
        loss = (b[8] - b[11]) * 100 // b[8] if b[8] > 0 else 100
        klass = foe[6] if len(foe) > 6 else None
        attack = (ASHLEY_STR + b[5]) * (100 + (WEAPON_BASE + weapon_points(b, klass) - loss) // 4) / 100
        limbs = [l for l in foe[3] if l[0] > 0] or foe[3]
        resist = sum(l[2 + b[10]] for l in limbs) / len(limbs)  # l[3..5]: Blunt, Edged, Piercing
        strength = foe[5] if len(foe) > 5 else 100
        return attack - (strength - 20) * (100 + resist) / 100

    def target_weapon_swap(self, s, frame):
        """In a fight: the weapon with the best blade_damage on the enemy the
        fight aims at (fight_target), when it beats the one in hand by
        TARGET_SWAP_GAIN a hit; at most once per TARGET_SWAP_GAP frames.
        An equip slot like worn_weapon_swap's (+ a description), or None."""
        if (frame - self.fight_swap_at < TARGET_SWAP_GAP or self.fight_target is None
                or self.attack_step or self.art_job is not None or s.get("delay", 1) != 0):
            return None
        weapons, blades = s.get("weapons"), s.get("blades")
        foe = next((x for x in s.get("evasion") or [] if x[0] == self.fight_target), None)
        if not weapons or not blades or len(blades[0]) < 13 or foe is None or len(foe) < 6:
            return None
        def damage(w):
            b = next((b for b in blades if b[4] and b[1] == w[0] and b[2] == w[1]), None)
            return -999 if b is None else self.blade_damage(b, foe)
        worn = [w for w in weapons if w[3]]
        free = [w for w in weapons if not w[3]]
        pick = [w for w in free if w[1] not in TARGET_SWAP_SKIP]
        hp = s.get("hp") or [0, 1]
        boss = any(e[2] >= SHIELD_FOE_HP for e in s.get("enemies") or [] if e[1])
        tgt = next((e for e in s.get("enemies") or [] if e[0] == self.fight_target), None)
        if boss and tgt is not None and self.spell_wanted(s, tgt) is not None:
            return None  # Degenerate first (the swap's menu takes ~600 frames)
        if (s.get("equip") or [0])[0] and (self.big_hit * 2 >= hp[1] or (
                boss and frame - self.fight_start < SHIELD_PROBE)):
            # No dropping the shield where a hit took half Ashley's HP, nor
            # in a boss's first SHIELD_PROBE frames, before its hits are
            # seen (50/6: the two-handed Sabre Mace took the Circle Shield
            # off and the Wyvern's Fire Breath, 266-299, more than his 265
            # max HP, killed him at once). Otherwise a two-handed blade may
            # be worth it (50/10 Leaders, 50/17 Fire Elemental: hits of
            # 45-62, and only Blunt gets through, the mace).
            pick = [w for w in pick if w[1] not in TWO_HANDED]
        if not pick:
            return None
        best = max(pick, key=damage)
        if worn and damage(best) < damage(worn[0]) + TARGET_SWAP_GAIN:
            return None
        bid = best[0]
        return ("weapon %d" % bid, 0, lambda e: True,
                lambda e, bid=bid: any(w[0] == bid and w[3] for w in self.cur.get("weapons") or []),
                (1 if worn else NO_WEAPON_ROW) + free.index(best), bid,
                "%d (about %d a hit) instead of %s" % (
                    bid, damage(best), "%d (about %d)" % (worn[0][0], damage(worn[0])) if worn
                    else "bare hands (40/13: a shield had taken the two-handed one off)"))

    def repair(self, s, frame):
        """In a workshop, when any blade, shield or armour is below
        REPAIR_BELOW of its max DP: Items > SETUP > REPAIR (14) > YES (29).
        The game repairs everything at once (MENUC 168.c repairMenu; costs
        1 PP per 100 DP). Returns the buttons to hold, or None when idle."""
        def worn():
            gear = ([(b[11], b[8]) for b in s.get("blades") or [] if len(b) > 12 and b[4]]
                    + [(a[7], a[8]) for a in s.get("armor") or [] if len(a) > 8 and a[3]]
                    + [(x[6], x[7]) for x in s.get("shields") or [] if len(x) > 7 and x[2]])
            return [g for g in gear if g[1] and g[0] < g[1] * REPAIR_BELOW]
        if self.repair_job is None:
            room = tuple(s.get("room") or ())
            if (not s.get("workshop") or room in self.repaired_in or s.get("ui") != UI_FREE
                    or "pos" not in s or s.get("delay", 1) != 0 or self.hostile(s, frame)):
                return None
            if not worn():
                return None
            self.repaired_in.add(room)  # one try per visit
            self.repair_job = {"plan": [("items", 21), ("setup", 14), ("yes", 29)], "k": 0,
                               "start": None, "press": None, "t0": frame, "before": len(worn())}
            self.log(frame, "repairing: %d items below %d%% DP" % (len(worn()), REPAIR_BELOW * 100))
        job = self.repair_job
        if frame - job["t0"] > ROOM_TIMEOUT or (job["k"] >= len(job["plan"]) and not worn()):
            if s.get("ui") != UI_FREE:
                return buttons("cross") if frame % 30 == 0 else 0
            self.log(frame, "repair %s" % ("done" if not worn() else "failed"))
            self.repair_job = None
            return 0
        if job["start"] is None:
            there = self.command_row(s, frame, "items")
            if there is not True:
                return there
            job["start"] = job["press"] = frame
            return buttons("circle")
        if frame - job["press"] < ROOM_STEP:
            return 0
        rows = {r[0]: r[2] for r in s.get("rows") or []}
        if job["k"] < len(job["plan"]):
            _, item = job["plan"][job["k"]]
            if item not in rows:
                return 0
            job["press"] = frame
            if rows[item]:
                job["k"] += 1
                return buttons("circle")
            lit = [r for r in rows if rows[r] and abs(r - item) <= 7 and r != 31]
            return buttons("down" if not lit or lit[0] < item else "up")
        return buttons("circle") if frame % 30 == 0 else 0  # "repair complete": close it

    def forge_plan(self, s):
        """The workshop combine that most raises the best armour set (one
        piece per slot, two for the arms) or the best shield, by forge.py's
        copy of MENUC 168.c combineArmor / combineShields and gear_score.
        Returns (gain, kind, rowA, rowB, text) or None. The combine screen's
        lists (initUiArmor, selectShields): row 0 = the slot, then the bag in
        order without the item picked first (and without accessories)."""
        ws = s.get("workshop") or 0
        armor, shields = s.get("armor"), s.get("shields")
        if not forge.available() or not ws or armor is None or shields is None:
            return None
        if any(len(a) < 9 for a in armor) or any(len(x) < 8 for x in shields):
            return None

        def value(entries, cats):
            total = 0
            for cat, n in cats:
                scores = sorted((gear_score(*e[:4]) for e in entries if e[4] == cat), reverse=True)[:n]
                total += sum(x[0] * 1000 + x[1] for x in scores)
            return total
        # (STR, INT, DP, max DP, category) per item
        cats = ((2, 1), (3, 1), (4, 1), (5, 2))
        a_list = [a for a in armor if a[2] != 7]
        a_stats = {id(a): (a[4], a[5], a[7], a[8], a[2]) for a in a_list}
        best = None
        base = value(a_stats.values(), cats)
        for a, b in itertools.permutations(a_list, 2):
            if not (forge.works(ws, a[6]) and forge.works(ws, b[6])):
                continue
            r = forge.combine_armor(a, b)
            rest = [v for k, v in a_stats.items() if k not in (id(a), id(b))]
            gain = value(rest + [(r["str"], r["int"], r["dp"], r["max_dp"], r["category"])], cats) - base
            if gain > 0 and (best is None or gain > best[0]):
                second = [x for x in a_list if x is not a]
                best = (gain, 22, 1 + a_list.index(a), 1 + second.index(b),
                        "armour %d + %d -> %d (STR %d INT %d)" % (a[1], b[1], r["id"], r["str"], r["int"]))
        s_stats = {id(x): (x[3], x[4], x[6], x[7], 1) for x in shields}
        base = value(s_stats.values(), ((1, 1),))
        for a, b in itertools.permutations(shields, 2):
            if not (forge.works(ws, a[5]) and forge.works(ws, b[5])):
                continue
            r = forge.combine_shields(a, b)
            rest = [v for k, v in s_stats.items() if k not in (id(a), id(b))]
            gain = value(rest + [(r["str"], r["int"], r["dp"], r["max_dp"], 1)], ((1, 1),)) - base
            if gain > 0 and (best is None or gain > best[0]):
                second = [x for x in shields if x is not a]
                best = (gain, 21, 1 + shields.index(a), 1 + second.index(b),
                        "shield %d + %d -> %d (STR %d INT %d)" % (a[1], b[1], r["id"], r["str"], r["int"]))
        blade_plan = self.forge_blades(s, ws)
        if blade_plan is not None and (best is None or blade_plan[0] > best[0]):
            best = blade_plan
        return best

    def forge_blades(self, s, ws):
        """The blade combine (kind 20) or assembly (kind 10, SETUP >
        ASSEMBLE) that most raises the weapon set: per damage type (Blunt,
        Edged, Piercing) the best weapon's blade + grip STR, scaled by wear
        as gear_score. A combine counts only if a grip that fits the new
        blade is loose or comes free (combining an assembled blade takes its
        weapon apart, MENUC 168.c) and a weapon slot is left. Lists:
        combine as the armour one (all blades, bag order); assemble: row 0 =
        the slot, then the loose blades / loose grips in bag order. Same
        tuple as forge_plan, the gain in its units."""
        blades, grips, weapons = s.get("blades"), s.get("grips"), s.get("weapons")
        if not blades or grips is None or weapons is None or any(len(b) < 13 for b in blades):
            return None
        grip_of = {g[3]: g for g in grips if g[3]}

        # Blade + grip STR only, scaled by wear: the shield's STR (which
        # worn_weapon_swap adds to one-handed weapons for the weapon in
        # hand, 50/6 Wyvern) made any weapon of a missing damage type a big
        # gain here (44/0: a STR 16 Blunt blade combined into STR 8 ones) and
        # left a loose STR 22 great sword unassembled. Which one is held is
        # the swaps' choice.
        def eff(strength, dp, max_dp, category):
            loss = (max_dp - dp) * 100 // max_dp if max_dp else 100
            return strength * (400 - loss) * 1000

        def value(ws_):
            return sum(max([v for d, v in ws_ if d == dtype] or [0]) for dtype in (1, 2, 3))

        def fits(category, g):
            return (1 << category) & GRIP_FITS.get(g[2], 0)
        now = [(b[10], eff(b[5] + (grip_of[b[4]][4] if b[4] in grip_of else 0), b[11], b[8], b[2]))
               for b in blades if b[4]]
        base = value(now)
        loose_grips = [g for g in grips if not g[3]]
        loose_blades = [b for b in blades if not b[4]]
        best = None
        for b in loose_blades:  # assemble a loose blade as it is
            fit = [g for g in loose_grips if fits(b[2], g)]
            if not fit or len(weapons) >= 8:
                continue
            g = max(fit, key=lambda g: g[4])
            gain = value(now + [(b[10], eff(b[5] + g[4], b[11], b[8], b[2]))]) - base
            if gain > 0 and (best is None or gain > best[0]):
                best = (gain, 10, 1 + loose_blades.index(b), 1 + loose_grips.index(g),
                        "assemble blade %d (STR %d) on grip %d" % (b[1], b[5], g[1]))
        for a, b in itertools.permutations(blades, 2):
            if not (forge.works(ws, a[3]) and forge.works(ws, b[3])):
                continue
            r = forge.combine_blades(a, b)
            freed = [grip_of[x[4]] for x in (a, b) if x[4] in grip_of]
            fit = [g for g in loose_grips + freed if fits(r["category"], g)]
            if not fit or len(weapons) - len(freed) >= 8:
                continue
            g = max(fit, key=lambda g: g[4])
            rest = [(x[10], eff(x[5] + (grip_of[x[4]][4] if x[4] in grip_of else 0), x[11], x[8], x[2]))
                    for x in blades if x[4] and x is not a and x is not b]
            gain = value(rest + [(r["damage_type"], eff(r["str"] + g[4], r["dp"], r["max_dp"],
                                                        r["category"]))]) - base
            if gain > 0 and (best is None or gain > best[0]):
                second = [x for x in blades if x is not a]
                best = (gain, 20, 1 + blades.index(a), 1 + second.index(b),
                        "blade %d + %d -> %d (STR %d, %s)" % (
                            a[1], b[1], r["id"], r["str"],
                            {1: "Blunt", 2: "Edged", 3: "Piercing"}.get(r["damage_type"], "?")))
        return best

    def forge_step(self, s, frame):
        """In a workshop (after repair): runs forge_plan's combines one by
        one, Items > SETUP (21) > COMBINE (15) > kind (21 shield, 22 armour)
        > the combine screen: Circle opens slot 1's list, Down x rowA,
        Circle, the same for slot 2, Start, Circle on YES (exp/combine.py,
        port = PCSX-Redux). Then re-equips. None when idle."""
        if self.forge_job is None:
            room = tuple(s.get("room") or ())
            if (not s.get("workshop") or room in self.forged_in or self.repair_job is not None
                    or s.get("ui") != UI_FREE or "pos" not in s or s.get("delay", 1) != 0
                    or self.hostile(s, frame) or self.equip_job is not None):
                return None
            if self.remove_due(s):
                # The workshop's container first: blades stored there may
                # pair with the bag's (Bronze + Iron of one type = Hagane).
                self.nav.chests_done -= {(room, c[5]) for c in self.nav.rooms[room].chests
                                         if len(c) > 5}
                return None
            plan = self.forge_plan(s)
            if plan is None or self.forge_count >= FORGE_MAX:
                self.forged_in.add(room)
                if self.forge_count:
                    self.equip_wanted = True  # put the new pieces on
                    self.log(frame, "forging done: %d combines" % self.forge_count)
                self.forge_count = 0
                return None
            gain, kind, row_a, row_b, text = plan
            self.forge_count += 1
            steps = ([("items", 21), ("setup", 10)] if kind == 10
                     else [("items", 21), ("setup", 15), ("kind", kind)])
            self.forge_job = {"plan": steps, "k": 0,
                              "start": None, "press": frame, "screen": None, "t0": frame,
                              "rows": (row_a, row_b), "bag": BAG_KEYS[kind], "before": s.get(BAG_KEYS[kind])}
            self.log(frame, "forging: %s" % text)
        job = self.forge_job
        if frame - job["t0"] > ROOM_TIMEOUT * 2:
            job["screen"], job["script"], job["end"] = -10 ** 9, [], 0  # stuck: back out
        if job["start"] is None:
            there = self.command_row(s, frame, "items")
            if there is not True:
                return there
            job["start"] = job["press"] = frame
            return buttons("circle")
        rows = {r[0]: r[2] for r in s.get("rows") or []}
        if job["screen"] is None:
            if frame - job["press"] < ROOM_STEP:
                return 0
            if job["k"] < len(job["plan"]):
                _, item = job["plan"][job["k"]]
                if item not in rows:
                    return 0
                job["press"] = frame
                if rows[item]:
                    job["k"] += 1
                    return buttons("circle")
                lit = [r for r in rows if rows[r] and abs(r - item) <= 7 and r != 31]
                return buttons("down" if not lit or lit[0] < item else "up")
            if rows.get(11):  # the combine screen, slot 1 lit
                job["screen"] = frame
                out, at = [], 40
                for row in job["rows"]:
                    out.append((at, "circle")); at += 50
                    for _ in range(row):
                        out.append((at, "down")); at += FORGE_STEP
                    at += 10
                    out.append((at, "circle")); at += 70
                out += [(at, "start"), (at + 80, "circle")]
                job["script"], job["end"] = out, at + 380
            return 0
        t = frame - job["screen"]
        for at, b in job["script"]:
            if at <= t < at + 3:
                return buttons(b)
        if t <= job["end"]:
            return 0
        if s.get("ui") != UI_FREE:
            if s.get("menu") == MENU_NAME_ENTRY:
                # An assembled weapon goes to the name entry (MENU8 21A0.c):
                # Start leaves the letters (state 2 -> 1), Start again asks
                # to confirm the offered name, Circle on YES keeps it (the
                # state's rows are not updated there: a fixed sequence).
                if frame % 60:
                    return 0
                k = job.setdefault("name_k", 0)
                job["name_k"] += 1
                return buttons(("start", "start", "circle")[k % 3])
            return buttons("cross") if frame % 30 == 0 else 0
        after = s.get(job["bag"])
        self.log(frame, "forged: %s" % ("bag changed" if after != job["before"] else "NOTHING changed"))
        if after == job["before"]:
            self.forge_count = FORGE_MAX  # do not loop on a failing combine
        self.forge_job = None
        return 0

    def gear_slots(self, s):
        """Equip jobs from the state's "armor" and "shields" (bag order):
        per slot, the unworn item of the slot's category with the best
        gear_score, when it beats the one worn. MENU3 16C.c lists
        row 0 = worn, then the unworn ones of that category in bag order,
        so the pick is 1 + its place among them. None without the lists."""
        armor, shields = s.get("armor"), s.get("shields")
        if armor is None or shields is None:
            return None
        slots = []
        swap = self.worn_weapon_swap(s)
        if swap is not None:
            slots.append(swap)
        worn = [x for x in shields if x[2]]
        free = [x for x in shields if not x[2]]
        # A shield takes a two-handed weapon off (MENU3 16C.c; 2D10.c
        # vs_mainMenu_weaponHands): none with one in hand, or one coming.
        hands = [w[1] for w in s.get("weapons") or [] if w[3]]
        if swap is not None:
            hands = [next((w[1] for w in s.get("weapons") or [] if w[0] == swap[5]), 0)]
        if free and not any(c in TWO_HANDED for c in hands):
            def score(x):
                return gear_score(x[3], x[4], x[6], x[7])
            best = max(free, key=score)
            if not worn or score(best) > score(worn[0]):
                index = best[0]
                slots.append(("shield %d" % best[1], 1, lambda e: True,
                              lambda e, index=index: any(x[0] == index and x[2] for x in self.cur.get("shields") or []),
                              1 + free.index(best)))
        for row, part, cat, name in GEAR_ROWS:
            worn = [x for x in armor if x[3] == part]
            free = [x for x in armor if x[3] == 0 and x[2] == cat]
            if not free:
                continue
            def score(x):
                return gear_score(x[4], x[5], x[7], x[8])
            best = max(free, key=score)
            if worn and score(best) <= score(worn[0]):
                continue
            index = best[0]
            slots.append(("%s %d" % (name, best[1]), row, lambda e: True,
                          lambda e, index=index, part=part: any(x[0] == index and x[3] == part
                                                                for x in self.cur.get("armor") or []),
                          1 + free.index(best)))
        return slots

    def rest(self, s, frame):
        """--rest-risk N: free, no enemy around, RISK above N: stand still
        until it falls (about 10 per 300 frames). Damage taken grows with
        RISK: the 50/6 Wyvern's Fire Breath (effect 95) did 321-356 at RISK
        36-45, on the PS1 as in the port, more than Ashley's 260 HP."""
        if s.get("ui") != UI_FREE or "risk" not in s:
            self.resting = None
            return None
        # Without --rest-risk, only the weak rest below (real1: never
        # rested, the first flee was never cleared and the next fight with
        # no Heal left was fought to the death).
        rest_risk = self.rest_risk if self.rest_risk is not None else 1 << 30
        mp, hp = s.get("mp") or [0, 0], s.get("hp") or [0, 1]
        ids = {i[0] for i in s.get("items") or []}
        # No HP item left: MP (Heal, 6 a cast) and HP come back while he
        # stands still, ~1 MP per 90 frames. 50/14: in at MP 11 with no
        # cure against 3 enemies, Ashley died.
        weak = (not ids & set(CURE_ITEMS) and "risk" in s
                and (mp[0] < min(mp[1], REST_MP) or hp[0] < hp[1] * REST_HP))
        # Next to a boss not beaten yet: full MP and HP first (40/24: in
        # at MP 36 of 54, no item, Degenerate and Heal ran dry; the doors
        # stay shut until the bosses fall).
        # HP to the boss fight's heal mark only: HP does not come back by
        # itself, the Heals stop short of the top (im11: 23/1 next to 24/9's
        # Lich Lord, HP 945-950 of 999, rested for 100000 frames).
        weak = weak or ("risk" in s and self.nav.next_to_boss(tuple(s.get("room") or ()))
                        and (mp[0] < mp[1] or hp[0] < hp[1] * HEAL_BOSS_BELOW))
        # Not in the middle of breaking a crate for a plan, below
        # BREAK_REST_RISK (55/5 The Pear: each strike raised RISK 2, the
        # rest came before the crate broke, 48000 frames of strike-rest).
        plan = self.nav.plan
        breaking = (plan is not None and plan.get("phase") == "break"
                    and s["risk"] < BREAK_REST_RISK and not weak)
        if ((s["risk"] <= rest_risk and not weak) or breaking or self.hostile(s, frame) or s.get("carrying")
                or tuple(s.get("room") or ()) in self.left_rooms  # still attacked there
                # Nor with an enemy alive that the fight ignores (40/13: a
                # Fire Elemental "out of reach" cast at Ashley while he rested).
                or any(e[1] > 0 for e in s.get("enemies") or [])):
            if self.resting is not None:
                self.log(frame, "rested: RISK %d" % s["risk"])
                if self.flee is not None and not weak:
                    # Rested after fleeing: the old goal again, and that
                    # room's enemies may be fought.
                    fled, self.nav.goal_room, self.nav.goal_rooms = self.flee
                    self.flee = None
                    self.left_rooms.discard(fled)
                    self.nav.fights_skip.discard(fled)
            self.resting = None
            return None
        if self.resting is None:
            self.resting = frame
            self.log(frame, "resting: RISK %d > %d" % (s["risk"], self.rest_risk) if not weak
                     else "resting: no HP item, MP %d HP %d" % (mp[0], hp[0]))
        return 0

    def time_challenge(self, s, frame):
        """Entering a TIME_CHALLENGES room from elsewhere: walk straight to
        its target room (no fights, rests or menus) until there or
        RUSH_FRAMES."""
        room = tuple(s.get("room") or ())
        came_from = self.rush_room
        entered = room != came_from and came_from is not None
        self.rush_room = room
        if (self.rush is None and entered and room in TIME_CHALLENGES
                and TIME_CHALLENGES[room][0] in (None, came_from)):
            target = TIME_CHALLENGES[room][1]
            self.rush = (target, frame, self.nav.goal_room)
            self.nav.goal_room = target
            self.nav.goal, self.nav.path = None, []
            for r in self.nav.rooms.values():
                r.failed_doors.clear()  # the late door "was locked"
            self.log(frame, "time challenge: rushing to zone %d room %d" % target)
        if self.rush is not None:
            target, start, before = self.rush
            if room == target or frame - start > RUSH_FRAMES:
                self.log(frame, "time challenge: %s after %d frames" % (
                    "made it" if room == target else "too late", frame - start))
                self.nav.goal_room = before
                self.nav.goal, self.nav.path = None, []
                self.rush = None

    def make_room(self, s, frame):
        """With fewer than ROOM_FREE_SLOTS weapon slots free (8/8: Tircolas
        Flow's weapons were left behind), disassemble the last weapon whose category another one
        has: main menu > Items > SETUP > DISASSEMBLE > Weapons > the list >
        YES (MENUC 168.c). Blade and grip go to their own bags. Menu items
        are followed by their highlight: Items 20/21 (Equip/SETUP), SETUP
        10-15 (DISASSEMBLE 12), Weapons/Shields 20/21, the list 10+row (it
        remembers its cursor: never count Downs), YES 29 / NO 30. Returns
        the buttons to hold, or None when idle."""
        w = s.get("weapons")
        if self.room_job is None:
            if self.room_done or w is None or len(w) <= 8 - ROOM_FREE_SLOTS or s.get("ui") != UI_FREE or "pos" not in s:
                return None
            if self.hostile(s, frame) or s.get("carrying") or self.nav.wants_weapon():
                return None
            room = self.nav.rooms.get(tuple(s.get("room") or ()))
            if room is not None and (room.objects or room.traps):
                return None  # not in a puzzle room (15/8: crates, the torrent)
            cats = [x[1] for x in w]
            spare = [i for i, x in enumerate(w) if not x[3] and cats.count(x[1]) > 1]
            if not spare:
                self.room_done = True
                return None
            i = spare[-1]
            # (step, item to highlight then Circle, or None: fixed presses)
            plan = [("items", 21), ("setup", 12), ("kind", 20), ("list", 10 + i), ("yes", 29)]
            self.room_job = {"plan": plan, "k": 0, "start": None, "list": i, "before": len(w),
                             "t0": frame, "press": None, "name": x_name(w[i])}
            self.log(frame, "weapon bag %d/8: disassembling weapon %d (%s)" % (len(w), i, self.room_job["name"]))
        job = self.room_job
        if frame - job["t0"] > ROOM_TIMEOUT or (w is not None and len(w) < job["before"]):
            ok = w is not None and len(w) < job["before"]
            if s.get("ui") != UI_FREE:
                return buttons("cross") if frame % 30 == 0 else 0  # back to the field
            self.log(frame, "weapon %s: %s" % (job["name"], "disassembled" if ok else
                                               "disassembling failed"))
            self.room_job = None
            self.room_done = not ok  # one try only when it fails
            return 0
        if job["start"] is None:
            there = self.command_row(s, frame, "items")
            if there is not True:
                return there
            job["start"] = frame
            job["press"] = frame
            return buttons("circle")  # into Items
        if frame - job["press"] < ROOM_STEP:
            return 0
        rows = {r[0]: r[2] for r in s.get("rows") or []}
        if job["k"] < len(job["plan"]):
            _, item = job["plan"][job["k"]]
            if item not in rows:
                return 0  # sliding in
            job["press"] = frame
            if rows[item]:
                job["k"] += 1
                return buttons("circle")
            lit = [r for r in rows if rows[r] and abs(r - item) <= 7 and r != 31]
            return buttons("down" if not lit or lit[0] < item else "up")
        return 0  # YES pressed: wait for the bag to shrink

    def misc_room(self, s, frame):
        """With MISC_FREE_AT kinds of misc item or more, discard a grimoire
        whose spell is known (grimoire_known): COMMAND > ITEMS, Left to the MISC tab
        (MENU3; the tab bar starts on OPTIONS: EQUIP/SETUP), the item's row
        (misc_list: cursor row, ids in list order), Circle twice (the first
        picks it up to move it, the second on the same row opens USE 32 /
        DISCARD 33 / DISCARD ALL 34 / SORT 35), DISCARD ALL, then YES 32
        (the cursor starts on NO 33). Returns the buttons, or None."""
        items = s.get("items") or []
        ids = [i for i, _ in items]
        job = self.misc_job
        if job is None:
            if len(items) < MISC_FREE_AT or s.get("ui") != UI_FREE or "pos" not in s:
                return None
            if self.hostile(s, frame) or s.get("carrying") or self.nav.plan is not None:
                return None
            r = self.nav.rooms.get(tuple(s.get("room") or ()))
            if r is not None and 0 < r.recipe_step < len(self.nav.recipe_steps(r.key or (), r)):
                return None  # (48/21: between the two Faerie Wing jumps)
            learned = set(s.get("learned") or [])
            spare = [i for i in ids if (grimoire_known(i, learned) or i in self.boost_given_up)
                     and i not in self.misc_failed and i not in self.misc_targeted]
            use = False
            if not spare:
                # Nothing known to spare: read a grimoire (im4, god track:
                # heal() returns early with --qa-hp, so none was ever read;
                # the bag filled, 56/10's chest held the Marigold Sigil,
                # which the game will not leave behind: "You cannot discard
                # Marigold Sigil", END and back for 100000+ frames).
                spare = [i for i in ids if i in GRIMOIRES and i not in self.misc_failed
                         and i not in self.misc_targeted]
                use = True
            if not spare:
                return None
            job = self.misc_job = {"item": spare[0], "t0": frame, "press": frame, "phase": "open",
                                   "use": use}
            self.log(frame, "misc bag %d/64: %s item %d" % (
                len(items), "reading the grimoire" if use else "discarding (a grimoire already known)",
                spare[0]))
        item = job["item"]
        if item not in ids or frame - job["t0"] > MISC_TIMEOUT:
            if s.get("ui") != UI_FREE:
                if any(r[0] == 22 and len(r) > 3 and r[3] < 300 for r in s.get("rows") or []):
                    # The tab is remembered: back to OPTIONS first (Right),
                    # or equip and make_room find no EQUIP/SETUP there (equip
                    # stuck for 2400 frames).
                    return buttons("right") if frame % 30 == 0 else 0
                return buttons("cross") if frame % 30 == 0 else 0  # back to the field
            ok = item not in ids
            if not ok:
                # Given up after MISC_TRIES (grimoire 393 timed out once a run,
                # its read cut short by a fight's menus; one try left it in
                # the bag for good).
                self.misc_tries[item] = self.misc_tries.get(item, 0) + 1
                if self.misc_tries[item] >= MISC_TRIES:
                    self.misc_failed.add(item)
            self.log(frame, "item %d: %s" % (item, ("read" if job.get("use") else "discarded")
                                             if ok else "failed"))
            self.misc_job = None
            return 0
        if job["phase"] == "open":
            there = self.command_row(s, frame, "items")
            if there is not True:
                return there
            job["phase"], job["press"] = "tab", frame
            return buttons("circle")
        if frame - job["press"] < STORE_STEP:
            return 0
        # (On screen only: a closed list's rows stay listed, parked at x 320.)
        rows = {r[0]: r[2] for r in s.get("rows") or [] if len(r) < 4 or r[3] < 300}
        def press(b, phase=None):
            job["press"] = frame
            if phase:
                job["phase"] = phase
            return buttons(b)
        ph = job["phase"]
        ml = s.get("misc_list")
        if ph == "tab":
            # The MISC list shows rows 20-27; OPTIONS only 20-21 (EQUIP,
            # SETUP), with a misc_list too (its cursor there).
            if ml is not None and 22 in rows:
                # Let the list settle: it remembers its tab and cursor, and
                # a Circle while it slides in is lost (then the second one
                # only picked the item up: no actions).
                job["phase"], job["press"] = "row", frame + 30
                return 0
            return press("left") if 31 in rows and 21 in rows else 0
        if ph == "close":
            # Out to the field (kept: done), else the ITEMS menu afresh.
            if s.get("ui") == UI_FREE:
                if job.get("keep"):
                    self.misc_job = None
                    return 0
                job["phase"] = "open"
                return 0
            return press("cross")
        if ph == "aimed":
            # Cast at the target: the grimoire goes when the spell plays.
            return press("circle") if s.get("ui") not in (UI_FREE, UI_TARGET, None) else 0
        if ph == "row":
            if ml is None:
                return 0
            row, order = ml
            if item not in order:
                return 0
            target = order.index(item)
            if row != target:
                down = (target - row) % len(order)
                return press("down" if down <= len(order) - down else "up")
            return press("circle", "pick")
        if ph == "pick":
            return press("circle", "action")         # the same row: the actions
        if ph == "action":
            if 34 not in rows:
                return 0
            if job.get("use"):
                if not rows.get(32):
                    return press("up")
                return press("circle", "used")       # USE
            if not rows[34]:
                return press("down")
            return press("circle", "confirm")        # DISCARD ALL
        if ph == "used":
            if 34 in rows:
                # The actions again, the item still there: read already
                # (the game keeps a grimoire whose spell is known): discard.
                job["use"], job["phase"] = False, "action"
                return 0
            if s.get("ui") == UI_TARGET and job.get("use"):
                # Reading a grimoire casts its spell once: a targeted one
                # opens the sphere (446 Grimoire Clef, Unlock: a chest bound
                # by magic; attack spells: an enemy). Read to free the bag,
                # an attack one is discarded (as before: the bag space is
                # what is needed; fin-pc kept 24 of them, 15000 frames, the
                # bag still full). Clef is kept (discarded, it took Unlock
                # away for good: no other source) and read at such a chest.
                sphere = s.get("sphere") or [0, [], 255]
                sel = sphere[2] if len(sphere) > 2 else sphere[0]
                want = job.get("target")
                if want is None and item != GRIMOIRE_CLEF:
                    self.log(frame, "item %d opens the target sphere: discarding it" % item)
                    job["use"], job["phase"], job["t0"] = False, "close", frame
                    return press("cross")
                if want is None or (sel != 255 and not any(e[0] == want for e in sphere[1])):
                    self.log(frame, "item %d opens the target sphere%s: kept for a target" % (
                        item, "" if want is None else " without its target %d (%s)" % (want, sphere[1])))
                    self.misc_targeted.add(item)
                    job["phase"], job["keep"] = "close", True
                    return press("cross")
                if sel == 255 or sel >= len(sphere[1]):
                    return 0  # the list still opening
                if sphere[1][sel][0] != want:
                    return press("down")
                job["aimed"] = frame
                return press("circle", "aimed")
            # A message or a Yes/No may follow: Circle through it.
            return press("circle") if s.get("ui") != UI_FREE else 0
        if ph == "confirm":
            if 32 in rows and 33 in rows and 34 not in rows:
                if not rows[32]:
                    return press("up")
                return press("circle", "done")       # YES
            return 0
        return 0                                     # wait for the item to go

    def command_row(self, s, frame, row):
        """Opens the COMMAND menu and puts its cursor on `row` ("items" or
        "abilities"). The menu remembers its cursor between openings; its
        rows are menu items 2-9 (bot_state.c rows), 8 once Battle Abilities
        (first) is there, else 7 (items 3-9) with Items first. Returns True
        once the cursor is there, else the buttons to hold."""
        rows = [r for r in s.get("rows") or [] if 2 <= r[0] <= 9]
        if s.get("ui") != UI_MENU or s.get("menu") != 0 or not rows:
            if s.get("ui") == UI_FREE:
                return buttons("triangle") if frame % MENU_TAP < 3 else 0
            return 0
        ids = sorted(r[0] for r in rows)
        cursor = [ids.index(r[0]) for r in rows if r[2]]
        if not cursor:
            if any(r[2] and r[0] < 2 for r in s.get("rows") or []):
                # On item 1, above the rows counted here (just after loading
                # a card): move down into them.
                return buttons("down") if frame % MENU_TAP < 3 else 0
            return 0  # still sliding in
        want = 0 if row == "abilities" else len(rows) - 7
        if cursor[0] == want:
            return True
        return buttons("down" if want > cursor[0] else "up") if frame % MENU_TAP < 3 else 0

    def next_to_chest(self, s):
        """A chest (or container) on a tile next to Ashley's."""
        room = self.nav.rooms.get(tuple(s.get("room") or ()))
        if room is None or "pos" not in s:
            return False
        x, z = self.nav.tile_of(s["pos"])
        return any(abs(c[0] - x) <= 1 and abs(c[1] - z) <= 1 for c in room.chests)

    def imp_wait(self, s, frame):
        """IMP_WAIT room, its crate still there and no crossbow to shoot it:
        stand still and let the enemies break it (guide, 51/4 Bandits'
        Hollow: "the Imps will attack and destroy it if they consider it to
        be in their way"; ngp6: killed at once, the crate stayed, shut in)."""
        room = tuple(s.get("room") or ())
        if room not in IMP_WAIT:
            return False
        tile, limit = IMP_WAIT[room]
        r = self.nav.rooms.get(room)
        if (r is None or tile not in r.objects
                or any(w[1] == CROSSBOW for w in s.get("weapons") or [])):
            return False
        start = self.imp_wait_start.setdefault(room, frame)
        if frame - start == 0:
            self.log(frame, "waiting for the enemies to break the crate on %s (no crossbow)" % (tile,))
        return frame - start < limit

    def hostile(self, s, frame):
        """Enemies to fight (none in a room given up, FIGHT_GIVE_UP): alive, placed, not a lever, not ignored as out
        of reach, and not a story actor (999 max HP and not hurting Ashley:
        after the Minotaur one stands on 9/17's save point)."""
        room = tuple(s.get("room") or ())
        if room in self.left_rooms or self.imp_wait(s, frame):
            return []
        ax, ay, az = s.get("pos", (0, 0, 0))

        def near(e):
            # Ignored because no safe way leads to it, but in striking range:
            # attack from here (15/8: a caster on the cloudstone's landing
            # tile hit Ashley on every ride and knocked him into the torrent).
            return math.dist((ax, ay, az), (e[3], e[4], e[5])) <= self.reach
        return [e for e in s.get("enemies", []) if e[1] > 0 and e[3] is not None
                and e[6] != ROLE_LEVER and not e[6] & HIDDEN_ROLE
                and (self.ignored.get(e[0], -1) < frame or near(e))
                and ((room, e[0]) not in self.pit_ignored or near(e))
                and not (e[2] >= STORY_HP and frame - self.last_hurt > HURT_RECENT)]

    def chain(self, s, frame):
        """Chain abilities: after a hit, a mapped button (Circle, Triangle,
        Square = chain_map[0..2]) counts when pressed while the ability timer
        is past the target window by at most a margin (146C.c
        resolveBattleAbilityTiming; the game compares the timer value the state showed,
        so press when it reads window+2..window+4), and never the same button
        twice in a row: alternate the mapped ones. While the window is open,
        no other presses (an attack press would count as a failed input)."""
        c = s.get("chain")
        if c and len(c) > 7 and c[7] == ACTION_SPELL and 0 < c[6] < 16 \
                and c[6] not in self.casters:
            self.casters.add(c[6])
            self.log(frame, "enemy in slot %d casts spells: target it first" % c[6])
        if c and c[4] == 2 and not self.defended:
            self.stats["defenses"] += 1
        self.defended = bool(c and c[4] == 2)
        if c and c[0] > self.chain_hits and not (len(c) > 6 and c[6]):
            self.stats["chain_links"] += c[0] - self.chain_hits
        self.chain_hits = c[0] if c else 0
        if not c or not c[2] or c[3]:
            return None
        defend = len(c) > 6 and c[6] != 0
        if defend and (s.get("risk") or 0) >= DEFENSE_RISK_MAX:
            return None
        if defend:
            # A defense window (an enemy hit on Ashley): one press of the
            # button of the preferred mapped defense ability.
            dmap = s.get("defense_map") or [0, 0, 0]
            prefer = DEFENSE_PREFER_SPELL if len(c) > 7 and c[7] == ACTION_SPELL else DEFENSE_PREFER
            mapped = [dmap.index(a) for a in prefer if a in dmap[:3]][:1]
        elif (s.get("risk") or 0) >= CHAIN_RISK_MAX and self.dodges(s):
            return None
        else:
            mapped = [i for i in range(3) if (s.get("chain_map") or [0, 0, 0])[i]]
        if not mapped:
            return None
        if c[2] + CHAIN_EARLIEST <= c[1] <= c[2] + CHAIN_LATEST:
            if c[1] == c[2] + CHAIN_EARLIEST:
                self.stats["defense_inputs" if defend else "chain_inputs"] += 1
            button = CHAIN_BUTTONS[mapped[c[0] % len(mapped)]]
            return buttons(button)
        if c[1] <= c[2] + CHAIN_QUIET:
            return 0
        return None

    def dodges(self, s):
        """The fight's target is more agile than Ashley (state evasion
        [slot, agility, ...], slot 0 = Ashley): RISK lowers his agility in
        the hit roll, so such enemies dodge chains at high RISK (50/19
        goblins, 106-116 against 103). Slower ones (the Wyvern, 102) keep
        taking them: uncapped, it died in 2939 frames, capped it healed
        through 90000. Unknown counts as agile."""
        ev = {e[0]: e[1] for e in s.get("evasion") or [] if len(e) > 1}
        if s.get("frame", 0) - max(self.fight_start, self.last_kill) > CHAIN_UNCAP_AFTER:
            return False
        foe = next((e for e in s.get("enemies") or [] if e[0] == self.fight_target), None)
        if sum(1 for e in s.get("enemies") or [] if e[1] > 0) > 1:
            # Others still to fight: the RISK stays for them (48/5: one chain
            # on a Zombie Mage took RISK 16 -> 60; the Ghast then showed 25%
            # and hit for 80-150, and Ashley healed until he died). Bosses
            # too (40/24: a 14-link chain took RISK 13 -> 100, then Grissom
            # and the Dark Crusader showed 0% and the bot gave the fight up).
            return True
        if foe is not None and foe[2] >= SHIELD_FOE_HP:
            return False  # a lone boss: chains are the damage (50/17 Fire Elemental, agility 108)
        return (self.fight_target is None or self.fight_target not in ev or 0 not in ev
                or ev[self.fight_target] > ev[0])

    def map_abilities(self, s, frame):
        """Once chain or defense abilities are learned and none of that kind
        is on a button: map them through Battle Abilities > Chain / Defense
        Abilities, the n-th ability of the list on Circle, Triangle, Square.
        Every menu level remembers its cursor, so each step first moves the
        cursor (menu_cursor) and only then presses."""
        learned = set(s.get("learned") or [])
        if self.map_job is None:
            if (s.get("ui") != UI_FREE or "pos" not in s or s.get("drawn")
                    or s.get("carrying") or self.nav.wants_weapon() or self.hostile(s, frame)):
                return None
            for kind, (ids, key) in enumerate(((CHAIN_IDS, "chain_map"), (DEFENSE_IDS, "defense_map"))):
                have = sorted(a for a in ids if a in learned)
                prefer = (CHAIN_PREFER, DEFENSE_PREFER)[kind]
                want = ([a for a in prefer if a in learned] + [a for a in have if a not in prefer])[:3]
                current = s.get(key)
                if have and current is not None and set(current[:3]) - {0} != set(want) \
                        and self.map_tries[kind] < MAP_TRIES:
                    break
            else:
                return None
            # COMMAND: Battle Abilities, then Chain (row 10) or Defense (row
            # 11), then on list row n (rows 20-) the button that maps it.
            steps = [("cursor", 2, 9, 0), ("press", "circle"), ("cursor", 10, 11, kind),
                     ("press", "circle")]
            # The list shows the learned abilities in id order.
            for n, a in enumerate(want):
                if current[n] == a:
                    continue  # pressing it again takes it off the button
                steps += [("cursor", 20, 29, have.index(a)), ("press", CHAIN_BUTTONS[n])]
            self.map_job = [kind, key, steps, 0, frame]
            self.map_tries[kind] += 1
            self.log(frame, "mapping %s abilities %s" % (("chain", "defense")[kind], want))
        kind, key, steps, k, since = self.map_job
        if frame - since > MAP_STEP_TIMEOUT:
            k = len(steps)  # stuck: back out and check
        if k < len(steps):
            step = steps[k]
            if step[0] == "cursor":
                if step[1] == 2:
                    there = self.command_row(s, frame, "abilities")
                else:
                    there = self.menu_cursor(s, frame, step[1], step[2], step[3])
                if there is not True:
                    return there
                self.map_job[3:] = [k + 1, frame]
                return 0
            if frame - since < MENU_SETTLE:
                return 0
            self.map_job[3:] = [k + 1, frame]
            return buttons(step[1])
        self.map_job[3] = len(steps)
        if s.get("ui") != UI_FREE:
            return buttons("cross") if frame % MENU_TAP < 3 else 0
        self.map_job = None
        mapped = s.get(key)
        what = ("chain", "defense")[kind]
        if mapped and any(mapped[:3]):
            self.log(frame, "%s abilities mapped: %s" % (what, mapped))
        else:
            self.log(frame, "%s abilities not mapped (try %d)" % (what, self.map_tries[kind]))
        return 0

    def menu_cursor(self, s, frame, lo, hi, want):
        """Moves the cursor of the menu level whose rows are menu items
        lo..hi (bot_state.c rows) to its want-th row. True once there, else
        the buttons to hold (0 while the level is not on screen yet)."""
        rows = [r for r in s.get("rows") or [] if lo <= r[0] <= hi]
        ids = sorted(r[0] for r in rows)
        cursor = [ids.index(r[0]) for r in rows if r[2]]
        first = s.get("ability_first") if lo == 20 else None
        if first is not None and cursor:
            # Not on the frames the list is being set up (the scroll is
            # stale then: an Up from "row 13" wrapped to the last ability).
            seen = (first, tuple(ids), cursor[0])
            if seen != self.list_seen[0]:
                self.list_seen = (seen, frame)
            if frame - self.list_seen[1] < LIST_SETTLE:
                return 0
            # The ability list shows 8 rows and scrolls: the logical row
            # (with all 14 chain abilities, want 7+ was off screen).
            cursor = [cursor[0] + first]
        elif not cursor or want >= len(ids):
            return 0
        if cursor[0] == want:
            return True
        return buttons("down" if want > cursor[0] else "up") if frame % MENU_TAP < 3 else 0

    def clear_save(self, s, frame):
        """After the credits: the clear-data save (the title's file list,
        memcard.h). As for an in-game save: Circle (slot 1, file 1), then a
        file already there asks "Overwrite?" with the cursor on NO, so Up
        and Circle alternate. Pressing Circle alone answered NO for 40000
        frames (t271)."""
        card = self.card_bytes()
        if self.clear_before is None:
            self.clear_before, self.clear_changed = card or b"", None
        elif (self.save_card or self.read_card) and card not in (None, self.clear_before):
            # Written over many frames: done once the card stays the same
            # (stopping at the first change left a "Corrupted file").
            self.clear_before, self.clear_changed = card, frame
            return 0
        if self.clear_changed is not None:
            if frame - self.clear_changed > CLEAR_SETTLE:
                self.log(frame, "clear data saved on the card")
                self.stop_reason = "clear data saved"
            return 0
        # The prompt opens later on the PS1: there, each Up came before it and
        # Circle answered NO for 15000 frames (fin-emu3); slower presses.
        if frame % (SAVE_STEP * (3 if self.read_card else 1)):
            return 0
        self.clear_presses += 1
        if self.clear_presses > 3 and self.clear_presses % 2 == 0:
            return buttons("up")
        return buttons("circle")

    def card_bytes(self):
        if not (self.save_card or self.read_card):
            return None
        try:
            with open(self.save_card or self.read_card, "rb") as f:
                return f.read()
        except OSError:
            return None

    def room_jobs_due(self, s):
        """A workshop not used yet, or a --save-every save due here: stay
        (after loading on 42/0's save point, the walk-on after the load
        took Ashley out before the repair, the forge and the save)."""
        room = tuple(s.get("room") or ())
        if s.get("workshop") and room not in self.forged_in:
            return True
        return (self.save_card is not None and self.save_every is not None
                and room not in self.saved_rooms
                and (s.get("save_point") or room in self.save_tiles))

    def risk_blocks_hits(self, s):
        """RISK that Vera items can bring down and that stops the hits: an
        untouchable enemy at 60+, or 80+ in any fight (14/0: RISK 100 -> 67
        over 9000 frames, 0-16% hit chance, 9 Vera Roots unused, died)."""
        risk = s.get("risk") or 0
        return ((bool(self.untouchable) and risk >= UNTOUCH_RISK_DROP + 20 or risk >= RISK_FIGHT_MAX)
                and any(it[0] in RISK_ITEMS for it in s.get("items") or []))

    def teleport(self, s, frame):
        """The navigator's teleport_want: on this room's save point, COMMAND
        (Triangle) -> Magic (row 0) -> Teleport (row 14, there once the story
        flag is set) -> the save point's row of the list (MENU0 15AC.c: the
        save points with a state, in id order; cursor = misc_list[0]) ->
        Circle. Buttons to hold, or None when not teleporting."""
        nav = self.nav
        want, room = nav.teleport_want, tuple(s.get("room") or ())
        if want is None:
            self.tp_job = None
            return None
        if self.tp_job is None:
            if room == nav.save_room_of(want):
                # There on foot (39/0: the walk to a room with a save point
                # ended in the target's; picking it did nothing).
                self.log(frame, "in the room of save point %d: no teleport" % want)
                nav.teleport_want = None
                return None
            if s.get("ui") != UI_FREE or self.hostile(s, frame) or "pos" not in s:
                return None
            if not (room in self.save_tiles or any(tuple(p[2:]) == room for p in nav.save_points)):
                return None  # (the navigator walks to a room with one)
            if not (s.get("save_point") and s.get("delay") == 0):
                pad = self.seek_save_point(s, frame)
                if pad is None and room in nav.save_out_of_reach:
                    # (Beyond pits: the navigator walks to another room
                    # with one; shut in with no door in reach, a pit first.)
                    r = nav.rooms.get(room)
                    if r is not None:
                        return nav.drop_in_pit(s, frame, r, nav.tile_of(s["pos"]))
                return pad
            self.tp_job = [frame, room, 0, frame]
            self.log(frame, "teleport: menu on save point %d toward %d" % (s["save_point"], want))
        start, room0, phase, since = self.tp_job
        if room != room0:
            self.log(frame, "teleported to zone %d room %d (save point %d)" % (room + (want,)))
            nav.teleport_want, self.tp_job = None, None
            return None
        if frame - start > TELEPORT_TIMEOUT:
            self.log(frame, "teleport to save point %d failed (phase %d)" % (want, phase))
            nav.teleport_failed.add(want)
            nav.teleport_want, self.tp_job = None, None
            # Out of the menus until free control (ngp2, New Game+ 9/17: one
            # Cross frame left the Magic menu open for 2900000 frames).
            self.backing_out = HEAL_BACK_OUT * 10
            return buttons("cross")
        ids = {r[0] for r in s.get("rows") or []}
        tap = frame % MENU_TAP < 3
        if phase == 0:  # COMMAND
            if ids and max(ids) <= 9:
                self.tp_job[2:] = [1, None]
                return 0
            return buttons("triangle") if frame - since < 3 else 0
        if phase == 1:  # Magic, row 0
            if 10 in ids and self.tp_job[3] is None:
                self.tp_job[3] = frame  # (its rows come one a frame)
            if 10 in ids and frame - self.tp_job[3] > 30:
                if 14 not in ids:
                    self.log(frame, "teleport: no Teleport row in Magic (not unlocked)")
                    nav.teleport_failed.add(want)
                    self.tp_job[0] = frame - TELEPORT_TIMEOUT  # back out
                    return 0
                self.tp_job[2:] = [2, frame]
                return 0
            if 10 in ids:
                return 0
            there = self.menu_cursor(s, frame, 0, 9, 0)
            return (buttons("circle") if tap else 0) if there is True else there
        if phase == 2:  # Teleport, row 14
            if any(i >= 20 for i in ids):
                self.tp_job[2:] = [3, frame]
                return 0
            there = self.menu_cursor(s, frame, 10, 14, 4)
            return (buttons("circle") if tap else 0) if there is True else there
        if phase == 3:  # the list
            order = [p[0] for p in nav.save_points if p[1]]
            ml = s.get("misc_list")
            if want not in order or not ml:
                return 0
            row, cur = order.index(want), ml[0]
            if cur != row:
                self.tp_job[3] = frame
                return buttons("down" if row > cur else "up") if tap else 0
            if frame - since > 10:
                self.tp_job[2:] = [4, frame]
                return buttons("circle")
            return 0
        return 0  # phase 4: the teleport plays

    def seek_save_point(self, s, frame):
        """In the --save-room room: walk to the nearest tile not walked yet
        until Ashley stands on the save point. None while fighting or when
        the room is not mapped yet (the normal play then goes on)."""
        if s.get("ui") != UI_FREE or "pos" not in s:
            return None
        if self.hostile(s, s["frame"]):
            return None
        room = self.nav.rooms.get(tuple(s["room"]))
        if room is None or not room.w:
            return None
        if s.get("drawn"):
            return buttons("cross") if s["frame"] % 20 < 3 else 0  # sheathe: walk freely
        here = self.nav.tile_of(s["pos"])
        known = self.save_tiles.get(tuple(s["room"]))
        if known is not None and known != here:
            # Seen on an earlier visit: go straight there.
            if self.nav.riding is not None and self.nav.goal == ("tile", known):
                return self.nav.explore(s, frame)  # on the lift, below
            path = self.nav.find_path(room, here, [known])
            if path and self.jumps_in(here, path):
                # By a cloudstone (25/4 The Atrium: the circle up the
                # elevator) or a gap jump (ngp10, 53/21: this walk went
                # straight at the island across the pit, fell in, the
                # crates came back, 440000 frames): the navigator rides or
                # jumps it; this walk cannot.
                if self.nav.goal != ("tile", known) or not self.nav.path:
                    self.nav.goal, self.nav.path, self.nav.step_start = ("tile", known), path, None
                return self.nav.explore(s, frame)
            if path is None and room.pits:
                # No path, and walking straight at it crosses a hole (15/6:
                # the save point beyond the pit; Ashley fell in 5 times, no
                # heal in between, and died): no save in this room.
                if tuple(s["room"]) not in self.nav.save_out_of_reach:
                    self.log(s["frame"], "save point of zone %d room %d out of reach (pits)" % tuple(s["room"]))
                self.saved_rooms.add(tuple(s["room"]))
                self.nav.save_out_of_reach.add(tuple(s["room"]))
                return None
            if self.nav.camera() is not None:
                # No path in the map: walk straight at it (43/0: the circle
                # stands a step below the floor, which the map has wrong),
                # for a while (51/4: the circle up on the ledge from the
                # floor; Ashley walked into the wall for 430000 frames).
                # With a path too, while no tile new to this walk is reached
                # (32/16 Kesch Bridge: the circle across the river; this walk
                # has no gap jumps, Ashley bobbed between the bank's edge and
                # the water's first tile for 860000 frames).
                if self.save_walk is None or self.save_walk[0] != tuple(s["room"]):
                    self.save_walk = (tuple(s["room"]), frame, {here})
                elif here not in self.save_walk[2]:
                    self.save_walk[2].add(here)
                    self.save_walk = (self.save_walk[0], frame, self.save_walk[2])
                elif frame - self.save_walk[1] > SAVE_WALK_FRAMES:
                    self.saved_rooms.add(tuple(s["room"]))
                    if path is None:  # (retried once a path leads there; a stuck path walk is not)
                        self.save_unreach.add(tuple(s["room"]))
                    self.save_walk = None
                    self.log(frame, "save point of zone %d room %d out of reach" % tuple(s["room"]))
                    return None
                step = path[0] if path else known
                return self.nav.move_toward(s, frame, step[0] * 128 + 64, step[1] * 128 + 64)
        self.save_seek.add(here)
        todo = [(x, z) for z in range(room.h) for x in range(room.w)
                if room.walkable(x, z) and (x, z) not in self.save_seek
                and not any((d[0], d[1]) == (x, z) for d in room.doors)]
        for t in sorted(todo, key=lambda t: abs(t[0] - here[0]) + abs(t[1] - here[1])):
            path = self.nav.find_path(room, here, [t])
            if path:
                if self.nav.camera() is None:
                    return self.nav.probe(s, frame)
                if self.jumps_in(here, path):
                    # (ngp11, 53/21: this walk too went straight into the pit)
                    if self.nav.goal != ("tile", t) or not self.nav.path:
                        self.nav.goal, self.nav.path, self.nav.step_start = ("tile", t), path, None
                    return self.nav.explore(s, frame)
                return self.nav.move_toward(s, frame, path[0][0] * 128 + 64,
                                            path[0][1] * 128 + 64)
            self.save_seek.add(t)  # unreachable: do not try it again
        return None

    @staticmethod
    def jumps_in(here, path):
        """A path with a cloudstone ride or a gap jump (a step past the next
        tile): one for the navigator, not a straight walk."""
        prev = [here] + path[:-1]
        return any(st[0] == "cs" or (a[0] != "cs" and max(abs(st[0] - a[0]), abs(st[1] - a[1])) > 1)
                   for a, st in zip(prev, path))

    def store_plan(self, s):
        """What to put in the container: [(category tab, [list rows,
        highest first])] (rows highest first: a stored row leaves the list
        and the ones above keep their place). See STORE_*."""
        plan = []
        armor = s.get("armor") or []
        if armor and all(len(a) > 8 for a in armor):
            rows = []
            for cat, keep in STORE_ARMOR_KEEP.items():
                mine = [i for i, a in enumerate(armor) if a[2] == cat]
                best = sorted(mine, key=lambda i: gear_score(armor[i][4], armor[i][5],
                                                             armor[i][7], armor[i][8]), reverse=True)
                kept = {i for i in mine if armor[i][3]} | set(best[:keep])
                rows += [i for i in mine if i not in kept]
            if rows:
                plan.append((STORE_CATS["armor"], sorted(rows, reverse=True)))
        shields = s.get("shields") or []
        if len(shields) > STORE_SHIELDS_KEEP and all(len(x) > 7 for x in shields):
            best = sorted(range(len(shields)), key=lambda i: gear_score(
                shields[i][3], shields[i][4], shields[i][6], shields[i][7]), reverse=True)
            kept = {i for i, x in enumerate(shields) if x[2]} | set(best[:STORE_SHIELDS_KEEP])
            rows = [i for i in range(len(shields)) if i not in kept]
            if rows:
                plan.append((STORE_CATS["shields"], sorted(rows, reverse=True)))
        # Loose grips (every enemy weapon brings one; 16 with the assembled
        # ones: 53/22 left a Morning Star and a grip in the chest, the grips
        # full): the best of each category kept for assembling.
        grips = s.get("grips") or []
        loose = [i for i, g in enumerate(grips) if len(g) > 6 and not g[3]]
        if len(loose) > STORE_GRIPS_KEEP * 4:
            kept = set()
            for cat in {grips[i][2] for i in loose}:
                mine = sorted((i for i in loose if grips[i][2] == cat),
                              key=lambda i: sum(grips[i][4:7]), reverse=True)
                kept |= set(mine[:STORE_GRIPS_KEEP])
            rows = [i for i in loose if i not in kept]
            if rows:
                plan.append((STORE_CATS["grips"], sorted(rows, reverse=True)))
        weapons, blades = s.get("weapons") or [], s.get("blades") or []
        if len(weapons) > STORE_WEAPONS_KEEP and blades and len(blades[0]) > 12:
            def score(w):
                b = next((b for b in blades if b[4] and b[1] == w[0] and b[2] == w[1]), None)
                if b is None or b[8] <= 0:
                    return 0
                loss = (b[8] - b[11]) * 100 // b[8] - weapon_points(b, None)
                return (ASHLEY_STR + b[5]) * (100 + (WEAPON_BASE - loss) // 4)
            def dtype(w):
                b = next((b for b in blades if b[4] and b[1] == w[0] and b[2] == w[1]), None)
                return b[10] if b else 0
            order = sorted(range(len(weapons)), key=lambda i: score(weapons[i]), reverse=True)
            kept = {i for i, w in enumerate(weapons) if w[3]}
            # One of each kept for its own use: the crossbow breaks crates out
            # of reach (ngp6, 51/4: none left after the New Game+ storing, shut
            # in), the staff has its own arts.
            for cat in WORN_SWAP_SKIP:
                kept |= set([i for i in order if weapons[i][1] == cat][:1])
            for d in (1, 2, 3):  # Blunt, Edged, Piercing
                kept |= set([i for i in order if dtype(weapons[i]) == d][:1])
            for i in order:
                if len(kept) >= STORE_WEAPONS_KEEP:
                    break
                kept.add(i)
            rows = [i for i in range(len(weapons)) if i not in kept]
            if rows:
                plan.append((STORE_CATS["weapons"], sorted(rows, reverse=True)))
        # Grips first: a stored weapon takes its grip out of the grips list
        # and the rows below move up (45/0: row 6 was then an assembled grip,
        # "Combined items cannot be stored separately").
        return sorted(plan, key=lambda x: (x[0] != STORE_CATS["grips"], x[0]))

    def crate_guard(self, s):
        """In a room whose crate recipe needs base crates (navigator
        RECIPE_BASES), not done yet: attack spells, not the weapon (ngp4,
        15/0: strikes at the bats broke the push crate on (7, 2); the doors
        stay shut until the barricade is climbed, no way to reset it)."""
        room = tuple(s.get("room") or ())
        r = self.nav.rooms.get(room)
        return (room in navigator.RECIPE_BASES and r is not None
                and r.recipe_step < len(navigator.RECIPES.get(room, ())))

    def store_wanted(self, s):
        """A container is open and something should go in it, or out of it
        for the forge (remove_due) (only with a card the bot may write: the
        transfer ends with a save)."""
        room = tuple(s.get("room") or ())
        return self.save_card is not None and (
            self.remove_due(s) or (room not in self.store_done and bool(self.store_plan(s))))

    def remove_due(self, s):
        """In a workshop not checked yet: look in its container for forge
        partners (remove_plan), once per run, with a card to save to."""
        room = tuple(s.get("room") or ())
        return (self.save_card is not None and bool(s.get("workshop")) and forge.available()
                and room not in self.removed_in and room in self.nav.rooms
                and bool(self.nav.rooms[room].chests))

    def remove_plan(self, s):
        """Container weapons (state store_weapons, REMOVE list rows) whose
        blade, combined here with a bag blade of the same category, gives a
        better material (Bronze + Iron = Hagane; MENUC 168.c combine,
        forge.py), while weapon slots are free. Rows highest first."""
        ws = s.get("workshop") or 0
        bag = [b for b in s.get("blades") or [] if len(b) > 12]
        free = 8 - len(s.get("weapons") or [])
        rows = []
        for c in s.get("store_weapons") or []:
            if len(rows) >= free:
                break
            cb = [0, c[2], c[3], c[4], 1, c[5], 0, 0, c[8], 0, c[6], c[7], 0]
            if not forge.works(ws, cb[3]):
                continue
            for b in bag:
                if b[2] != cb[2] or not forge.works(ws, b[3]):
                    continue
                if any(forge.combine_blades(x, y)["material"] > max(b[3], cb[3])
                       for x, y in ((b, cb), (cb, b))):
                    rows.append(c[0])
                    break
        return sorted(rows, reverse=True)

    def store_step(self, s, frame):
        """Runs the container job (store_plan) from the "Check the
        container?" prompt to the save. Returns buttons, or None when
        there is no job."""
        rows = {r[0]: r[2] for r in s.get("rows") or []}
        room = tuple(s.get("room") or ())
        j = self.store_job
        if j is None:
            remove = self.remove_due(s)
            plan = [(STORE_CATS["weapons"], None)] if remove else self.store_plan(s)
            j = self.store_job = {"phase": "ask", "t": frame, "plan": plan, "press": frame,
                                  "card": self.card_bytes(), "bag": self.bag_sizes(s), "saves": 0,
                                  "remove": remove}
            if remove:
                self.removed_in.add(room)
                self.log(frame, "container: looking for forge partners (bag %s)" % j["bag"])
            else:
                self.log(frame, "container: storing %s (bag %s)" % (
                    ", ".join("%s rows %s" % ({0: "weapons", 2: "grips", 3: "shields", 4: "armour"}[c], r)
                              for c, r in plan), j["bag"]))
        def finish(ok, why):
            self.store_job = None
            if j["remove"] and not why.startswith("given up") and self.store_plan(s):
                # Forge partners taken out; the storing comes next, from the
                # container opened again (46/0 Junction Point: done after
                # the look for partners, armour stayed at 16/16 and chests
                # were left full: Bonds of Friendship lost a crossbow, a
                # grip and three armour pieces).
                self.log(frame, "container: %s; bag %s -> %s; storing next" % (why, j["bag"], self.bag_sizes(s)))
                if not ok:
                    self.backing_out = HEAL_BACK_OUT * 10
                return 0
            self.store_done.add(room)
            self.nav.give_up_chest(s, frame, "a storage container (%s)" % why)
            self.log(frame, "container: %s; bag %s -> %s" % (why, j["bag"], self.bag_sizes(s)))
            if not ok:
                self.backing_out = HEAL_BACK_OUT * 10
            return 0
        # Each row is picked from the top of its list again (the cursor goes
        # back to row 0 after a STORE): time for every row (ngp1, 9/5: 16
        # rows 12-15 down timed out after 4 of them).
        rows_todo = sum(len(r) for _, r in j["plan"] if r)
        if frame - j["t"] > STORE_TIMEOUT + STORE_ROW_FRAMES * j.setdefault("rows", rows_todo):
            if j["phase"] in ("tab", "row", "open", "store") and not j.get("closing"):
                # Given up inside the lists: close the transfer the way it
                # ends (END, YES, OK, save); Cross only brings END's prompt
                # back (ngp1, 9/5: 1000000 frames on "Are these the items
                # you want to store?").
                self.log(frame, "container: given up in phase %s: closing the transfer" % j["phase"])
                j.update(closing=True, t=frame, phase="end", plan=[])
                return 0
            return finish(False, "given up in phase %s" % j["phase"])
        if j["phase"] == "saved":
            if s.get("ui") == UI_FREE:
                return finish(True, "taken out and saved" if j["remove"] else "stored and saved")
            return buttons("cross") if frame % 20 == 0 else 0
        if frame - j["press"] < STORE_STEP:
            return 0
        def press(*b):
            j["press"] = frame
            return buttons(*b)
        ph = j["phase"]
        if ph == "ask":                      # "Check the container?" YES
            if rows.get(30):
                j["phase"] = "top"
                return press("circle")
            return press("up") if 31 in rows else 0
        if ph == "top":                      # REMOVE / STORE / OK
            want = 10 if j["remove"] else 11
            if rows.get(want):
                j["phase"] = "tab"
                return press("circle")
            if 10 in rows:
                return press("up" if j["remove"] else "down")
            return 0
        if ph == "tab":
            if not j["plan"]:
                j["phase"] = "end"
                return 0
            cat = j["plan"][0][0]
            cur = s.get("transfer_cat")
            if cur is None:
                return 0
            if cur != cat:
                return press("right" if (cat - cur) % 8 <= 4 else "left")
            j["phase"], j["press"] = "row", frame + 30  # let the list come in
            return 0
        if ph == "row" and j["remove"] and j["plan"][0][1] is None:
            if s.get("store_weapons") is None:
                return 0
            todo = self.remove_plan(s)
            names = {c[0]: c[2] for c in s["store_weapons"]}
            self.log(frame, "container: %s" % (
                "taking out blade %s for the forge" % [names[r] for r in todo] if todo
                else "nothing to take out for the forge (%d weapons stored)" % len(s["store_weapons"])))
            if not todo:
                return finish(False, "nothing taken out")
            j["plan"][0] = (j["plan"][0][0], todo)
        if ph == "row":
            cat, todo = j["plan"][0]
            if not todo:
                j["plan"].pop(0)
                j["phase"] = "tab"
                return 0
            cur = (s.get("misc_list") or [None])[0]
            if cur is None:
                if rows.get(32) is not None and frame - j["press"] > 60:
                    return press("cross")  # the actions still up: STORE refused (a combined item)
                return 0
            if cur != todo[0]:
                return press("down" if cur < todo[0] else "up")
            j["phase"] = "open"
            return press("circle")           # pick the row
        if ph == "open":
            j["phase"] = "store"
            return press("circle")           # the same row again: STORE/DISCARD/SORT
        if ph == "store":
            if rows.get(32):                 # STORE (first row of the actions)
                j["plan"][0][1].pop(0)
                j["phase"] = "row"
                j["press"] = frame + 30
                return buttons("circle")
            # No actions menu (an equipped item says so instead): leave it.
            self.log(frame, "container: row %d of tab %d not %s" % (
                j["plan"][0][1][0], j["plan"][0][0], "taken out" if j["remove"] else "stored"))
            j["plan"][0][1].pop(0)
            j["phase"] = "row"
            return press("cross")
        if ph == "end":                      # END, then YES
            j["phase"] = "yes"
            return press("cross")
        if ph == "yes":                      # "Are these the items you want to store?"
            if 32 in rows and 33 in rows:    # YES / NO (the prompt takes ~40 frames)
                if not rows.get(32):
                    return press("up")
                j["phase"] = "ok"
                j["press"] = frame + 60
                return buttons("circle")
            if frame - j["press"] > 90:
                # No prompt: that Cross only left a list (im5, 15/6: the
                # shields could not go, the container's 32/32; then given
                # up here and Cross for ever outside the job): again.
                return press("cross")
            return 0
        if ph == "ok":                       # back on the top menu, cursor on STORE
            if 32 in rows or 33 in rows:
                return 0                     # (the prompt still closing)
            # (row 11 stays lit: no check; after REMOVE the cursor is one
            # row higher, so OK is two rows down)
            j["phase"] = "ok1" if j["remove"] else "ok2"
            return press("down")
        if ph == "ok1":
            j["phase"] = "ok2"
            return press("down")
        if ph == "ok2":                      # OK: "End item transfer", then the save
            j["phase"] = "save"
            return press("circle")
        if ph == "save":                     # slot 1, file 1, "Overwrite?" YES
            if self.card_bytes() != j["card"]:
                j["phase"] = "saved"
                self.log(frame, "container: saved to the card")
                return 0
            j["saves"] += 1
            return press("up" if j["saves"] > 3 and j["saves"] % 2 == 0 else "circle")
        return 0

    @staticmethod
    def bag_sizes(s):
        return {k: len(s.get(k) or []) for k in ("weapons", "grips", "shields", "armor")}

    def save(self, s, frame):
        """--save: on the first save point, saves to file 1 of slot 1.
        Returns the buttons to hold, or None when not saving."""
        if self.save_card is None:
            return None
        if self.save_done:
            # --save-every: again on the save point of each new room (a long
            # run from New Game keeps a card per stage to go back to).
            room = tuple(s.get("room") or ())
            if room in self.save_unreach and "pos" in s and frame % 60 == 0:
                # Out of reach before: again once a path leads there (51/4:
                # up from the floor after the crate broke).
                r, known = self.nav.rooms.get(room), self.save_tiles.get(room)
                if r is not None and known is not None and self.nav.find_path(
                        r, self.nav.tile_of(s["pos"]), [known]) is not None:
                    self.save_unreach.discard(room)
                    self.saved_rooms.discard(room)
            if (self.save_every is None or room in self.saved_rooms
                    or not (s.get("save_point") or room in self.save_tiles)):
                return None
            self.save_done, self.save_start, self.save_downs = False, None, 0
            self.save_step, self.save_menu_seen = 0, None
            self.save_card_before = self.card_bytes()
        if self.save_start is None:
            if frame < self.save_after:
                return None
            if self.stats["deaths"] and self.save_every is None:
                # A death reloads the last save: saving now would write the
                # old game (a "post-Wyvern" card held the pre-Wyvern game).
                if not self.save_done:
                    self.save_done = True
                    self.log(frame, "not saving: Ashley died, the game went back to the last save")
                return None
            if self.save_room is not None and tuple(s.get("room", ())) != self.save_room:
                return None
            if s.get("workshop") and (self.repair_job is not None or self.forge_job is not None
                                      or tuple(s.get("room", ())) not in self.forged_in):
                return None  # repair and forge first, then save what they made
            if s.get("workshop") and (self.equip_wanted or self.equip_job is not None):
                return None  # and wear it (a combined worn piece comes off)
            if not (s.get("save_point") and s.get("ui") == UI_FREE and s.get("delay") == 0):
                if self.save_room is not None:
                    return self.seek_save_point(s, frame)
                room = tuple(s.get("room") or ())
                if (self.save_every is not None and room not in self.saved_rooms
                        and room in self.save_tiles):
                    # --save-every: back to this room's save point once seen
                    # (42/0: Ashley stood on it, the workshop jobs came
                    # first, then he walked on and never saved).
                    return self.seek_save_point(s, frame)
                return None
            self.save_start, self.save_step = frame, 0
            self.log(frame, "saving: opening the menu on save point %d" % s["save_point"])
        t = frame - self.save_start
        if card_has_save(self.save_card) and self.card_bytes() != self.save_card_before:
            self.save_done = True
            self.log(frame, "saved: %s is on the card" % SAVE_NAME.decode())
            if self.save_every is not None:
                room = tuple(s.get("room") or ())
                self.saved_rooms.add(room)
                copy = os.path.join(self.save_every, "card-%d-%d.mcd" % room)
                shutil.copyfile(self.save_card, copy)
                # The navigator's memory as of this save: a later run from
                # this card starts from it (a death reloads the save, and the
                # memory of the lost part no longer matches the game).
                with open(os.path.join(self.save_every, "nav-%d-%d.json" % room), "w") as f:
                    json.dump(self.nav.dump(), f)
                self.log(frame, "card copy: %s" % copy)
            self.backing_out = HEAL_BACK_OUT * 10
            return 0
        if t > SAVE_TIMEOUT or self.save_downs > SAVE_MAX_DOWNS:
            self.save_done = True
            self.log(frame, "save failed: no save file after %d frames" % t)
            if self.save_every is not None:
                # Not again on this save point (a card with no container
                # file asks "all container contents will be lost": from a
                # save state with a blank card, 207000 frames of tries).
                self.saved_rooms.add(tuple(s.get("room") or ()))
            self.backing_out = HEAL_BACK_OUT * 10
            return 0
        if t % SAVE_STEP != 0:
            return 0
        self.save_step += 1
        menu = s.get("menu")
        if menu != self.save_menu_seen:
            self.save_menu_seen = menu
            self.log(frame, "saving: menu state 0x%02x, ui %s" % (menu or 0, s.get("ui")))
        # Bit 6 marks a submenu opened from the main menu (battleUi.h
        # menuStateOpenedFromMainMenu): compare the menu id only.
        if menu is not None and (menu & 0x3F) == MENU_DATA:
            # Circle: Save, slot 1, file 1. A card that already holds a save
            # then asks "Overwrite the file?" with the cursor on NO, so Up and
            # Circle alternate from then on (Up on the file list is harmless:
            # file 1 is the top row).
            self.data_presses += 1
            if self.data_presses > 3 and self.data_presses % 2 == 0:
                return buttons("up")
            return buttons("circle")
        self.data_presses = 0
        if s.get("ui") == UI_FREE:
            self.save_step = 0
            return buttons("triangle")     # open the main menu
        # Main menu open (menu 0, rows 1-9; row r opens submenu r + 1): the
        # game keeps the cursor where it was last time, so move it to the
        # Data row by the highlighted row, not by a count of presses.
        lit = [r[0] for r in (s.get("rows") or []) if 1 <= r[0] <= 9 and r[2]]
        if menu is not None and (menu & 0x3F) == 0 and lit:
            if lit[0] != MENU_DATA - 1:
                return buttons("down" if lit[0] < MENU_DATA - 1 else "up")
            return buttons("circle")
        if menu is not None and (menu & 0x3F) not in (0, MENU_DATA) and menu != MENU_NONE:
            return buttons("cross")        # a wrong submenu: back to the main menu
        # Backing out after a wrong entry: Cross until free control (the
        # branch above then reopens the main menu).
        if self.save_step <= 0:
            return buttons("cross")
        # Main menu open: Down x save_downs, then Circle, then judge.
        if self.save_step <= self.save_downs:
            return buttons("down")
        if self.save_step == self.save_downs + 1:
            return buttons("circle")
        if self.save_step == self.save_downs + 2:
            return 0                       # let the submenu open
        # Wrong entry (or none): back out to the field and try one further.
        self.save_downs += 1
        self.save_step = -6
        return buttons("cross")

    def watch_stuck(self, s, frame):
        """In a fight, no free control and no HP change on either side for
        STUCK_FRAMES: a loop such as an art out of reach (the game goes back
        to the art list after the target screen, with the fight paused).
        Back out with Cross (the heal routine's backing_out)."""
        sig = (tuple(s.get("hp") or ()), tuple(e[1] for e in s.get("enemies", [])))
        if (s.get("ui") == UI_FREE or sig != self.stuck_sig or not s.get("enemies")
                or self.store_job is not None):
            # (The container job takes ~3000 frames of menus; 40/23 has
            # enemies alive across the river, so it looked stuck.)
            self.stuck_sig, self.stuck_since = sig, frame
        elif frame - self.stuck_since > STUCK_FRAMES:
            self.log(frame, "stuck for %d frames in ui %s menu %s: backing out"
                     % (frame - self.stuck_since, s.get("ui"), s.get("menu")))
            self.stats["stuck"] += 1
            self.stuck_since = frame
            self.backing_out = HEAL_BACK_OUT * 10

    def decide(self, s):
        frame = s["frame"]
        allies = {n[0] for n in s.get("names") or [] if n[1] in ALLIES}
        if allies and s.get("enemies"):
            # Not an enemy, whatever its role says (state "names").
            s["enemies"] = [e for e in s["enemies"] if e[0] not in allies]
        self.track(s, frame)
        hp, mp = s.get("hp") or [1, 1], s.get("mp") or [1, 1]
        self.nav.boss_ready = hp[0] >= hp[1] and mp[0] >= mp[1]
        if s.get("in_game") and "room" in s:
            self.nav.update(s)  # the tile map is only sent when it changes
            if "pos" in s:
                self.nav.observe(s, self.held)  # learns the camera from movement
        if s.get("in_game"):
            self.time_challenge(s, frame)
        if s.get("in_game") and self.rush is None and self.art_job is not None:
            # A break art under way: its menu and target sphere take every
            # frame (heal, chain timing etc. pressed in between and the
            # art list never opened).
            target = next((e for e in s.get("enemies", []) if e[0] == self.art_job[3]), None)
            if target is not None:
                return self.art_attack(s, frame, target)
            self.art_job = None
        if s.get("in_game") and self.rush is None:
            self.watch_stuck(s, frame)
            chaining = self.chain(s, frame)
            if chaining is not None:
                return chaining
            if s.get("event") == 4:
                self.event_end = frame
            elif (self.nav.gap is not None and self.nav.gap.get("jumped") is not None
                  and frame - self.nav.gap["jumped"] < navigator.GAP_AIR):
                # In the air: no menu (50/18: a RISK item opened mid-jump
                # stopped Ashley short of the cloudstone, 8 falls in a row).
                return self.explore(s, frame)
            elif (frame - self.event_end < POST_EVENT and s.get("ui") == UI_FREE and "pos" in s
                    and not self.hostile(s, frame) and not self.room_jobs_due(s)
                    and (s.get("hp") or [1, 1])[0] >= (s.get("hp") or [1, 1])[1] * HEAL_BELOW):
                # (Not when hurt: each fall into 15/6's pit is an event, and
                # walking on at once fell in again with no heal, 8 times.)
                # Just after a scripted event: walk on before any menu job.
                # 40/9 Snowfly Forest: "This tree looks familiar..." fires
                # while Ashley stands on its tile; the free frames between
                # went to equip menus and it fired again for 120000 frames.
                return self.explore(s, frame)
            saving = self.save(s, frame)
            if saving is not None:
                return saving
            tp = self.teleport(s, frame)
            if tp is not None:
                return tp
            hp = s.get("hp") or [1, 1]
            qa_hp = self.qa_hp and (self.qa_hp_room is None or tuple(s.get("room") or ()) == self.qa_hp_room)
            if s.get("carrying") and hp[0] < hp[1] * HEAL_BELOW and s.get("ui") == UI_FREE and not qa_hp:
                # (Not with --qa-hp, which refills HP and heals nothing:
                # 53/21, poisoned, the cube went down and up 7 times.)
                # No menu while carrying a crate (13/15: hit during a crate
                # plan, every heal "did not rise" until Ashley died): put it
                # down first; the crate plan is made again afterwards.
                if self.nav.plan is not None:
                    self.log(frame, "hurt while carrying a crate (%d/%d HP): putting it down" % tuple(hp[:2]))
                self.nav.plan, self.nav.path, self.nav.goal = None, [], None
                return buttons("cross") if frame % 30 < 3 else 0
            healing = self.heal(s, frame)
            if healing is not None:
                return healing
            equipping = self.equip(s, frame)
            if equipping is not None:
                return equipping
            repairing = self.repair(s, frame)
            if repairing is not None:
                return repairing
            forging = self.forge_step(s, frame)
            if forging is not None:
                return forging
            freeing = self.make_room(s, frame)
            if freeing is not None:
                return freeing
            freeing = self.misc_room(s, frame)
            if freeing is not None:
                return freeing
            mapping = self.map_abilities(s, frame)
            if mapping is not None:
                return mapping
            resting = self.rest(s, frame)
            if resting is not None:
                return resting
        if self.credits_seen and not s.get("in_game"):
            return self.clear_save(s, frame)
        if self.load_card is not None:
            if not s.get("in_game"):
                # --load: Continue is preselected on the title when the card
                # holds a save (22C.c saveFileExists); Circle selects it and
                # walks the load screen (slot 1, file 1, confirm).
                late = frame - NEW_GAME_FRAME
                return buttons("circle") if late >= 0 and late % SAVE_STEP < 4 else 0
            if not self.load_logged and "pos" in s:
                self.load_logged = True
                self.log(frame, "in game after load: zone %d room %d, pos %s, hp %s"
                         % (tuple(s["room"]) + (s["pos"], s.get("hp"))))
                # Loaded on this room's save point: it is saved already (a
                # save of the same game writes the same bytes, so "saved"
                # was never seen and the save menu looped).
                self.saved_rooms.add(tuple(s["room"]))
        # Title screen and anything before the game proper.
        if not s.get("in_game"):
            # Retry in case the title was not taking input yet (e.g. with
            # --realtime the timing differs from run to run).
            late = frame - NEW_GAME_FRAME
            return buttons("start") if late >= 0 and late % START_RETRY < 4 else 0
        enemies = [] if self.rush is not None else self.hostile(s, frame)
        ui = s.get("ui")
        attacking = self.attack_step > 0  # the targeting sphere changes ui
        if s.get("menu") == MENU_LOOT:
            # (MENUB, wherever it opens: chests (ui 9), a drop in a fight
            # with the sphere still up (50/4, ui 2), a boss drop (32/3, ui 3).)
            # A chest's item list: take everything, then close it.
            # Closed loop: the PS1 list takes input later than the port's (in
            # PCSX-Redux a Square 30 frames in was ignored), so Square is
            # repeated until the items change, and only then Cross closes.
            if self.loot_start is None:
                self.loot_start = frame
                self.loot_items = s.get("items")
                self.loot_discard_logged = False
                self.loot_seen = None
                self.loot_disasm = None    # frame of the last Disassemble asked
                self.loot_disasm_tries = 0
                self.log(frame, "chest opened in zone %d room %d" % tuple(s["room"]))
            t = frame - self.loot_start
            # (On screen only: a closed menu's rows stay listed, parked at x
            # 320 (bot_state rows; 53/23 took them for the discard prompt).)
            yes_no = {r[0]: r[2] for r in s.get("rows") or []
                      if r[0] in (30, 31) and (len(r) < 4 or r[3] < 300)}
            if len(yes_no) == 2:
                # Cross with items left (the bag is full: 50/10, armour
                # 16/16) asks "discard the rest?" (MENUB 260.c discardItems:
                # Yes = item 30, No = 31, cursor on No; Cross cancels, so
                # Cross alone loops). Up to Yes, then Circle.
                if t % 30:
                    return 0
                if yes_no[31]:
                    # Up to Yes; a menu whose 30 does not come (Organize alone,
                    # for an armour: 53/23, Up for ever): Cross out of it.
                    self.loot_ups = getattr(self, "loot_ups", 0) + 1
                    if self.loot_ups > 3:
                        self.loot_ups = 0
                        return buttons("cross")
                    return buttons("up")
                self.loot_ups = 0
                if yes_no[30] and self.loot_disasm is not None and frame - self.loot_disasm < 300:
                    # The weapon's menu (Disassemble = 30 / Organize = 31),
                    # then "Disassemble?" (Yes = 30; the list shows the parts
                    # already): Circle on both, then done.
                    self.loot_disasm_presses += 1
                    if self.loot_disasm_presses >= 2:
                        self.loot_disasm = None
                    return buttons("circle")
                if yes_no[30]:
                    if not self.loot_discard_logged:
                        self.loot_discard_logged = True
                        self.log(frame, "chest: the bag is full, leaving the rest (category, blade: %s)"
                                 % [(c, b) for c, got, fits, b in self.loot_seen or [] if not got])
                    return buttons("circle")
                return 0
            loot, cur = s.get("loot"), s.get("loot_cursor")
            if loot is not None:
                self.loot_seen = loot
            if loot is not None and t >= LOOT_WAIT:
                # Item by item (port state): a weapon of a new category first
                # (Tircolas Flow: Sarjik's Rapier came first and took the last
                # slot, Duane's Wizard Staff was left); a weapon of a category
                # already in the bag never takes one of the last
                # ROOM_FREE_SLOTS free slots.
                bag = s.get("weapons") or []
                cats, free = {x[1] for x in bag}, 8 - len(bag)
                want = [i for i, (cat, got, fits, blade) in enumerate(loot)
                        if not got and fits and not (cat == 0 and blade in cats and free <= ROOM_FREE_SLOTS)]
                want.sort(key=lambda i: 0 if loot[i][0] == 0 and loot[i][3] not in cats else 1)
                # A weapon that does not fit (8 weapons): Disassemble it
                # (MENUB 260.c organizeInventory, disassembleItem); its blade
                # and grip come in as items of their own (16 each, the
                # assembled ones counted; the blade alone is worth it: the
                # grips fill first, 53/22-23).
                blades = s.get("blades") or []
                apart = [i for i, (cat, got, fits, blade) in enumerate(loot)
                         if not got and not fits and cat == 0]
                if not want and apart and len(blades) < 16 \
                        and self.loot_disasm_tries < 3:
                    if (t - LOOT_WAIT) % 30:
                        return 0
                    if cur == apart[0]:
                        self.loot_disasm, self.loot_disasm_tries = frame, self.loot_disasm_tries + 1
                        self.loot_disasm_presses = 0
                        self.log(frame, "chest: no room for the weapon, taking it apart")
                        return buttons("circle")
                    return buttons("down" if apart[0] > cur else "up")
                if want:
                    if (t - LOOT_WAIT) % 30:
                        return 0
                    if cur == want[0]:
                        return buttons("circle")  # GET
                    return buttons("down" if want[0] > cur else "up")
                return buttons("cross") if t % 40 == 0 else 0  # END (then "discard the rest?")
            taken = s.get("items") != self.loot_items or t > LOOT_WAIT + LOOT_TRIES * 30
            if not taken:
                return buttons("square") if t >= LOOT_WAIT and (t - LOOT_WAIT) % 30 == 0 else 0
            return buttons("cross") if t % 40 == 0 else 0
        if self.store_job is not None or (ui == UI_CHEST and s.get("menu") in MENU_CONTAINER
                                          and self.loot_start is None and self.store_wanted(s)):
            pad = self.store_step(s, frame)
            if pad is not None:
                return pad
        if ui == UI_CHEST and s.get("menu") in MENU_CONTAINER:
            if self.loot_start is None:
                self.loot_start = frame
                self.nav.give_up_chest(s, frame, "a storage container, not a chest")
            yes_no = {r[0]: r[2] for r in s.get("rows") or []
                      if r[0] in (32, 33) and (len(r) < 4 or r[3] < 300)}
            if len(yes_no) == 2 and (frame - self.loot_start) % 30 == 15:
                # END's "Are these the items you want to store?": Cross
                # cancels it, so Cross alone looped (im5, 15/6, 1200000
                # frames): YES.
                return buttons("circle" if yes_no[32] else "up")
            return buttons("cross") if (frame - self.loot_start) % 30 == 15 else 0
        if ui == UI_CHEST and s.get("menu") == MENU_NONE:
            # The lid is opening; still here after CHEST_MSG_WAIT frames: a
            # message instead (50/1 Miner's Resting Hall: a magic lock,
            # Unlock needed; Ashley stood there 60000 frames). Close it and
            # leave that chest.
            if self.chest_wait is None:
                self.chest_wait = frame
            t = frame - self.chest_wait
            if t == CHEST_MSG_WAIT:
                found = self.sealed_chest(s)
                if found is not None:
                    # "The chest is bound by magic.": Ashley faces it, in
                    # reach of the Unlock sphere (from 2 tiles off it was
                    # empty): cast once the message is closed.
                    self.unlock_ready = (tuple(s.get("room") or ()), found[1][5])
                    self.log(frame, "chest %d is bound by magic: Unlock next" % found[1][5])
                else:
                    # Why, from its lock (bot_state chests: 1 key, 2 magic, 3 locked).
                    x, z = s["pos"][0] // TILE, s["pos"][2] // TILE
                    lock = next((c[8:10] for c in self.room_chests(s) if len(c) >= 10
                                 and max(abs(c[0] - x), abs(c[1] - z)) <= 1), None)
                    known = UNLOCK in set(s.get("learned") or [])
                    if lock and lock[0] in (2, 3) and known:
                        # Unlock known but not castable now: silenced (52/7:
                        # a Silence cast in the fight before; it lasts until
                        # Ashley leaves the room: out and back) or MP short
                        # (wait by it). Then open it again.
                        key = (tuple(s.get("room") or ()), "unlock wait")
                        since = self.unlock_tries.setdefault(key, frame)
                        if frame - since < UNLOCK_LATER:
                            silent = bool(s.get("status", 0) & SILENT)
                            self.log(frame, "chest bound by magic, Unlock not castable now "
                                     "(status 0x%x, MP %s): %s" % (s.get("status", 0), s.get("mp"),
                                     "out of the room and back" if silent else "waiting"))
                            if silent:
                                self.nav.leave_and_return(s.get("room") or ())
                            else:
                                self.chest_later = frame
                            return buttons("circle")
                    why = ("locked with item %d" % lock[1] if lock and lock[0] == 1 else
                           "bound by magic (%s)" % ("Unlock not castable" if known else "Unlock not known")
                           if lock and lock[0] in (2, 3) else
                           "does not open (lock %s)" % (lock and lock[0]))
                    self.nav.give_up_chest(s, frame, why)
            return buttons("circle") if t >= CHEST_MSG_WAIT and t % 30 == 0 else 0
        if ui != UI_CHEST or s.get("menu") != MENU_NONE:
            self.chest_wait = None
        if self.loot_start is not None and s.get("menu") != MENU_LOOT and ui != UI_CHEST:
            self.loot_start = None
            self.equip_wanted = True
            self.log(frame, "chest closed; items now %s" % s.get("items"))
            self.nav.chest_looted(s)
        breaking = self.nav.wants_weapon() and ui in UI_BATTLE  # striking a crate
        if (ui == UI_BATTLE[0] and not attacking and enemies and not breaking
                and self.attack_hp is not None and frame - self.confirm_frame > 20):
            # The target sphere is still open after the confirm: the target
            # was outside it and no attack started (15/1: the sphere stayed
            # open, Circle every 90 frames "advanced" it, the miss was never
            # counted and Ashley stood 150 away for 12000 frames). Count the
            # miss (the reach shrinks: close in) and close the sphere.
            self.judge_attack(sum(e[1] for e in enemies), frame)
            return buttons("cross")
        if ui == UI_MESSAGE:
            self.nav.msg_frame = frame  # (a door refusal: navigator.DOOR_REFUSALS)
        if self.unlock_job is not None and not enemies:
            # Its menus (shortcut, spell list, sphere) are its own: not the
            # "advance it" below (L2 let go, the shortcut screen closed).
            pad = self.unlock(s, frame)
            if pad is not None:
                return pad
        if s.get("event") == 4 or "pos" not in s or (ui not in (None, UI_FREE) and not attacking
                                                      and not breaking):
            # Cutscene, dialogue or a menu: advance it.
            self.attack_step = 0
            return buttons("circle") if frame % 90 < 4 else 0
        if not enemies:
            # Free control and nobody to fight: explore. (Circle here would
            # swing the weapon, not advance anything.) Put the weapon away
            # first: in battle mode Ashley cannot climb.
            self.attack_step = 0
            pad = self.unlock(s, frame)
            if pad is not None:
                return pad
            if self.chest_later is not None and frame - self.chest_later < UNLOCK_LATER_STEP:
                return 0  # a sealed chest Unlock cannot open yet: wait by it
            if s.get("drawn") and not self.nav.wants_weapon() and not self.next_to_chest(s):
                # (Not next to a chest: there Cross opens it; 40/23, the
                # container, opened and closed for 130000 frames.)
                return buttons("cross") if frame % 20 < 3 else 0
            if self.imp_wait(s, frame):
                return 0
            return self.explore(s, frame)
        if not s.get("drawn"):
            return buttons("circle") if frame % 30 < 4 else 0

        ax, ay, az = s["pos"]
        def dist3(e):
            # Height measured to Ashley's body, not his feet: a bat biting
            # swoops to ~150 above them (9/10), and from the feet it would
            # always look out of reach.
            above = ay - e[4]  # > 0: enemy higher (y grows downward)
            dy = max(0, above - BODY_HEIGHT) if above > 0 else -above
            return math.sqrt((e[3] - ax) ** 2 + dy ** 2 + (e[5] - az) ** 2)
        # Casters first (the guide for 50/19: the Goblin Leader's Stun Cloud
        # and heals keep the fight going while his goblins are hit).
        # Finish an enemy close to death first, then the caster with the
        # least HP (50/19: the bot left a Goblin at 6 HP for the nearest
        # Leader, and the Leaders healed it and each other back up).
        # A caster Ashley barely hurts (50/10: a Goblin Leader on a ledge
        # took 5-14 a hit from below while the others hit Ashley for ~65)
        # loses that rank: after CASTER_PROBE hits, one averaging under
        # CASTER_MIN_HIT is fought last.
        def weak(e):
            if e[0] in self.untouchable:
                return True
            h = self.hits_on.get(e[0])
            return h is not None and h[0] >= CASTER_PROBE and h[1] < CASTER_MIN_HIT * h[0]
        low = [e for e in enemies if e[1] <= max(FINISH_HP, e[2] * FINISH_SHARE)]
        casters = [e for e in enemies if e[0] in self.casters and not weak(e)]
        if low:
            target = min(low, key=dist3)
        elif casters:
            share = lambda e: e[1] * 100 // max(1, e[2])
            target = min(casters, key=lambda e: (share(e), dist3(e)))
            # Sticky too (40/24: Grissom, the Dark Crusader and a third all
            # cast, all at full HP; the nearest changed every few hundred
            # frames and each change swapped weapons, ~900 frames a swap).
            cur = next((e for e in casters if e[0] == self.fight_target), None)
            if cur is not None and share(cur) <= share(target) + CASTER_STICK:
                target = cur
        else:
            pool = [e for e in enemies if not weak(e)] or enemies
            target = min(pool, key=dist3)
            # Sticky: stay on the enemy fought unless another is much nearer
            # (50/7: two goblins at 190-300 swapped places as the nearest
            # every few hundred frames, and each change swapped weapons).
            cur = next((e for e in pool if e[0] == self.fight_target), None)
            if cur is not None and dist3(target) > dist3(cur) * TARGET_STICK:
                target = cur
        dist = dist3(target)
        if target[0] != self.fight_target:
            self.log(frame, "target: slot %d (HP %d, distance %d%s)" % (
                target[0], target[1], dist, ", hits barely hurt it" if weak(target) else ""))
        self.fight_target = target[0]
        # An enemy the bot cannot get closer to (out of reach, not yet in
        # play: some wait inside walls) is ignored for a while.
        if self.chase is None or self.chase[0] != target[0]:
            self.chase = [target[0], frame, dist]
        elif (self.nav.last_fall is not None and self.nav.last_fall >= self.chase[1]
              and dist > self.reach):
            # Fell into a pit going for it (15/6: a Lizardman across the
            # torrent; each fall washed Ashley out, one tile learnt, and the
            # chase began again for 150000 frames): not again in this run
            # (for IGNORE_FRAMES it came back to it 15 times; until leaving
            # the room, it went 15/1 -> 15/6 and chased it again).
            self.pit_ignored.add((tuple(s.get("room") or ()), target[0]))
            self.log(frame, "enemy in slot %d: fell into a pit on the way, ignored from now on"
                     % target[0])
            self.chase = None
            return 0
        elif dist < self.chase[2] - 32:
            self.chase = [target[0], frame, dist]
        elif (frame - self.chase[1] > CHASE_GIVE_UP and dist > self.reach
              and dist > NEVER_IGNORE
              # Never a boss in its room (24/1: the Lich teleports, each
              # jump away "out of reach"; ignored, the bot walked out and
              # never came back for the Laurel Sigil).
              and not (tuple(s.get("room") or ()) in navigator.BOSS_ROOMS
                       and tuple(s.get("room") or ()) not in self.nav.bosses_done)
              and not (dist < HURT_NEAR and frame - self.last_hurt < HURT_RECENT)
              # While a path leads to it keep going (a Ghost across a room
              # of walls, 13/4, has to be killed in time), up to a limit.
              and (frame - self.chase[1] > CHASE_GIVE_UP * 4
                   or self.path_toward(s, frame, target) is None)):
            # (Never an enemy close by, or one near while Ashley keeps
            # losing HP: the Minotaur knocks him back, so he gets no closer,
            # yet it is the fight.)
            self.ignored[target[0]] = frame + IGNORE_FRAMES
            self.log(frame, "enemy in slot %d out of reach (distance %d): ignored for now"
                     % (target[0], dist))
            self.chase = None
            return 0
        enemy_hp = sum(e[1] for e in enemies)
        self.last_dist = dist
        if self.keep is not None and (self.keep_zone is None
                                      or (s.get("room") or [None])[0] == self.keep_zone) \
                and target[2] >= self.keep_min_hp \
                and (self.keep_frames is None
                     or frame - self.keep_started.setdefault(target[0], frame) < self.keep_frames):
            self.attack_step = 0
            return self.hold_distance(dist, frame)

        # Can get no closer (a big enemy: the Minotaur's centre stays ~200
        # away) but it is near: attack from here anyway.
        # Not once 3 attacks in a row missed, until one hits (15/1: 12000
        # frames struck at air 150 away while a Skeleton hit back; 50/19:
        # goblins stepping about kept Ashley swinging from 200-300 away).
        stalled = (frame - self.chase[1] > STALL_ATTACK and dist < NEVER_IGNORE
                   and (self.miss_run < 3 or dist <= self.reach))
        # A target the blade barely hurts or cannot reach (50/10: a Goblin
        # Leader on a 384 ledge, 5-14 a hit, healing and paralysing Ashley
        # for 54000 frames): an attack spell, from where Ashley stands.
        if (self.art_job is None and self.attack_step == 0 and frame >= self.next_attack
                and dist <= SPELL_RANGE and self.undead(s, target[0])
                and HEAL_SPELL in set(s.get("learned") or [])
                and (s.get("mp") or [0])[0] >= HEAL_SPELL_MP * (1 + HEAL_RESERVE)
                and s.get("ui") == UI_FREE and s.get("delay", 1) == 0
                and not s.get("status", 0) & SILENT):
            # Heal hurts Undead (7399C.c func_800DC484, action 96): ~100 for
            # 6 MP (48/5: a Ghast, 125 HP, hit Ashley for 52-102 while the
            # spear found it at 25-57%).
            self.art_job = [frame, 0, None, target[0], "triangle"]
            self.stats["spells"] = self.stats.get("spells", 0) + 1
            self.log(frame, "casting Heal on the Undead in slot %d (distance %d, MP %s)"
                     % (target[0], dist, s.get("mp")))
        if (self.art_job is None and self.attack_step == 0 and frame >= self.next_attack
                and dist <= SPELL_RANGE
                and (weak(target) or self.crate_guard(s)
                     or (self.element_spell(s, target[0]) is not None and dist <= ELEMENT_SPELL_RANGE)
                     or (dist > self.reach and frame - self.chase[1] > CHASE_GIVE_UP))):
            row = self.attack_spell(s, target[0], dist)
            if row is not None:
                self.art_job = [frame, row, None, target[0], "circle"]
                self.stats["spells"] = self.stats.get("spells", 0) + 1
                self.log(frame, "casting an attack spell on slot %d (distance %d, MP %s)"
                         % (target[0], dist, s.get("mp")))
            elif (target[0] in self.untouchable and self.art_job is None and all(e[0] in self.untouchable for e in enemies)
                    and tuple(s.get("room") or ()) not in self.left_rooms
                    and not self.risk_blocks_hits(s)):
                # Only enemies the weapon almost never hits and no MP for a
                # spell (48/8: ~150 a hit on Ashley while he healed until he died):
                # leave them.
                self.left_rooms.add(tuple(s.get("room") or ()))
                self.nav.fights_open.add(tuple(s.get("room") or ()))
                self.nav.fights_skip.add(tuple(s.get("room") or ()))
                self.log(frame, "the weapon hardly hits slot %d and no MP for a spell: leaving the "
                         "enemies of zone %d room %d" % ((target[0],) + tuple(s["room"])))
        if self.art_job is not None and self.art_job[4] in ("circle", "triangle"):
            return self.art_attack(s, frame, target)
        if (self.art_job is None and target[2] >= SHIELD_FOE_HP and dist <= SPELL_RANGE
                and frame >= self.next_attack and self.attack_step == 0
                and self.spell_wanted(s, target) is not None):
            # A boss: Degenerate from where Ashley stands, first (50/6: the
            # Wyvern's breath killed him while he walked in and swapped
            # weapons; cast at once, he won).
            self.art_job = [frame, self.spell_wanted(s, target), None, target[0], "square"]
            self.degenerate_casts[target[0]] = self.degenerate_casts.get(target[0], 0) + 1
            self.log(frame, "casting Degenerate on the boss in slot %d (distance %d, MP %s)"
                     % (target[0], dist, s.get("mp")))
            return self.art_attack(s, frame, target)
        if dist <= self.reach or stalled:
            # Attack: circle opens the targeting sphere (the weapon's range),
            # circle confirms. An attack that hurts nobody means the target
            # was outside that sphere: close in further next time.
            if self.art_job is None and frame >= self.next_attack and self.attack_step == 0:
                row = self.spell_wanted(s, target)
                if row is not None:
                    self.art_job = [frame, row, None, target[0], "square"]
                    self.degenerate_casts[target[0]] = self.degenerate_casts.get(target[0], 0) + 1
                    self.log(frame, "casting Degenerate on slot %d (MP %s)" % (target[0], s.get("mp")))
                elif self.art_wanted(s, target) is not None:
                    self.art_job = [frame, self.art_wanted(s, target), None, target[0], "down"]
                    self.stats["arts"] = self.stats.get("arts", 0) + 1
                    self.log(frame, "break art level %d on slot %d (HP %s)" % (
                        self.art_job[1] + 1, target[0], s.get("hp")))
            if self.art_job is not None:
                return self.art_attack(s, frame, target)
            if frame >= self.next_attack:
                self.attack_step += 1
                if self.attack_step == 1:
                    self.stats["attacks"] += 1
                    self.attack_hp = enemy_hp
                    self.attack_from = (frame, dist)
                    self.attack_aimed = False
                    self.aim_down = 0
                    return buttons("circle")
                sphere = s.get("sphere")
                if sphere is None:
                    # No sphere in the state (the emulator bridge): confirm
                    # after a fixed delay, whatever the cursor is on.
                    if self.attack_step < 12:
                        return 0
                    if self.attack_step == 12:
                        self.confirm_frame = frame
                        return buttons("circle")
                else:
                    pad = self.aim(s, sphere, target, frame)
                    if pad is not None:
                        return pad
                self.attack_step = 0
                self.next_attack = frame + ATTACK_PERIOD
            elif self.attack_hp is not None and frame >= self.next_attack - 5:
                self.judge_attack(enemy_hp, frame)
            return 0

        # Walk toward the target, learning which D-pad direction works.
        self.attack_step = 0
        if self.attack_hp is not None:
            self.judge_attack(enemy_hp, frame)
        here_room = self.nav.rooms.get(tuple(s.get("room", ())))
        if self.nav.camera() is None and here_room is not None and here_room.traps:
            # No walking blind at it in a room with traps or pits (13/17):
            # leave it to the navigator, which learns the camera first.
            self.ignored[target[0]] = frame + IGNORE_FRAMES
            self.chase = None
            return 0
        if self.nav.camera() is not None:
            if (target[4] - ay > ENEMY_BELOW or frame - self.chase[1] > CHASE_PATH_AFTER
                    or (here_room is not None and here_room.traps)):
                # The enemy is below Ashley's ledge (the Minotaur in 12/0):
                # walking straight at him can slide along the edge, so follow
                # a path down to his tile (paths may drop from ledges). The
                # same when walking straight has not got closer for a while
                # (walls in between), and in a room with known traps or pits
                # (paths avoid them, a straight walk does not).
                pad = self.path_toward(s, frame, target)
                if pad is not None:
                    return pad
                if here_room is not None and here_room.traps:
                    # Only across a trap or pit (13/17: a Ghost over the
                    # hole; walking at it fell in until Ashley died).
                    self.ignored[target[0]] = frame + IGNORE_FRAMES
                    self.log(frame, "enemy in slot %d only reachable across a trap: ignored "
                             "for now" % target[0])
                    self.chase = None
                    return 0
            return self.nav.pad_toward(target[3] - ax, target[5] - az)
        if self.dir_start_dist is None:
            self.dir_start_dist, self.dir_since = dist, frame
        elif frame - self.dir_since >= TRY_FRAMES:
            if dist >= self.dir_start_dist - 8:  # not getting closer
                self.dir_index = (self.dir_index + 1) % len(DIRECTIONS)
            self.dir_start_dist, self.dir_since = dist, frame
        return buttons(*DIRECTIONS[self.dir_index])

    def path_toward(self, s, frame, target):
        """Next move of a navigator path from Ashley's tile to the target's
        tile or a tile next to it; None when the room is not mapped or no
        path exists."""
        room = self.nav.rooms.get(tuple(s.get("room", ())))
        if room is None or not room.w:
            return None
        here = self.nav.tile_of(s["pos"])
        tx, tz = int(target[3]) // 128, int(target[5]) // 128
        goals = [(tx + dx, tz + dz) for dx in (-1, 0, 1) for dz in (-1, 0, 1)]
        goals = [g for g in goals if room.walkable(*g)]
        # With the weapon drawn Ashley cannot jump: no jump steps (15/4: the
        # chase pushed into a 384 block for 2000 frames, a way round existed).
        self.nav.max_up = navigator.CLIMB
        try:
            path = (self.nav.safe_path(room, here, goals) if room.traps
                    else self.nav.find_path(room, here, goals))
        finally:
            self.nav.max_up = navigator.JUMP
        if path == [] and room.traps:
            # Already next to it: stay (the stalled attack strikes from
            # here). Walking straight at it by the camera estimate went
            # the wrong way, into the 15/8 torrent.
            return 0
        if not path or isinstance(path[0][0], str):
            return None  # none, or it starts with a cloudstone ride ("cs", i, k): not a chase step
        return self.nav.move_toward(s, frame, path[0][0] * 128 + 64, path[0][1] * 128 + 64)

    def hold_distance(self, dist, frame):
        """--keep-distance: stays about self.keep units from the nearest
        enemy without attacking (to see attacks used only at range), learning
        which D-pad direction moves away and which moves closer."""
        want = 1 if dist < self.keep - KEEP_BAND else -1 if dist > self.keep + KEEP_BAND else 0
        if want == 0:
            self.keep_want, self.keep_start_dist = 0, None
            return 0
        if want != self.keep_want or self.keep_start_dist is None:
            self.keep_want, self.keep_start_dist, self.keep_since = want, dist, frame
        elif frame - self.keep_since >= TRY_FRAMES:
            if (dist - self.keep_start_dist) * want < 8:  # not moving the right way
                self.keep_dir[want] = (self.keep_dir[want] + 1) % len(DIRECTIONS)
            self.keep_start_dist, self.keep_since = dist, frame
        return buttons(*DIRECTIONS[self.keep_dir[want]])

    def art_wanted(self, s, target):
        """A break art on a caster (the 50/19 Goblin Leaders heal their
        goblins and paralyse Ashley: they go first, and fast): the highest
        learned art of the weapon's category whose HP cost leaves Ashley
        above ART_HP_KEEP. Returns its index in the art list, or None."""
        arts, hp = s.get("arts"), s.get("hp")
        if (target[0] not in self.casters or not arts or not hp or s.get("ui") != UI_FREE
                or s.get("delay", 1) != 0 or s.get("status", 0) & PARALYSIS):
            return None
        learned = set(s.get("learned") or [])
        known = [a for a in ART_IDS[arts[0] % 10] if a in learned]
        ok = [k for k in range(len(known)) if hp[0] - ART_COST[k] > hp[1] * ART_HP_KEEP]
        return ok[-1] if ok else None

    @staticmethod
    def undead(s, slot):
        """State evasion entry [..., statuses, STR, class]: class 2 = Undead."""
        e = next((e for e in s.get("evasion") or [] if e[0] == slot), None)
        return e is not None and len(e) > 6 and e[6] == 2

    def element_mana(self, s):
        """True when an enemy alive is an elemental whose ELEMENT_SPELLS
        spell is learned, MP is short of it (plus the Heal reserve) and a
        mana item is held."""
        mp = (s.get("mp") or [0])[0]
        ids = {it[0] for it in s.get("items") or []}
        if not ids & set(MANA_ITEMS):
            return False
        for e in s.get("enemies") or []:
            sp = self.element_spell(s, e[0]) if e[1] > 0 else None
            if sp is not None and mp < sp[1] + HEAL_SPELL_MP * HEAL_RESERVE:
                return True
        return False

    def element_spell(self, s, slot):
        """(spell, MP) of ELEMENT_SPELLS for the enemy in slot, if learned."""
        name = next((n[1] for n in s.get("names") or [] if n[0] == slot), None)
        sp = ELEMENT_SPELLS.get(name)
        return sp if sp is not None and sp[0] in set(s.get("learned") or []) else None

    def attack_spell(self, s, slot=None, dist=None):
        """Row in the Warlock list (learned ones in WARLOCK_SPELLS order) of
        the costliest ATTACK_SPELLS spell Ashley can cast keeping MP for
        HEAL_RESERVE Heals (an elemental: its ELEMENT_SPELLS one), or None."""
        learned = set(s.get("learned") or [])
        mp = (s.get("mp") or [0])[0]
        if s.get("ui") != UI_FREE or s.get("delay", 1) != 0 or s.get("status", 0) & SILENT:
            return None
        spells = ATTACK_SPELLS
        el = self.element_spell(s, slot)
        if el is not None:
            if dist is not None and dist > ELEMENT_SPELL_RANGE:
                return None  # out of its reach: the area lands round Ashley
            spells = {el[0]: el[1]}
        can = [x for x, cost in spells.items()
               if x in learned and mp >= cost + HEAL_SPELL_MP * HEAL_RESERVE]
        if not can:
            return None
        best = max(can, key=lambda x: spells[x])
        return sum(1 for x in WARLOCK_SPELLS[:WARLOCK_SPELLS.index(best)] if x in learned)

    def room_chests(self, s):
        """The chests of Ashley's room (state "chests" comes with the room's
        data only: the navigator keeps them)."""
        r = self.nav.rooms.get(tuple((s.get("room") or [0, 0])[:2]))
        return s.get("chests") or (r.chests if r is not None else [])

    def sealed_chest(self, s):
        """(index, chest) of a chest near Ashley sealed by magic that Unlock
        may open, or None."""
        learned = set(s.get("learned") or [])
        clef = GRIMOIRE_CLEF in [i for i, _ in s.get("items") or []]
        if "pos" not in s or not (clef or (UNLOCK in learned and (s.get("mp") or [0])[0] >= UNLOCK_MP
                                           and not s.get("status", 0) & SILENT)):
            return None
        x, z = s["pos"][0] // TILE, s["pos"][2] // TILE
        room = tuple(s.get("room") or ())
        for j, c in enumerate(self.room_chests(s)):
            if (len(c) >= 10 and c[8] in (2, 3) and not c[7]
                    and self.unlock_tries.get((room, c[5]), 0) < UNLOCK_TRIES
                    and max(abs(c[0] - x), abs(c[1] - z)) <= UNLOCK_NEAR):
                return j, c
        return None

    def unlock(self, s, frame):
        """Unlock on a sealed chest next to Ashley: L2+Square, the spell's
        row, Circle, then the chest's entry in the sphere, Circle. Again
        until the lock is gone (UNLOCK_TRIES casts). Buttons, or None."""
        job = self.unlock_job
        if job is None:
            if s.get("ui") != UI_FREE or s.get("delay", 1) != 0:
                return None
            found = self.sealed_chest(s)
            if found is None or self.unlock_ready != (tuple(s.get("room") or ()), found[1][5]):
                return None
            j, c = found
            key = (tuple(s.get("room") or ()), c[5])
            self.unlock_ready = None
            if self.unlock_tries.get(key, 0) >= UNLOCK_TRIES - 1:
                self.nav.give_up_chest(s, frame, "still bound by magic after %d Unlocks" % UNLOCK_TRIES)
            if UNLOCK not in set(s.get("learned") or []) and self.misc_job is None:
                # Not learned yet: read Grimoire Clef at the chest (its
                # spell cast once there teaches it).
                self.unlock_tries[key] = self.unlock_tries.get(key, 0) + 1
                self.misc_job = {"item": GRIMOIRE_CLEF, "t0": frame, "press": frame, "phase": "open",
                                 "use": True, "target": 0x20 | j}
                self.log(frame, "chest %d bound by magic: reading Grimoire Clef at it" % c[5])
                return None
            self.unlock_tries[key] = self.unlock_tries.get(key, 0) + 1
            learned = set(s.get("learned") or [])
            row = sum(1 for x in SORCERER_SPELLS[:SORCERER_SPELLS.index(UNLOCK)] if x in learned)
            self.unlock_job = job = {"t0": frame, "j": j, "row": row, "picked": None,
                                     "chest": c[5], "aim": 0}
            self.log(frame, "chest %d sealed (lock %d): casting Unlock (try %d, MP %s)"
                     % (c[5], c[8], self.unlock_tries[key], s.get("mp")))
        if job["picked"] is None and not s.get("drawn"):
            # The spell lists open in battle mode only (L2 alone gave the
            # shortcut menu): draw the weapon, then start the clock once it
            # is out (UNLOCK_DRAWN frames).
            job["t0"] = frame + UNLOCK_DRAWN
            return buttons("circle") if frame % 30 < 4 and s.get("ui") == UI_FREE else 0
        t = frame - job["t0"]
        if t < 0:
            return 0
        c = next((c for c in self.room_chests(s) if c[5] == job["chest"]), None)
        if t > UNLOCK_WAIT or (c is not None and len(c) >= 10 and c[8] == 0
                               and s.get("ui") == UI_FREE and job["picked"] is not None):
            if c is not None and len(c) >= 10 and c[8] == 0:
                self.log(frame, "chest %d unlocked" % job["chest"])
                self.nav.chest_unsealed(tuple(s.get("room") or ()), job["chest"])
            self.unlock_job = None
            return buttons("cross") if s.get("ui") not in (UI_FREE, None) else 0
        if job["picked"] is None:
            if t < 24:
                # (Square once the shortcut screen is up: 146C.c, state 6.)
                return buttons("l2", "square") if 12 <= t < 16 else buttons("l2")
            lst = sorted(r for r in s.get("rows") or [] if r[0] >= 20)
            if t < 50 or len(lst) <= job["row"]:
                return 0
            cur = next((k for k, r in enumerate(lst) if r[2]), None)
            if cur is None:
                return 0
            if cur != job["row"]:
                job["on_row"] = None
                return buttons("down" if cur < job["row"] else "up") if t % 20 < 3 else 0
            if job.get("on_row") is None:
                job["on_row"] = frame
            if frame - job["on_row"] < 10:
                return 0
            job["picked"] = frame
            return buttons("circle")
        sphere = s.get("sphere")
        if s.get("ui") != UI_TARGET or not sphere or not sphere[1]:
            return 0
        if frame - job["aim"] < 8:
            return 0
        job["aim"] = frame
        want = 0x20 | job["j"]
        entries = sphere[1]
        sel = sphere[2] if len(sphere) > 2 else sphere[0]
        if sel == 255:
            return 0
        if not any(e[0] == want for e in entries):
            self.log(frame, "chest %d not in the Unlock sphere %s: given up" % (job["chest"], entries))
            self.unlock_tries[(tuple(s.get("room") or ()), job["chest"])] = UNLOCK_TRIES
            self.unlock_job = None
            return buttons("cross")
        if entries[sel][0] != want if sel < len(entries) else True:
            return buttons("down")
        return buttons("circle")

    def spell_wanted(self, s, target):
        """Degenerate (StrDown) on a caster or a strong enemy (STR >=
        DEGENERATE_STR) without it: the target's STR is
        its defending stat (146C.c mediatingStat = targetStats->strength):
        the 50/19 Goblin Leaders took 1-5 a hit from every weapon type.
        Returns its row in the Sorcerer list (learned ones in
        battleUi.c vs_battle_sorcererSpellIds order), or None."""
        learned = set(s.get("learned") or [])
        mp = s.get("mp") or [0, 0]
        ev = {e[0]: e for e in s.get("evasion") or []}
        e = ev.get(target[0])
        # MP for HEAL_RESERVE Heals stays: in 50/19 five recasts (StrDown
        # wears off) took 35 MP and Ashley died with no HP item and no MP.
        strong = e is not None and len(e) > 5 and e[5] >= DEGENERATE_STR
        if ((target[0] not in self.casters and not strong) or DEGENERATE not in learned
                or self.degenerate_casts.get(target[0], 0) >= DEGENERATE_TRIES
                or mp[0] < DEGENERATE_MP + HEAL_SPELL_MP * HEAL_RESERVE
                or s.get("ui") != UI_FREE or s.get("delay", 1) != 0 or e is None or len(e) < 5
                or e[4] & STR_DOWN or s.get("status", 0) & SILENT):
            return None
        return sum(1 for x in SORCERER_SPELLS[:SORCERER_SPELLS.index(DEGENERATE)] if x in learned)

    def art_attack(self, s, frame, target):
        """Runs a break art (exp/artsall.py) or a Sorcerer spell (art_job[4]
        "down" or "square"): L2+Down opens the art list (L2+Square the spells),
        the cursor goes to the art (state rows 20+), Circle picks it, then
        the target sphere is aimed like an attack (aim)."""
        start, want, picked = self.art_job[:3]
        t = frame - start
        if picked is None:
            if t < 12:
                return buttons("l2", self.art_job[4]) if 4 <= t < 8 else buttons("l2")
            lst = sorted(r for r in s.get("rows") or [] if r[0] >= 20)
            if t > 300:
                self.art_job = None
                self.next_attack = frame + ATTACK_PERIOD
                return buttons("cross")
            if t < 40 or len(lst) <= want:
                return 0
            cur = next((k for k, r in enumerate(lst) if r[2]), None)
            if cur is None:
                return 0
            if cur != want:
                self.art_on_row = None
                return buttons("down" if cur < want else "up") if t % 20 < 3 else 0
            # On the row for 10 frames first: the highlight ran ahead of the
            # cursor's slide (53/25: Circle picked Explosion, the row above
            # Flame Sphere, with the highlight already on Flame Sphere).
            if getattr(self, "art_on_row", None) is None:
                self.art_on_row = frame
            if frame - self.art_on_row < 10:
                return 0
            self.art_on_row = None
            self.art_job[2] = frame
            self.attack_step, self.attack_aimed, self.aim_down = 0, False, 0
            self.attack_hp = sum(e[1] for e in s.get("enemies", []))
            self.art_mp = (s.get("mp") or [0])[0]
            return buttons("circle")
        self.attack_step += 1
        sphere = s.get("sphere")
        pad = self.aim(s, sphere, target, frame) if sphere is not None else (
            buttons("circle") if self.attack_step == 40 else (0 if self.attack_step < 40 else None))
        if pad is not None:
            return pad
        if frame - picked < ART_WAIT:
            return 0  # the art plays out
        if s.get("ui") == UI_MENU and frame - picked < ART_WAIT + 120:
            # Still in the list: the pick did not take (50/19: Degenerate
            # with Ashley's head down; the menu stayed open until watch_stuck).
            return buttons("cross") if (frame - picked) % 20 < 3 else 0
        if self.art_job[4] == "circle":
            self.log(frame, "attack spell done: enemy HP %d -> %d, MP %s -> %s" % (
                self.attack_hp, sum(e[1] for e in s.get("enemies", [])),
                getattr(self, "art_mp", None), (s.get("mp") or [0])[0]))
        self.art_job = None
        self.attack_step = 0
        self.next_attack = frame + ATTACK_PERIOD
        return 0

    def aim(self, s, sphere, target, frame):
        """Attack steps after the sphere opened: wait for its target list
        (state "sphere": [chosen, [[actor, limb, hit %] ...], cursor],
        146C.c unk29C0; limb -1 = a spell or item target), move the cursor
        (255 while the list opens) with Down to the target's body part with
        the best hit chance and HP left, then confirm.
        Nothing in the sphere after SPHERE_WAIT steps: back out
        (the attack counts as out of reach). Returns buttons while busy,
        None when done."""
        if self.attack_aimed:
            return None
        entries = sphere[1]
        sel = sphere[2] if len(sphere) > 2 else sphere[0]  # the live cursor (unk298D)
        parts = [(i, e) for i, e in enumerate(entries) if e[1] >= 0 and 0 < e[0] < 16]
        mine = [e for _, e in parts if e[0] == target[0]]
        if (mine and self.art_job is None and s.get("ui") == UI_TARGET and sel != 255
                and max(e[2] for e in mine) < LOW_HIT and target[0] not in self.untouchable):
            # 48/8: 0-7% on every part (RISK 68); the bot swung and healed
            # through ~150 a hit until it died. Spells (or leave) instead.
            self.untouchable.add(target[0])
            self.untouch_risk = s.get("risk") or 0
            self.log(frame, "slot %d: weapon hit chance %d%% at best (RISK %s): spells only"
                     % (target[0], max(e[2] for e in mine), s.get("risk")))
        if not parts and self.art_job is not None:
            # A break art or spell targets whole enemies (limb -1, own hit %).
            parts = [(i, e) for i, e in enumerate(entries) if 0 < e[0] < 16]
        if s.get("ui") != UI_TARGET or not parts or self.attack_step < SPHERE_OPEN:
            if self.attack_step < SPHERE_WAIT:
                return 0
            self.attack_aimed = True
            return buttons("cross") if s.get("ui") == UI_TARGET else 0
        if frame - self.aim_press < 6:
            return 0
        if sel == 255 and self.attack_step < SPHERE_WAIT:
            return 0  # the list menu still opening (5BF94.c func_800C58F8)
        self.aim_press = frame
        mine = [p for p in parts if p[1][0] == target[0]] or parts
        # Hit chance times the part's HP left, up to PART_HP_CAP: a part
        # near 0 HP takes little damage (50/19: 2-3 a hit on a Goblin's
        # 9 HP part, 8-12 on its 110 HP head at the same 80%).
        limbs = {e[0]: e[3] for e in s.get("evasion") or []}
        def score(p):
            if p[1][1] < 0:
                return p[1][2] * PART_HP_CAP
            hp = limbs.get(p[1][0], [[PART_HP_CAP]] * 6)[p[1][1]][0] if p[1][1] < 6 else 0
            return p[1][2] * min(hp, PART_HP_CAP)
        best = max(mine, key=score)[0]
        # Down walks every entry once round (two display columns, in
        # their own order: D_800F4C70); Up wraps differently, not used.
        if sel != best and sel != 255 and self.aim_down < len(entries) + 1:
            self.aim_down += 1
            return buttons("down")
        self.attack_aimed = self.attack_targeted = True
        self.confirm_frame = frame
        return buttons("circle")

    def judge_attack(self, enemy_hp, frame):
        """After an attack: if no enemy lost HP, it missed (out of range).
        Not when it was confirmed on a target in the sphere: then it reached
        the game's hit roll (146C.c doesAttackHit), and HP can also stay
        level when the Goblin Leader heals."""
        if enemy_hp < self.attack_hp or self.attack_targeted:
            self.attack_targeted = False
            self.misses = self.miss_run = 0
        else:
            self.misses += 1
            self.miss_run += 1
            self.stats["missed_attacks"] += 1
            if self.misses >= MISSES_TO_SHRINK and self.reach > self.reach_floor:
                self.reach = max(self.reach_floor, int(self.reach * 0.75))
                self.misses = 0
                self.log(frame, "attacks miss: closing in to %d units" % self.reach)
        self.attack_hp = None

    def explore(self, s, frame):
        """Wanders the room: keeps a direction while it leads to unvisited
        tiles, turns when blocked or after a while, preferring directions
        not tried recently. Doors and stairs are taken by walking into them."""
        x, _, z = s["pos"]
        room = tuple(s.get("room", (0, 0)))
        tile = (room, x // TILE, z // TILE)
        if tile not in self.visited:
            self.visited.add(tile)
            self.stats["tiles_explored"] = len(self.visited)
        planned = self.nav.explore(s, frame)
        if planned is not None:
            return planned
        if tile not in self.visited:
            self.visited.add(tile)
            self.stats["tiles_explored"] = len(self.visited)
            self.explore_since = frame  # progress: keep going this way
        moved = self.last_pos is None or abs(x - self.last_pos[0]) + abs(z - self.last_pos[1]) > 2
        self.still_frames = 0 if moved else self.still_frames + 1
        self.last_pos = (x, z)
        if self.still_frames >= STUCK_FRAMES or frame - self.explore_since >= EXPLORE_TURN:
            # Blocked or nothing new for a while: turn by 90-180 degrees.
            self.explore_dir = (self.explore_dir + self.rng.choice((2, 3, 4, 5, 6))) % len(DIRECTIONS)
            self.explore_since, self.still_frames = frame, 0
        return buttons(*DIRECTIONS[self.explore_dir])


BOT_CLASS = Bot  # experiments (port/tools/bot_experiment.py) substitute their own


def open_fifo(path, mode, game):
    """Opens a FIFO end, which blocks until the game opens the other end.
    Returns None if the game exits first (bad disc, bad options...), so the
    bot cannot hang waiting for a writer that never comes."""
    result = {}
    opener = threading.Thread(target=lambda: result.update(f=open(path, mode)), daemon=True)
    opener.start()
    while opener.is_alive():
        opener.join(0.2)
        if opener.is_alive() and game.poll() is not None:
            # Open the other end ourselves to release the blocked open().
            other = os.O_WRONLY if "r" in mode else os.O_RDONLY
            fd = os.open(path, other | os.O_NONBLOCK)
            opener.join()
            os.close(fd)
            result["f"].close()
            return None
    return result["f"]


# Globals the emulator bridge reads (bot_state.c's), and the ELF holding each.
EMU_SYMBOLS = {"SLUS_010.40.elf": ["inGame", "vs_main_inventory", "vs_main_stateFlags", "VSync",
                                   "vs_main_actions", "vs_main_settings",
                                   "vs_main_inventoryIndices", "vs_main_artsStatus",
                                   "vs_main_artsPointsRequirements", "vs_main_actionsLearned"],
               # File statics of 58EC.c (the item lists' cursor), LOCAL
               # symbols; other statics share the name selectedRow (ABS).
               "MENU/MAINMENU.PRG.elf": ["itemsText", "selectedRow", "subMenuPage"],
               "MENU/MENU2.PRG.elf": ["firstAbility"],
               "BATTLE/BATTLE.PRG.elf": ["eventState", "D_800F196C", "D_800F55F8", "D_800F55F0",
                                         "vs_battle_actors", "D_800F4538", "vs_battle_spawnPoint",
                                         "vs_battle_menuState", "D_800F5230", "vs_battle_roomData",
                                         "D_800F45E0", "D_800F19CC", "vs_battle_menuItems"]}
EMU_DIR = os.path.join(ROOT, "build-pc", "qa", "emu")


def qa_learn_ids(spec):
    """--qa-learn "22-53,96" (or "all") as a list of action ids (the
    emulator bridge does what bot_state.c qa_learn does)."""
    ids = []
    for part in (spec or "").split(","):
        if "-" in part:
            a, b = part.split("-")
            ids += range(int(a), int(b) + 1)
        elif part.strip().isdigit():
            ids.append(int(part))
    return [i for i in ids if 0 < i < 256] or None


def emu_command(args, state_path, input_path):
    """Writes the bridge config into the emulator's directory and returns the
    PCSX-Redux command that plays the original game for the bot
    (port/tools/emu/bridge.lua). Addresses come from the PS1 build's ELFs
    (`make` first), offsets from the port (`vagrantstory --emu-layout`)."""
    addr = {}
    for elf, names in EMU_SYMBOLS.items():
        path = os.path.join(ROOT, "build", "data", elf)
        if not os.path.exists(path):
            sys.exit("PS1 build not found: %s (run make)" % path)
        out = subprocess.run([args.readelf, "-sW", path], capture_output=True, text=True,
                             check=True).stdout
        for line in out.splitlines():
            cols = line.split()
            if len(cols) >= 8 and cols[7] in names and cols[6] != "ABS":
                addr[cols[7]] = int(cols[1], 16)
        for n in names:
            if n not in addr and n.startswith("D_8"):
                addr[n] = int(n[2:], 16)  # unnamed data: the name is the address
    missing = [n for names in EMU_SYMBOLS.values() for n in names if n not in addr]
    if missing:
        sys.exit("symbols not found in the PS1 ELFs: %s" % ", ".join(missing))
    layout = json.loads(subprocess.run([args.exe, "--emu-layout"], capture_output=True,
                                       text=True, check=True).stdout)

    def lua(v):
        if isinstance(v, dict):
            return "{" + ", ".join('["%s"] = %s' % (k, lua(x)) for k, x in v.items()) + "}"
        if isinstance(v, list):
            return "{" + ", ".join(lua(x) for x in v) + "}"
        if isinstance(v, bool):  # before str(v): "True" would be an unset Lua global
            return "true" if v else "false"
        if isinstance(v, str):
            return json.dumps(v)  # a JSON string is a valid Lua string here
        return "nil" if v is None else str(v)

    shots = os.path.abspath(os.path.join(args.out, "frames")) if args.shots > 0 else None
    cfg = {"state": state_path, "input": input_path, "max_frames": args.frames,
           "shots_dir": shots, "shots_every": max(args.shots, 1),
           "shots_from": args.shots_from, "qa_arts_ready": args.qa_arts_ready, "qa_hp": args.qa_hp,
           "qa_learn": qa_learn_ids(args.qa_learn), "qa_mp": args.qa_mp, "qa_learn_all": bool(args.qa_learn and "all" in args.qa_learn),
           "qa_one_hit": bool(args.qa_one_hit),
           "ram_dump": os.path.abspath(args.emu_ram) if args.emu_ram else None,
           "layout": layout, "addr": addr}
    with open(os.path.join(EMU_DIR, "bridge_config.lua"), "w") as f:
        f.write("BRIDGE = %s\n" % lua(cfg))
    shutil.copy(os.path.join(ROOT, "port", "tools", "emu", "bridge.lua"), EMU_DIR)
    for f in args.emu_script:
        shutil.copy(f, EMU_DIR)
    # Relative paths: the emulator's command line breaks on paths with spaces.
    return [args.emu, "-cli", "-portable=.", "-noupdate", "-iso", "vs.cue", "-run",
            "-debugger", "-interpreter", "-dofile", "bridge_config.lua", "-dofile", "bridge.lua"] + \
        [x for f in args.emu_script for x in ("-dofile", os.path.basename(f))]


def raise_interrupt(signum, frame):
    """SIGTERM handler: behave like Ctrl+C so cleanup code runs."""
    raise KeyboardInterrupt


def resolve_backtrace(exe, log_path):
    """Source lines for the addresses in the game's crash backtrace."""
    addrs, in_bt = [], False
    with open(log_path, errors="replace") as f:
        for line in f:
            if "fatal signal" in line:
                in_bt = True
            elif in_bt and "[0x" in line:
                addrs.append(line.split("[")[-1].split("]")[0])
    if not addrs:
        return []
    out = subprocess.run(["addr2line", "-f", "-i", "-e", exe] + addrs,
                         capture_output=True, text=True).stdout.split("\n")
    return [l.replace(ROOT + "/", "") for l in out if l and l != "??" and l != "??:0"]


def main():
    p = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    p.add_argument("--frames", type=int, default=20000)
    p.add_argument("--exe", default=os.path.join(ROOT, "build-pc", "vagrantstory"))
    p.add_argument("--out", default=os.path.join(ROOT, "build-pc", "qa", "bot"))
    p.add_argument("--realtime", action="store_true", help="run on the host clock")
    p.add_argument("--window", action="store_true",
                   help="show the game in a window with sound while the bot plays "
                        "(real time, so runs are not reproducible)")
    p.add_argument("game_args", nargs="*",
                   help="extra arguments for the game (after --), e.g. -- --dither")
    p.add_argument("--save", metavar="CARD",
                   help="save at the first save point to file 1 of this memory card "
                        "image (also inserted in slot 1)")
    p.add_argument("--save-room", metavar="ZONE/ROOM",
                   help="with --save: save only on the save point of this room "
                        "(e.g. 9/17), found by walking the room")
    p.add_argument("--save-every", action="store_true",
                   help="with --save: save again on the save point of each new room, "
                        "and keep a copy of the card per room (OUT/card-ZONE-ROOM.mcd)")
    p.add_argument("--save-after", type=int, default=0, metavar="FRAME",
                   help="with --save: save only from this frame on (e.g. on the way back "
                        "from a boss)")
    p.add_argument("--goal-room", metavar="ZONE/ROOM",
                   help="only walk to this known room (e.g. 43/0, the Magic Hammer "
                        "workshop) the shortest way, and stay there; several, comma "
                        "separated: one after the other (50/17,50/13: the boss, then "
                        "back to the save point)")
    p.add_argument("--load", metavar="CARD",
                   help="continue from the save on this memory card image (inserted in "
                        "slot 1) instead of starting a New Game")
    p.add_argument("--fast", action="store_true",
                   help="test mode: the game skips drawing except before screenshots "
                        "(about 10x faster; game, sound and timing unchanged)")
    p.add_argument("--qa-one-hit", action="store_true",
                   help="QA only (cheat): enemies' HP held at 1, any hit kills (port only)")
    p.add_argument("--qa-mp", type=int, metavar="N",
                   help="QA only (cheat): Ashley's max and current MP set to N (port and emulator)")
    p.add_argument("--qa-learn", metavar="LIST",
                   help="QA only (cheat): these action ids are learned, e.g. 22-53,96 (spells, "
                        "abilities, break arts 184-223) or all (port and emulator)")
    p.add_argument("--qa-arts-ready", action="store_true",
                   help="QA only: the next kill that counts teaches the next break art of "
                        "the equipped weapon type (port and emulator)")
    p.add_argument("--qa-hp", type=int, metavar="N",
                   help="QA only: Ashley's max and current HP set to N (to measure the "
                        "whole damage of attacks that would kill him; port and emulator)")
    p.add_argument("--qa-hp-room", metavar="ZONE/ROOM",
                   help="QA only: --qa-hp only in this room (port only); Ashley's real "
                        "max HP comes back when he leaves it")
    p.add_argument("--run-past", metavar="ZONE/ROOM:ZONE/ROOM", action="append", default=[],
                   help="QA: on entering the first room, walk straight to the second one "
                        "(no fights or menus, like a time challenge)")
    p.add_argument("--keep-distance", type=int, metavar="UNITS",
                   help="in fights, keep about this distance from the nearest enemy and "
                        "never attack (to see attacks enemies use only at range)")
    p.add_argument("--keep-zone", type=int, metavar="ZONE",
                   help="--keep-distance only in this zone; fight normally elsewhere "
                        "(e.g. 6: reach the dragon from New Game, then watch its breath)")
    p.add_argument("--keep-min-hp", type=int, default=0, metavar="HP",
                   help="--keep-distance only from enemies with at least this max HP (a "
                        "boss: zone 17's first room has 100 HP enemies, its dragon 477)")
    p.add_argument("--chain-risk-max", type=int, metavar="N",
                   help="chain attacks only below this RISK (default %d)" % CHAIN_RISK_MAX)
    p.add_argument("--rest-risk", type=int, metavar="N",
                   help="out of fights, stand still until RISK is at most N (damage "
                        "taken grows with RISK: the Wyvern's breath)")
    p.add_argument("--keep-frames", type=int, metavar="N",
                   help="--keep-distance for N frames per enemy, then fight it normally "
                        "(watch a boss's specials, then go on)")
    p.add_argument("--nav-memory", metavar="FILE",
                   help="load what the navigator knows (rooms, door links) from FILE if it "
                        "exists, and save it there at the end (for runs from a save state)")
    p.add_argument("--record", action="store_true",
                   help="write every frame's game state to OUT/states.jsonl (to compare "
                        "two runs, e.g. with and without --fast)")
    p.add_argument("--emu", nargs="?", const=os.path.join(EMU_DIR, "pcsx-redux"), metavar="PCSX",
                   help="play the original game in PCSX-Redux instead of the port (for "
                        "comparisons; set up in build-pc/qa/emu, see port/tools/emu/bridge.lua)")
    # Extra Lua run after the bridge (experiment breakpoints; the bridge's
    # BRIDGE table, PCSX and the ELF addresses in BRIDGE.addr are available).
    p.add_argument("--emu-script", action="append", default=[], help=argparse.SUPPRESS)
    p.add_argument("--emu-ram", metavar="FILE",
                   help="with --emu: write the PS1 RAM to FILE every 30 frames (the editor's PS1 column)")
    p.add_argument("--readelf", default=os.path.expanduser(
        "~/.local/opt/mipsel/bin/mipsel-linux-gnu-readelf"), help=argparse.SUPPRESS)
    p.add_argument("--shots", type=int, default=0, metavar="N",
                   help="save a screenshot every N frames in OUT/frames (PPM)")
    p.add_argument("--shots-from", type=int, default=0, metavar="F",
                   help="with --shots: only from frame F on")
    args = p.parse_args()
    if not os.access(args.exe, os.X_OK):
        sys.exit("game executable not found: %s (build it first)" % args.exe)
    os.makedirs(args.out, exist_ok=True)
    guard.check_space(args.out)

    pipes = tempfile.mkdtemp(prefix="vs-bot-")
    state_path, input_path = os.path.join(pipes, "state"), os.path.join(pipes, "input")
    os.mkfifo(state_path)
    os.mkfifo(input_path)
    log_path = os.path.join(args.out, "game.log")
    if args.shots > 0:
        frames_dir = os.path.join(args.out, "frames")
        shutil.rmtree(frames_dir, ignore_errors=True)
        os.makedirs(frames_dir)  # the game does not create it
    cmd = [args.exe, "--max-frames", str(args.frames),
           "--bot-state", state_path, "--bot-input", input_path]
    if not args.window:
        cmd.insert(1, "--headless")
        if not args.realtime:
            cmd.insert(2, "--deterministic")  # needs --headless
    if args.shots > 0:
        cmd += ["--dump-frames", frames_dir, "--dump-every", str(args.shots)]
        if args.shots_from:
            cmd += ["--dump-from", str(args.shots_from)]
    if args.fast:
        if args.window or args.realtime:
            sys.exit("--fast needs the deterministic headless mode (no --window/--realtime)")
        cmd.append("--fast")
    if args.qa_arts_ready:
        cmd.append("--qa-arts-ready")
    if args.qa_learn:
        cmd += ["--qa-learn", args.qa_learn]
    if args.qa_mp:
        cmd += ["--qa-mp", str(args.qa_mp)]
    if args.qa_one_hit:
        cmd += ["--qa-one-hit"]
    if args.qa_hp:
        cmd += ["--qa-hp", str(args.qa_hp)]
    if args.qa_hp_room:
        if args.emu:
            sys.exit("--qa-hp-room is port only")
        cmd += ["--qa-hp-room", args.qa_hp_room]
    if args.save and args.load:
        if os.path.abspath(args.save) == os.path.abspath(args.load):
            sys.exit("--save and --load: give two different card files")
        shutil.copyfile(args.load, args.save)  # never write the input card
    if args.save or args.load:
        cmd += ["--memcard1", args.save or args.load]
    cmd += args.game_args
    if args.emu:
        if args.fast or args.save or args.game_args:
            sys.exit("--emu: --fast, --save and game options are for the port only")
        cmd = emu_command(args, state_path, input_path)
        # The emulator reads its slot 1 card from its own directory.
        card = os.path.join(EMU_DIR, "memcard1.mcd")
        if args.load:
            shutil.copyfile(args.load, card)
        elif os.path.exists(card):
            # Like the port without --load: no save, so the title starts a
            # New Game (a card left by an earlier --load run preselects
            # Continue and the bot ends in the LOAD menu). PCSX-Redux makes a
            # blank card when the file is missing.
            os.remove(card)

    # A kill signal (e.g. from a QA script) unwinds like Ctrl+C, so the
    # finally blocks below stop the game instead of leaving it running.
    signal.signal(signal.SIGTERM, raise_interrupt)
    bot, start, last, game = BOT_CLASS(), time.time(), None, None
    bot.keep = args.keep_distance
    bot.keep_zone = args.keep_zone
    bot.keep_min_hp = args.keep_min_hp
    bot.rest_risk = args.rest_risk
    if args.chain_risk_max is not None:
        globals()["CHAIN_RISK_MAX"] = args.chain_risk_max
    bot.keep_frames = args.keep_frames
    bot.save_card = args.save
    # The emulator's card is its slot 1 file (the clear-data save check reads it).
    bot.read_card = os.path.join(EMU_DIR, "memcard1.mcd") if args.emu else None
    if args.save:
        bot.save_card_before = bot.card_bytes()
    if args.goal_room:
        goals = [tuple(int(v) for v in g.split("/")) for g in args.goal_room.split(",")]
        bot.nav.goal_room, bot.nav.goal_rooms = goals[0], goals[1:]
    bot.qa_hp = args.qa_hp
    if args.qa_hp_room:
        bot.qa_hp_room = tuple(int(v) for v in args.qa_hp_room.split("/"))
    for spec in args.run_past:
        a, b = (tuple(int(v) for v in x.split("/")) for x in spec.split(":"))
        TIME_CHALLENGES[a] = (None, b)
    if args.save_room:
        bot.save_room = tuple(int(v) for v in args.save_room.split("/"))
    bot.save_after = args.save_after
    if args.save_every:
        bot.save_every = args.out
    bot.load_card = args.load
    if args.nav_memory and os.path.exists(args.nav_memory):
        with open(args.nav_memory) as f:
            bot.nav.load(json.load(f))
    try:
        with open(log_path, "w") as log:
            game = subprocess.Popen(cmd, cwd=EMU_DIR if args.emu else ROOT, stdout=log, stderr=subprocess.STDOUT,
                                    preexec_fn=guard.limit_child)
            guard.watch(game, args.out)
            state = inp = None
            record = open(os.path.join(args.out, "states.jsonl"), "w") if args.record else None
            try:
                # Same open order as the game: state (read) first, then input.
                state = open_fifo(state_path, "r", game)
                inp = open_fifo(input_path, "w", game) if state else None
                if inp is None:
                    bot.log(-1, "the game exited before connecting (see game.log)")
                else:
                    prev = prev2 = 0
                    for line in state:
                        last = json.loads(line)
                        # Hold every new press at least 2 frames: the game
                        # reads the pad every other frame (30 Hz logic), so a
                        # 1-frame tap is lost half the time.
                        bot.held = bot.decide(last) | (prev & ~prev2)
                        prev2, prev = prev, bot.held
                        inp.write("%d\n" % bot.held)
                        if record is not None:
                            # The state plus the buttons the bot answered.
                            record.write(line.rstrip("\n")[:-1] + ',"sent":%d}\n' % bot.held)
                        inp.flush()
                        if bot.stop_reason:
                            break
            except (BrokenPipeError, json.JSONDecodeError) as e:
                bot.log(last["frame"] if last else -1, "link error: %s" % e)
            finally:
                if record is not None:
                    record.close()
                for f in (inp, state):
                    if f is not None:
                        try:
                            f.close()
                        except BrokenPipeError:
                            pass
            if bot.stop_reason:
                game.terminate()
                bot.log(last["frame"], "run stopped: %s" % bot.stop_reason)
            code = game.wait()
            if bot.stop_reason:
                code = 0
    except KeyboardInterrupt:
        # Ctrl+C or a timeout's SIGTERM: still write the report (a 3500 s
        # timeout left nothing to read but a traceback).
        code = "interrupted"
        signal.signal(signal.SIGTERM, signal.SIG_IGN)
    finally:
        if game is not None and game.poll() is None:
            game.terminate()  # never leave a game window behind
            try:
                game.wait(5)
            except subprocess.TimeoutExpired:
                game.kill()
        for path in (state_path, input_path):
            if os.path.exists(path):
                os.remove(path)
        os.rmdir(pipes)

    if args.nav_memory:
        with open(args.nav_memory, "w") as f:
            json.dump(bot.nav.dump(), f)
    frames = last["frame"] + 1 if last else 0
    result = {"command": cmd, "exit_code": code, "frames": frames,
              "wall_seconds": round(time.time() - start, 1), "stats": bot.stats,
              "events": bot.events, "last_state": last,
              "backtrace": resolve_backtrace(args.exe, log_path) if code not in (0, None, "interrupted") else []}
    with open(os.path.join(args.out, "report.json"), "w") as f:
        json.dump(result, f, indent=2)
    s = bot.stats
    lines = ["# Combat bot report", "",
             "- result: %s after %d frames (%.0f s)" % (
                 "OK" if code == 0 else "game exited with code %s" % code, frames, result["wall_seconds"]),
             "- fights: %d, kills: %d, deaths: %d" % (s["fights"], s["kills"], s["deaths"]),
             "- attacks: %d, damage dealt: %d, damage taken: %d" % (
                 s["attacks"], s["damage_dealt"], s["damage_taken"]),
             "- heals: %d (+%d HP), failed heal attempts: %d, RISK lowered: %d" % (
                 s["heals"], s["hp_healed"], s["heals_failed"], s["risk_lowered"]),
             "- attacks that hit nobody: %d, final reach: %d units" % (
                 s["missed_attacks"], bot.reach),
             "- rooms entered: %d, floor tiles explored: %d" % (s["rooms"], s["tiles_explored"]),
             "- chain inputs: %d, chain links: %d" % (s["chain_inputs"], s["chain_links"]),
             "- defense inputs: %d, successful defenses: %d" % (s["defense_inputs"], s["defenses"]),
             "", "## Events", ""] + ["- " + e for e in
                                     sorted(bot.events, key=lambda e: int(e.split(":")[0]))]
    if result["backtrace"]:
        lines += ["", "## Crash backtrace", "", "```"] + result["backtrace"] + ["```"]
    with open(os.path.join(args.out, "report.md"), "w") as f:
        f.write("\n".join(lines) + "\n")
    print("[bot] %s: %d frames, %d fights, %d kills, %d deaths -> %s" % (
        "OK" if code == 0 else "exit %s" % code, frames, s["fights"], s["kills"], s["deaths"],
        os.path.join(args.out, "report.md")))
    sys.exit(0 if code == 0 else 130 if code == "interrupted" else 1)


if __name__ == "__main__":
    main()
