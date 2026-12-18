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
import json
import math
import os
import subprocess
import sys
import tempfile
import threading
import time

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))

# PC_BTN_* bits (port/include/psxsys/pc_pad.h).
BTN = {"circle": 1 << 5, "cross": 1 << 6, "start": 1 << 11, "up": 1 << 12,
       "right": 1 << 13, "down": 1 << 14, "left": 1 << 15}
# The 8 D-pad directions, in rotation order (used by the direction search).
DIRECTIONS = [("up",), ("up", "right"), ("right",), ("down", "right"),
              ("down",), ("down", "left"), ("left",), ("up", "left")]

NEW_GAME_FRAME = 1760   # title screen accepts Start from here
START_RETRY = 600       # frames between Start presses while still on the title
REACH = 330             # world units: attacks landed from about this far
ATTACK_PERIOD = 45      # frames between attack attempts
TRY_FRAMES = 12         # frames to hold a direction before judging it
MIN_FIGHT_FRAMES = 30   # shorter "fights" are scene-transition noise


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
                      "deaths": 0, "fights": 0, "frames_in_fight": 0}
        self.events = []
        self.in_fight = False
        self.fight_start = self.fight_enemies = 0

    def log(self, frame, text):
        self.events.append("%d: %s" % (frame, text))

    def track(self, s, frame):
        """Bookkeeping: damage, kills, deaths, fight start/end."""
        hp = s.get("hp")
        if hp:
            if self.last_ashley_hp is not None and hp[0] < self.last_ashley_hp:
                self.stats["damage_taken"] += self.last_ashley_hp - hp[0]
            if hp[0] == 0 and (self.last_ashley_hp or 0) > 0:
                self.stats["deaths"] += 1
                self.log(frame, "Ashley died")
            self.last_ashley_hp = hp[0]
        alive = 0
        for slot, ehp, emax, *_ in s.get("enemies", []):
            prev = self.last_hp.get(slot)
            if prev is not None and ehp < prev:
                self.stats["damage_dealt"] += prev - ehp
                if ehp == 0:
                    self.stats["kills"] += 1
                    self.log(frame, "enemy in slot %d defeated" % slot)
            self.last_hp[slot] = ehp
            alive += ehp > 0
        fight = s.get("in_game") == 1 and s.get("event") != 4 and alive > 0
        if fight and not self.in_fight:
            self.fight_start, self.fight_enemies = frame, alive
        if not fight and self.in_fight:
            # Enemies are briefly visible outside fights during scene
            # transitions: only count fights that last a moment.
            if frame - self.fight_start >= MIN_FIGHT_FRAMES:
                self.stats["fights"] += 1
                self.log(self.fight_start, "fight started: %d enemies" % self.fight_enemies)
                self.log(frame, "fight over after %d frames" % (frame - self.fight_start))
        self.in_fight = fight
        self.stats["frames_in_fight"] += fight

    def decide(self, s):
        frame = s["frame"]
        self.track(s, frame)
        # Title screen and anything before the game proper.
        if not s.get("in_game"):
            # Retry in case the title was not taking input yet (e.g. with
            # --realtime the timing differs from run to run).
            late = frame - NEW_GAME_FRAME
            return buttons("start") if late >= 0 and late % START_RETRY < 4 else 0
        enemies = [e for e in s.get("enemies", []) if e[1] > 0 and e[3] is not None]
        if s.get("event") == 4 or not enemies or "pos" not in s:
            # Cutscene, dialogue or exploration without enemies: advance.
            return buttons("circle") if frame % 90 < 4 else 0
        if not s.get("drawn"):
            return buttons("circle") if frame % 30 < 4 else 0

        ax, _, az = s["pos"]
        target = min(enemies, key=lambda e: math.hypot(e[3] - ax, e[5] - az))
        dist = math.hypot(target[3] - ax, target[5] - az)

        if dist <= REACH:
            # Attack: circle opens the targeting sphere, circle confirms.
            if frame >= self.next_attack:
                self.attack_step += 1
                if self.attack_step == 1:
                    self.stats["attacks"] += 1
                    return buttons("circle")
                if self.attack_step < 12:
                    return 0
                if self.attack_step == 12:
                    return buttons("circle")
                self.attack_step = 0
                self.next_attack = frame + ATTACK_PERIOD
            return 0

        # Walk toward the target, learning which D-pad direction works.
        self.attack_step = 0
        if self.dir_start_dist is None:
            self.dir_start_dist, self.dir_since = dist, frame
        elif frame - self.dir_since >= TRY_FRAMES:
            if dist >= self.dir_start_dist - 8:  # not getting closer
                self.dir_index = (self.dir_index + 1) % len(DIRECTIONS)
            self.dir_start_dist, self.dir_since = dist, frame
        return buttons(*DIRECTIONS[self.dir_index])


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
    args = p.parse_args()
    if not os.access(args.exe, os.X_OK):
        sys.exit("game executable not found: %s (build it first)" % args.exe)
    os.makedirs(args.out, exist_ok=True)

    pipes = tempfile.mkdtemp(prefix="vs-bot-")
    state_path, input_path = os.path.join(pipes, "state"), os.path.join(pipes, "input")
    os.mkfifo(state_path)
    os.mkfifo(input_path)
    log_path = os.path.join(args.out, "game.log")
    cmd = [args.exe, "--headless", "--max-frames", str(args.frames),
           "--bot-state", state_path, "--bot-input", input_path]
    if not args.realtime:
        cmd.insert(2, "--deterministic")

    bot, start, last = Bot(), time.time(), None
    try:
        with open(log_path, "w") as log:
            game = subprocess.Popen(cmd, cwd=ROOT, stdout=log, stderr=subprocess.STDOUT)
            state = inp = None
            try:
                # Same open order as the game: state (read) first, then input.
                state = open_fifo(state_path, "r", game)
                inp = open_fifo(input_path, "w", game) if state else None
                if inp is None:
                    bot.log(-1, "the game exited before connecting (see game.log)")
                else:
                    for line in state:
                        last = json.loads(line)
                        inp.write("%d\n" % bot.decide(last))
                        inp.flush()
            except (BrokenPipeError, json.JSONDecodeError) as e:
                bot.log(last["frame"] if last else -1, "link error: %s" % e)
            finally:
                for f in (inp, state):
                    if f is not None:
                        try:
                            f.close()
                        except BrokenPipeError:
                            pass
            code = game.wait()
    finally:
        for path in (state_path, input_path):
            if os.path.exists(path):
                os.remove(path)
        os.rmdir(pipes)

    frames = last["frame"] + 1 if last else 0
    result = {"command": cmd, "exit_code": code, "frames": frames,
              "wall_seconds": round(time.time() - start, 1), "stats": bot.stats,
              "events": bot.events, "last_state": last,
              "backtrace": resolve_backtrace(args.exe, log_path) if code not in (0, None) else []}
    with open(os.path.join(args.out, "report.json"), "w") as f:
        json.dump(result, f, indent=2)
    s = bot.stats
    lines = ["# Combat bot report", "",
             "- result: %s after %d frames (%.0f s)" % (
                 "OK" if code == 0 else "game exited with code %s" % code, frames, result["wall_seconds"]),
             "- fights: %d, kills: %d, deaths: %d" % (s["fights"], s["kills"], s["deaths"]),
             "- attacks: %d, damage dealt: %d, damage taken: %d" % (
                 s["attacks"], s["damage_dealt"], s["damage_taken"]),
             "", "## Events", ""] + ["- " + e for e in
                                     sorted(bot.events, key=lambda e: int(e.split(":")[0]))]
    if result["backtrace"]:
        lines += ["", "## Crash backtrace", "", "```"] + result["backtrace"] + ["```"]
    with open(os.path.join(args.out, "report.md"), "w") as f:
        f.write("\n".join(lines) + "\n")
    print("[bot] %s: %d frames, %d fights, %d kills, %d deaths -> %s" % (
        "OK" if code == 0 else "exit %s" % code, frames, s["fights"], s["kills"], s["deaths"],
        os.path.join(args.out, "report.md")))
    sys.exit(0 if code == 0 else 1)


if __name__ == "__main__":
    main()
