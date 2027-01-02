#!/usr/bin/env python3
"""What the window shows, checked off screen with the hardware renderers:
the game's picture reaches the window's edges whatever its size, a fade to
black leaves no line lit, in-between pictures leave still backdrops alone, the
room's depth hides what is behind its walls and nothing else, --clean-movies
smooths a movie, --hud-4-3 keeps the shape of the names in the opening, and the letters of --smooth-text are ready before the first
speech bubble.

  window_check.py EXE OUT     (about a minute; EXE's disc as usual)
"""
import os, re, subprocess, sys

import numpy as np

EXE, OUT = os.path.abspath(sys.argv[1]), os.path.abspath(sys.argv[2])
# New Game: the manor's sky fades in from frame 2150; frames 2340-2410: its rain and smoke;
# 5020: the wheel of the portcullis, partly in the wall, from near (in 16:9)
PRESS = "1760:start/4," + ",".join(f"{f}:circle/4" for f in range(2360, 5040, 90))
SKY = ["--scale", "2", "--aspect", "16:9", "--hud-4-3", "--in-between", "--steady-textures"]


def run(tag, args, env=None, pace=("--deterministic",)):
    """Runs the game to its end; the pictures of its window (number, kind, pixels)."""
    d = os.path.join(OUT, tag)
    os.makedirs(d, exist_ok=True)
    seq = os.path.join(d, "seq")
    e = dict(os.environ, SDL_VIDEO_DRIVER="offscreen", SDL_AUDIO_DRIVER="dummy", XDG_CONFIG_HOME=d, XDG_DATA_HOME=d)
    for k, v in (env or {}).items():
        e[k] = v.replace("@", seq)
    with open(os.path.join(d, "log"), "w") as log:
        subprocess.run([EXE, "--no-settings", *pace, "--times", os.path.join(d, "times"),
                        "--memcard1", "none"] + args, env=e, stdout=log, stderr=log, check=True)
    shown = []
    if os.path.exists(seq):
        data = open(seq, "rb").read()
        at = 0
        while at < len(data):
            head = data[at:at + 80].split(b"\n", 4)
            w, h = map(int, head[2].split())
            at += sum(len(x) + 1 for x in head[:4])
            shown.append((int(head[1].split()[1]), head[1].split()[2].decode(),
                          np.frombuffer(data, np.uint8, w * h * 3, at).reshape(h, w, 3)))
            at += w * h * 3
        os.remove(seq)
    return shown


def sides(p):
    """How many black rows or columns at each side."""
    lit = p.max(2) > 8
    r, c = np.flatnonzero(lit.any(1)), np.flatnonzero(lit.any(0))
    return (r[0], p.shape[0] - 1 - r[-1], c[0], p.shape[1] - 1 - c[-1]) if len(r) else None


