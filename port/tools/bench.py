#!/usr/bin/env python3
"""What the game costs, scene by scene: to compare two builds or the price of each option.

  bench.py --exe build/vagrantstory --out DIR                 the usual options, both renderers
  bench.py ... --exe OLD --exe NEW                            two builds, in turn
  bench.py ... --options                                      also: each option switched off
  bench.py ... --card CARD.mcd                                also: that save's room, and the menu there
  bench.py ... --pace                                         at the game's own speed: how busy the graphics card is

Without --pace the game runs as fast as it can. "time": time per picture of
the game (it shows 30 a second: 33.3 ms each). "cpu" and "gpu": the processor's
and the graphics card's own time in it. Needs the disc image; draws off the
screen. Close other games first, and compare only runs of the same session."""
import argparse
import glob
import hashlib
import os
import statistics
import subprocess
import sys
import time

TOOLS = os.path.dirname(os.path.abspath(__file__))
SCENES = {  # the scripted New Game (bot.py): state at, first and last frame measured
    "camera flight": (2500, 2520, 2800),
    "seated figure": (3870, 3895, 3960),
    "bubbles": (3650, 3680, 3860),
    "crowd": (12180, 12200, 12700),
    "dragon": (17900, 17920, 18400),
}
OPTIONS = {  # name: its arguments
    "scale": ["--scale", "6"],
    "antialias": ["--antialias", "4"],
    "filter": ["--texture-filter", "trilinear"],
    "anisotropy": ["--anisotropy", "16"],
    "steady": ["--steady-textures"],
    "smooth text": ["--smooth-text"],
    "shape": ["--aspect", "16:9", "--hud-4-3"],
}
PARTS = ["draw", "blur", "copy", "upload", "picture"]
PRESS = ",".join(f"{f}:circle/3" for f in range(660, 19000, 60))