def main():
    bad = 0
    state = os.path.join(OUT, "room.vss")
    os.makedirs(OUT, exist_ok=True)
    # a bright room that fills the picture: the portcullis wall
    at = 4600
    subprocess.run([EXE, "--headless", "--fast", "--deterministic", "--no-settings", "--memcard1", "none", "--press", PRESS,
                    "--max-frames", str(at + 1), "--save-state-at", str(at), state],
                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, check=True)
    for renderer in ("--vulkan", "--gl"):
        for aspect, size in (("16:9", ""), ("16:9", "1920x1080"), ("16:9", "1366x768"), ("16:9", "1278x720"),
                             ("16:9", "1283x722"), ("16:9", "1920x1200"), ("16:9", "2560x1080"), ("4:3", ""), ("4:3", "1000x751")):
            env = {"VS_WINDOW_SEQ": f"{at + 4}-{at + 4}:@"}
            if size:
                env["VS_WINDOW_SIZE"] = size
            p = [x for x in run("size", ["--load-state", state, renderer, "--scale", "2", "--aspect", aspect,
                                         "--max-frames", str(at + 6)], env) if x[1] == "real"][0][2]
            h, w = p.shape[:2]
            a, b = map(int, aspect.split(":"))
            wide = max(0, w - h * a / b) / 2
            high = max(0, h - w * b / a) / 2
            want = (high, high, wide, wide)
            got = sides(p)
            ok = all((g == 0 if e <= 1 else abs(g - e) <= 1.5) for g, e in zip(got, want))
            bad += not ok
            print("ok  " if ok else "BAD ", renderer, aspect, f"{w}x{h}", "black at the top, bottom, left, right:", *map(int, got))
        run("depth", ["--load-state", state, renderer, "--press", PRESS, "--steady-textures", "--aspect", "16:9",
                      "--max-frames", "5040"],
            {"VS_DEPTH_CHECK": "10:/dev/null"})
        part = [100 * int(a) / int(b) for a, b in
                re.findall(r"depth check: picture \d+, (\d+) of (\d+)", open(os.path.join(OUT, "depth", "log")).read())]
        good = len(part) > 40 and 0.2 < max(part) < 5
        bad += not good
        print("ok  " if good else "BAD ", renderer, f"depth: {len(part)} pictures, at most {max(part, default=0):.2f} % changed")
        lines = 0
        for n, kind, p in run("fade", [renderer, "--press", PRESS, "--max-frames", "2215"] + SKY,
                              {"VS_WINDOW_SEQ": "2155-2214:@"}):
            edge, inside = int(p[:2].max()), int(p[4:16].max())
            lines += edge > 24 and edge > 3 * inside + 12
        bad += lines > 0
        print("ok  " if not lines else "BAD ", renderer, "fade:", lines, "pictures with a lit line at the top")
        moved, last, mid = 0, None, None
        for n, kind, p in run("sky", [renderer, "--press", PRESS, "--max-frames", "2411"] + SKY,
                              {"VS_WINDOW_SEQ": "2340-2410:@"}):
            g = p.max(2).astype(np.int16)
            if kind == "mid" and last is not None:
                mid = g
            elif last is not None and mid is not None:
                off = np.minimum(abs(mid - last), abs(mid - g)) > 40
                # a long straight run of pixels found in neither neighbour
                run_ = np.lib.stride_tricks.sliding_window_view(off, 60, 1).all(2).any()
                moved += bool(run_)
            if kind == "real":
                last, mid = g, None
        bad += moved > 0
        print("ok  " if not moved else "BAD ", renderer, "backdrop:", moved, "in-between pictures with a tile out of place")
    film = {}
    for name, args in (("plain", ["--vulkan"]), ("vulkan", ["--vulkan", "--clean-movies"]), ("gl", ["--gl", "--clean-movies"])):
        film[name] = run("film", args + ["--press", PRESS, "--max-frames", "1151"], {"VS_WINDOW_SEQ": "1150-1150:@"})[0][2].astype(np.int16)
    steps = {k: int((abs(np.diff(v, axis=1)).max(2) > 12).sum()) for k, v in film.items()}
    far = float(abs(film["vulkan"] - film["plain"]).mean())
    apart = float(abs(film["vulkan"] - film["gl"]).mean())
    good = steps["vulkan"] < 0.7 * steps["plain"] and far < 8 and apart < 1
    bad += not good
    print("ok  " if good else "BAD ", f"clean movies: {steps['vulkan']} hard steps of {steps['plain']}, {far:.1f} from the plain picture, renderers {apart:.2f} apart")
    shape = {}
    for name, args in (("4:3", []), ("16:9", ["--aspect", "16:9", "--hud-4-3"])):
        p = run("card", ["--vulkan", "--scale", "2", "--press", PRESS, "--max-frames", "4051"] + args,
                {"VS_WINDOW_SEQ": "4050-4050:@"})[0][2]
        r, c = np.nonzero(p.max(2) > 60)
        shape[name] = np.ptp(c) / np.ptp(r) if len(r) else 0
    good = shape["4:3"] > 1 and abs(shape["16:9"] / shape["4:3"] - 1) < 0.02
    bad += not good
    print("ok  " if good else "BAD ", "names in the opening: width / height", *(f"{k} {v:.3f}" for k, v in shape.items()))
    for pace in (("--deterministic",), ()):  # a slow build gets its time at the real pace
        run("text", ["--vulkan", "--press", PRESS, "--smooth-text", "--max-frames", "3100"] + SKY, pace=pace)
        waits = open(os.path.join(OUT, "text", "log")).read().count("waits for the font")
        if not waits:
            break
    bad += waits > 0
    print("ok  " if not waits else "BAD ", "first speech bubble: waited for its letters" if waits else "first speech bubble: letters ready")
    os.remove(state)
    print("window check:", "passed" if not bad else f"{bad} FAILED")
    return bad != 0


if __name__ == "__main__":
    sys.exit(main())