def make_states(exe, out, cards):
    """Save states only load in the build that wrote them: one set per build."""
    with open(exe, "rb") as f:
        folder = os.path.join(out, hashlib.sha1(f.read()).hexdigest()[:12])
    os.makedirs(folder, exist_ok=True)
    scenes, jobs = {}, []
    env = dict(os.environ, SDL_VIDEO_DRIVER="offscreen", SDL_AUDIO_DRIVER="dummy")
    for name, (at, first, last) in SCENES.items():
        state = os.path.join(folder, f"{at}.vss")
        scenes[name] = (state, first, last, ["--press", PRESS])
        if not os.path.exists(state):
            jobs.append([sys.executable, os.path.join(TOOLS, "bot.py"), "--fast", "--exe", exe, "--frames", str(at + 1),
                         "--out", os.path.join(folder, f"bot-{at}"), "--", "--save-state-at", str(at), state])
    for card in cards:
        name = os.path.splitext(os.path.basename(card))[0]
        state = os.path.join(folder, f"card-{name}.vss")
        scenes[f"room {name}"] = (state, 3820, 4200, [])
        scenes[f"menu {name}"] = (state, 3860, 4200, ["--press", "3810:triangle/3"])
        if not os.path.exists(state):
            jobs.append([sys.executable, os.path.join(TOOLS, "bot.py"), "--fast", "--exe", exe, "--load", card, "--frames",
                         "3601", "--out", os.path.join(folder, f"bot-{name}"), "--", "--save-state-at", "3600", state + ".0"])
    running = [subprocess.Popen(j, env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL) for j in jobs]
    for r in running:
        r.wait()
    for card in cards:  # menus the bot had open are closed
        state = os.path.join(folder, f"card-{os.path.splitext(os.path.basename(card))[0]}.vss")
        if not os.path.exists(state):
            subprocess.run([exe, "--headless", "--deterministic", "--load-state", state + ".0", "--press",
                            ",".join(f"{f}:cross" for f in range(3610, 3700, 20)), "--save-state-at", "3800", state,
                            "--max-frames", "3801"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    missing = [n for n, scene in scenes.items() if not os.path.exists(scene[0])]
    if missing:
        sys.exit(f"{exe}: no state could be made for {', '.join(missing)} (see {folder})")
    return scenes


def gpu_busy(pid):
    """Intel's xe driver: this program's use of the 3D engine (its cycles, all cycles)."""
    best = None
    for path in glob.glob(f"/proc/{pid}/fdinfo/*"):
        try:
            with open(path) as f:
                d = dict(line.split(":", 1) for line in f if ":" in line)
        except OSError:
            continue
        if "drm-cycles-rcs" in d:
            v = int(d["drm-cycles-rcs"]), int(d["drm-total-cycles-rcs"])
            best = max(best, v) if best else v
    return best


def run(exe, renderer, scene, options, out, pace):
    state, first, last, extra = scene
    times = os.path.join(out, "times.txt")
    if os.path.exists(times):
        os.remove(times)
    args = [exe, "--times", times, "--no-settings", "--memcard1", "none", "--load-state", state, "--max-frames", str(last + 5),
            f"--{renderer}"] + sum(options.values(), []) + extra
    if not pace:
        args.append("--deterministic")
    env = dict(os.environ, SDL_VIDEO_DRIVER="offscreen", SDL_AUDIO_DRIVER="dummy")
    p = subprocess.Popen(args, env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    busy, end = [], time.time() + 90
    while p.poll() is None:
        if pace and (b := gpu_busy(p.pid)):
            busy.append((time.monotonic_ns(),) + b)
        time.sleep(0.05)
        if time.time() > end:
            p.kill()
    with open(times) as f:
        lines = [line.split() for line in f]
    shown = [tuple(map(int, l[1:])) for l in lines if l[0] == "P" and first <= int(l[1]) <= last]
    gpu = [tuple(map(int, l[1:])) for l in lines if l[0] == "G"]
    gpu = gpu[max(0, first - int(lines[0][1])):]  # one line per picture, from the state on
    steps = [(b[1] - a[1] - (b[2] - a[2])) / 1e6 for a, b in zip(shown, shown[1:])]
    if not steps or not gpu:
        return None
    result = {
        "time": statistics.mean(steps),
        "99%": sorted(steps)[int(0.99 * len(steps))],
        "worst": max(steps),
        "cpu": (shown[-1][3] - shown[0][3]) / 1e6 / len(steps),
        "gpu": statistics.mean(sum(g[:5]) for g in gpu) / 1e6,
        "gpu 99%": sorted(sum(g[:5]) for g in gpu)[int(0.99 * len(gpu))] / 1e6,
        "batches": statistics.mean(g[5] for g in gpu),
        "passes": statistics.mean(g[6] for g in gpu),
    }
    for i, part in enumerate(PARTS):
        result[part] = statistics.mean(g[i] for g in gpu) / 1e6
    inside = [b for b in busy if shown[0][1] <= b[0] <= shown[-1][1]]
    if len(inside) > 2:
        result["busy"] = 100 * (inside[-1][1] - inside[0][1]) / (inside[-1][2] - inside[0][2])
    result["rate"] = len(steps) / ((shown[-1][1] - shown[0][1]) / 1e9)
    return result


def main():
    a = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    a.add_argument("--exe", action="append", required=True)
    a.add_argument("--out", required=True)
    a.add_argument("--renderer", action="append", choices=["vulkan", "gl"])
    a.add_argument("--scene", action="append")
    a.add_argument("--card", action="append", default=[])
    a.add_argument("--runs", type=int, default=3)
    a.add_argument("--options", action="store_true")
    a.add_argument("--without", action="append", default=[], choices=OPTIONS)
    a.add_argument("--set", action="append", default=[], metavar="NAME=VALUE", help="scale=8, antialias=8 ...")
    a.add_argument("--pace", action="store_true")
    a = a.parse_args()
    os.makedirs(a.out, exist_ok=True)
    usual = {n: v for n, v in OPTIONS.items() if n not in a.without}
    for s in a.set:
        name, value = s.split("=")
        usual[name] = [OPTIONS[name][0], value]
    kinds = {"": usual}
    if a.options:
        kinds.update({f"without {n}": {k: v for k, v in usual.items() if k != n} for n in usual})
    states = {exe: make_states(os.path.abspath(exe), a.out, a.card) for exe in a.exe}
    print(f"{'renderer':8} {'scene':16} {'':20}    time   99%  worst |   cpu |   gpu   99% ="
          + "".join(f"{p:>8}" for p in PARTS) + " | batches passes" + (" | busy  a second" if a.pace else ""))
    for renderer in a.renderer or ["vulkan", "gl"]:
        for scene in states[a.exe[0]]:
            if a.scene and scene not in a.scene:
                continue
            series = [(e, k) for e in a.exe for k in kinds]
            got = {s: [] for s in series}
            for i in range(a.runs):
                for e, k in series if i % 2 else series[::-1]:
                    r = run(os.path.abspath(e), renderer, states[e][scene], kinds[k], a.out, a.pace)
                    if r:
                        got[e, k].append(r)
            for (e, k), rs in got.items():
                if not rs:
                    print(f"{renderer:8} {scene:16} {k:20} did not run")
                    continue
                m = {n: statistics.median(r.get(n, 0) for r in rs) for n in rs[0]}
                label = (f"[{a.exe.index(e) + 1}] " if len(a.exe) > 1 else "") + k
                print(f"{renderer:8} {scene:16} {label:20} {m['time']:7.2f} {m['99%']:5.1f} {m['worst']:6.1f} | {m['cpu']:5.2f} |"
                      f" {m['gpu']:5.2f} {m['gpu 99%']:5.1f} =" + "".join(f"{m[p]:8.2f}" for p in PARTS)
                      + f" | {m['batches']:7.0f} {m['passes']:6.0f}"
                      + (f" | {m.get('busy', 0):4.1f}% {m['rate']:5.2f}" if a.pace else ""), flush=True)


if __name__ == "__main__":
    main()
