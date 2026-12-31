#!/usr/bin/env python3
"""Automated play-testing for the PC port: runs the game headless with
scripted or random input and reports anything that looks wrong.

Each scenario starts the game with --headless, --press-file, --dump-frames
and --dump-audio, watches it while it runs, then analyses what it produced:

  - crash       the game died on a signal (the backtrace is in the report)
  - hang        no new frame for --hang-seconds: the game is sent SIGABRT,
                which makes it print a backtrace of where it was stuck
  - early-exit  the game stopped before the requested number of frames
  - log         warnings from the port's log (bad GPU packets, stubs, ...)
  - frozen      the picture did not change for a long time
  - black       the picture stayed black for a long time
  - slow        the host could not keep up (less audio produced than wall
                time elapsed: the mixer drops time after a stall)
  - audio       clipping, clicks, drop-outs inside sound, DC offset

Runs are deterministic by default (the game's --deterministic virtual
clock): the same scenario and seed always play out the same way, faster
than real time, so any finding can be replayed exactly. --realtime runs on
the host clock instead (needed to measure speed).

Audio findings point at the screenshot shown at that moment: the game's
frame dumper writes frames/index.txt with the audio position of each
dumped frame.

The output directory holds report.md, report.json, the game log, the input
script, and PNG screenshots around each finding. It contains images and
sound from your own disc: keep it out of git (the default location,
build-pc/qa, already is).

Needs: numpy and Pillow (e.g. the repo's tools/python environment).

Examples:
    tools/python/bin/python port/tools/qa_play.py
    tools/python/bin/python port/tools/qa_play.py --scenario monkey --frames 30000 --seed 7
    tools/python/bin/python port/tools/qa_play.py --scenario all
"""
import argparse
import json
import os
import random
import shutil
import signal
import subprocess
import sys
import time
import wave

import numpy as np
from PIL import Image

import guard

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))

# Frame at which "start" on the title screen begins a New Game (the title
# screen accepts input from about frame 1700 in a run with no input).
NEW_GAME_FRAME = 1760

# Log lines that are worth reporting (lower case substrings).
LOG_PATTERNS = ("error", "bad ", "abandoned", "overrun", "fail", "invalid",
                "cannot", "too long", "fatal", "stub:", "unsupported", "unknown")

# Analysis thresholds.
FROZEN_SECONDS = 20.0    # identical picture for this long (cutscenes rarely are)
BLACK_SECONDS = 15.0     # black picture for this long (loads are shorter)
BLACK_LEVEL = 3.0        # mean pixel value below this counts as black
CLICK_JUMP = 8000        # sample-to-sample jump considered a click...
CLICK_RATIO = 12.0       # ...when this many times above the local average
DROPOUT_SECONDS = 0.02   # exact digital silence inside sound
SLOW_RATIO = 0.9         # audio seconds / wall seconds below this = slow


# ---- Input scripts ----------------------------------------------------------

def script_boot(frames, rng):
    """No input: publisher logo, intro movie, title screen, attract demo."""
    return []


def script_opening(frames, rng):
    """New Game, then press circle regularly to advance the dialogue and
    the cutscenes of the prologue."""
    presses = [(NEW_GAME_FRAME, "start", 4)]
    f = NEW_GAME_FRAME + 600
    while f < frames:
        presses.append((f, "circle", 4))
        f += 90
    return presses


def script_monkey(frames, rng):
    """New Game, then seeded random play: walking (held directions),
    actions, menus, camera. Reproducible with the same --seed."""
    presses = [(NEW_GAME_FRAME, "start", 4)]
    f = NEW_GAME_FRAME + 600
    dirs = ["up", "down", "left", "right", "up+left", "up+right", "down+left", "down+right"]
    actions = ["circle", "cross", "square", "triangle"]
    shoulders = ["l1", "r1", "l2", "r2"]
    while f < frames:
        roll = rng.random()
        if roll < 0.40:
            presses.append((f, rng.choice(dirs), rng.randint(10, 90)))
        elif roll < 0.75:
            presses.append((f, rng.choice(actions), 4))
        elif roll < 0.88:
            presses.append((f, rng.choice(shoulders), rng.randint(4, 30)))
        elif roll < 0.96:
            presses.append((f, rng.choice(dirs) + "+" + rng.choice(actions), rng.randint(10, 40)))
        else:
            presses.append((f, rng.choice(["start", "select"]), 4))
        f += rng.randint(15, 60)
    return presses


SCENARIOS = {
    "boot": (script_boot, 2400),
    "opening": (script_opening, 12000),
    "monkey": (script_monkey, 20000),
}


# ---- Running ------------------------------------------------------------------

def newest_frame(frame_dir):
    """Highest frame number dumped so far, or -1."""
    best = -1
    try:
        for name in os.listdir(frame_dir):
            if name.startswith("frame_") and name.endswith(".ppm"):
                best = max(best, int(name[6:-4]))
    except (FileNotFoundError, ValueError):
        pass
    return best


def run_game(exe, out, frames, presses, every, hang_seconds, extra_args, realtime):
    """Runs one session; returns a dict describing how it ended."""
    frame_dir = os.path.join(out, "frames")
    os.makedirs(frame_dir, exist_ok=True)
    press_path = os.path.join(out, "input.txt")
    with open(press_path, "w") as f:
        f.write("".join("%d:%s/%d\n" % p for p in presses))
    cmd = [exe, "--headless", "--max-frames", str(frames), "--dump-frames", frame_dir,
           "--dump-every", str(every), "--dump-audio", os.path.join(out, "audio.wav")]
    if not realtime:
        cmd.append("--deterministic")
    if presses:
        cmd += ["--press-file", press_path]
    cmd += extra_args
    log_path = os.path.join(out, "game.log")

    guard.check_space(out)
    start = time.time()
    with open(log_path, "wb") as log:
        proc = subprocess.Popen(cmd, cwd=ROOT, stdout=log, stderr=subprocess.STDOUT,
                                preexec_fn=guard.limit_child)
        guard.watch(proc, out)
        last_frame, last_progress, hung = -1, time.time(), False
        while proc.poll() is None:
            time.sleep(1.0)
            current = newest_frame(frame_dir)
            if current != last_frame:
                last_frame, last_progress = current, time.time()
            elif time.time() - last_progress > hang_seconds:
                hung = True
                proc.send_signal(signal.SIGABRT)  # prints a backtrace
                try:
                    proc.wait(timeout=10)
                except subprocess.TimeoutExpired:
                    proc.kill()
                    proc.wait()
                break
    return {
        "command": cmd,
        "returncode": proc.returncode,
        "hung": hung,
        "wall_seconds": time.time() - start,
        "start_time": start,
        "last_frame": newest_frame(frame_dir),
    }


# ---- Analysis -----------------------------------------------------------------

def load_frames(frame_dir):
    """[(frame number, audio frame position, mean level, picture hash, path)]
    in order. The audio position comes from frames/index.txt."""
    audio_pos = {}
    try:
        with open(os.path.join(frame_dir, "index.txt")) as f:
            for line in f:
                parts = line.split()
                if len(parts) == 2:
                    audio_pos[int(parts[0])] = int(parts[1])
    except FileNotFoundError:
        pass
    result = []
    for name in sorted(os.listdir(frame_dir)):
        if not (name.startswith("frame_") and name.endswith(".ppm")):
            continue
        path = os.path.join(frame_dir, name)
        img = np.asarray(Image.open(path).convert("RGB"))
        number = int(name[6:-4])
        result.append((number, audio_pos.get(number, -1),
                       float(img.mean()), hash(img.tobytes()), path))
    return result


def nearest_frame(frames, audio_frame):
    """The last dumped frame shown before this audio position."""
    shown = [f for f in frames if 0 <= f[1] <= audio_frame]
    return shown[-1] if shown else (frames[0] if frames else None)


def analyse_log(log_path, findings):
    seen = {}
    backtrace = []
    in_bt = False
    with open(log_path, "rb") as f:
        for raw in f:
            line = raw.decode("utf-8", "replace").rstrip()
            if "fatal signal" in line:
                in_bt = True
            if in_bt:
                backtrace.append(line)
                continue
            low = line.lower()
            if any(p in low for p in LOG_PATTERNS):
                key = line.split(" at ")[0][:120]  # group repeats of one message
                seen.setdefault(key, [0, line])[0] += 1
    for key, (count, example) in seen.items():
        severity = "info" if "stub:" in example else "warning"
        findings.append({"kind": "log", "severity": severity,
                         "detail": "%s (x%d)" % (example, count)})
    return backtrace


def analyse_frames(frames, every, findings):
    """Long frozen or black stretches."""
    def report_runs(predicate, kind, limit, what):
        run = []
        for fr in frames + [None]:
            if fr is not None and predicate(fr, run):
                run.append(fr)
                continue
            # Duration from the audio position of the frames (44.1 kHz).
            seconds = (run[-1][1] - run[0][1]) / 44100.0 if len(run) >= 2 else 0.0
            if seconds >= limit:
                findings.append({"kind": kind, "severity": "warning",
                                 "detail": "%s for %.0f s (frames %d-%d)" % (
                                     what, seconds, run[0][0], run[-1][0]),
                                 "frame": run[0][0], "shot": run[len(run) // 2][4]})
            run = [fr] if fr is not None and predicate(fr, []) else []
    report_runs(lambda fr, run: not run or fr[3] == run[0][3], "frozen", FROZEN_SECONDS,
                "picture unchanged")
    report_runs(lambda fr, run: fr[2] < BLACK_LEVEL, "black", BLACK_SECONDS, "black screen")


def analyse_title(frames, findings):
    """The title is the one screen shown in 448 lines: its menu is in the
    lower half."""
    if not any(Image.open(fr[4]).size == (512, 448) for fr in frames):
        findings.append({"kind": "title", "severity": "error",
                         "detail": "no 512x448 picture: the title screen is not shown whole",
                         "shot": frames[-1][4] if frames else None})


def analyse_audio(wav_path, start_time, frames, findings, stats):
    if not os.path.exists(wav_path):
        findings.append({"kind": "audio", "severity": "error", "detail": "no audio file"})
        return
    w = wave.open(wav_path)
    sr = w.getframerate()
    a = np.frombuffer(w.readframes(w.getnframes()), dtype="<i2").reshape(-1, 2).astype(np.int32)
    n = len(a)
    stats["audio_seconds"] = n / sr
    if n == 0:
        findings.append({"kind": "audio", "severity": "error", "detail": "audio file is empty"})
        return

    def where(sample):
        t = sample / sr
        fr = nearest_frame(frames, sample)
        return t, fr

    clipped = int((np.abs(a) >= 32767).sum())
    stats["audio_clipped_samples"] = clipped
    if clipped:
        first = int(np.argmax((np.abs(a) >= 32767).any(axis=1)))
        t, fr = where(first)
        findings.append({"kind": "audio", "severity": "warning",
                         "detail": "%d clipped samples, first at %.2f s" % (clipped, t),
                         "frame": fr and fr[0], "shot": fr and fr[4]})

    for ch in (0, 1):
        dc = float(a[:, ch].mean())
        if abs(dc) > 300:
            findings.append({"kind": "audio", "severity": "warning",
                             "detail": "DC offset %.0f on channel %d" % (dc, ch)})

    # Clicks: an isolated jump, far above the activity both just before and
    # just after it (5 ms each side). The onset of a loud, noisy sound (a
    # hit, a noise-voice effect) also jumps, but stays busy afterwards.
    d = np.abs(np.diff(a, axis=0)).max(axis=1)
    w = 220
    kernel = np.ones(w) / w
    mean = np.convolve(d, kernel, mode="full")  # mean[i] = mean of d[i-w+1 .. i]
    before = np.concatenate([np.zeros(1), mean[: len(d) - 1]])  # d[i-w .. i-1]
    after = np.concatenate([mean[w : len(d) + w - 1], np.zeros(1)])[: len(d)]  # d[i+1 .. i+w]
    calm = np.maximum(before, after)
    clicks = np.where((d > CLICK_JUMP) & (d > CLICK_RATIO * calm + 500))[0]
    groups = []
    for c in clicks:  # merge clicks closer than 50 ms
        if groups and c - groups[-1][-1] < sr // 20:
            groups[-1].append(c)
        else:
            groups.append([c])
    for g in groups[:20]:
        t, fr = where(g[0])
        findings.append({"kind": "audio", "severity": "warning",
                         "detail": "click at %.2f s (jump %d)" % (t, int(d[g[0]])),
                         "frame": fr and fr[0], "shot": fr and fr[4]})
    if len(groups) > 20:
        findings.append({"kind": "audio", "severity": "warning",
                         "detail": "%d more clicks not listed" % (len(groups) - 20)})

    # Drop-outs: exact digital silence with sound on both sides.
    silent = (np.abs(a).max(axis=1) == 0).astype(np.int8)
    edges = np.diff(np.concatenate([[0], silent, [0]]))
    for s, e in zip(np.where(edges == 1)[0], np.where(edges == -1)[0]):
        if e - s >= sr * DROPOUT_SECONDS and s > sr and e < n - sr:
            t, fr = where(s)
            # Silence on a black screen, or a long one, is most likely a scene
            # change; a short silence over a live picture is a drop-out.
            on_black = fr is not None and fr[2] < BLACK_LEVEL
            severity = "info" if on_black or (e - s) / sr > 1.0 else "warning"
            findings.append({"kind": "audio", "severity": severity,
                             "detail": "silence for %.3f s at %.2f s" % ((e - s) / sr, t),
                             "frame": fr and fr[0], "shot": fr and fr[4]})


def save_shots(findings, out):
    """Copies the screenshot of each finding as PNG next to the report."""
    shots = os.path.join(out, "shots")
    os.makedirs(shots, exist_ok=True)
    for i, f in enumerate(findings):
        src = f.pop("shot", None)
        if src and os.path.exists(src):
            dst = os.path.join(shots, "%03d_%s.png" % (i, f["kind"]))
            Image.open(src).save(dst)
            f["screenshot"] = os.path.relpath(dst, out)


def write_report(out, name, run, stats, findings, backtrace):
    order = {"error": 0, "warning": 1, "info": 2}
    findings.sort(key=lambda f: order.get(f["severity"], 3))
    with open(os.path.join(out, "report.json"), "w") as f:
        json.dump({"scenario": name, "run": run, "stats": stats,
                   "findings": findings, "backtrace": backtrace}, f, indent=2, default=str)
    lines = ["# QA report: %s" % name, "",
             "- command: `%s`" % " ".join(run["command"]),
             "- result: %s" % ("hung (SIGABRT sent)" if run["hung"] else
                               "exit code %s" % run["returncode"]),
             "- frames shown: %s, wall time %.0f s" % (stats.get("frames_reached"), run["wall_seconds"]),
             "- audio: %.0f s, %d clipped samples" % (
                 stats.get("audio_seconds", 0), stats.get("audio_clipped_samples", 0)),
             "", "## Findings", ""]
    if not findings:
        lines.append("None.")
    for f in findings:
        shot = " ([screenshot](%s))" % f["screenshot"] if "screenshot" in f else ""
        lines.append("- **%s** `%s`: %s%s" % (f["severity"], f["kind"], f["detail"], shot))
    if backtrace:
        lines += ["", "## Backtrace", "", "```"] + backtrace + ["```",
                  "", "Resolve addresses with: addr2line -f -e build-pc/vagrantstory ADDR"]
    lines += ["", "Reproduce: run the command above (input script in input.txt)."]
    with open(os.path.join(out, "report.md"), "w") as f:
        f.write("\n".join(lines) + "\n")


def run_scenario(name, args):
    script, default_frames = SCENARIOS[name]
    frames = args.frames or default_frames
    out = os.path.join(args.out, name)
    if os.path.exists(out):
        shutil.rmtree(out)
    os.makedirs(out)
    presses = script(frames, random.Random(args.seed))
    print("[qa] %s: %d frames, %d inputs -> %s" % (name, frames, len(presses), out), flush=True)

    run = run_game(args.exe, out, frames, presses, args.every, args.hang_seconds, args.game_args,
                   args.realtime)
    findings, stats = [], {}
    backtrace = analyse_log(os.path.join(out, "game.log"), findings)
    frame_list = load_frames(os.path.join(out, "frames"))
    stats["frames_reached"] = run["last_frame"]
    if frame_list and all(fr[1] < 0 for fr in frame_list):
        # Without frames/index.txt the frozen/black durations read as 0 s,
        # which would silently disable those checks: say so.
        findings.append({"kind": "qa", "severity": "warning",
                         "detail": "frames/index.txt missing: frozen and black screen checks skipped"})

    if run["hung"]:
        findings.append({"kind": "hang", "severity": "error",
                         "detail": "no new frame for %d s after frame %d" % (
                             args.hang_seconds, run["last_frame"]),
                         "shot": frame_list[-1][4] if frame_list else None})
    elif run["returncode"] not in (0, None):
        findings.append({"kind": "crash", "severity": "error",
                         "detail": "exit code %s after frame %d" % (run["returncode"], run["last_frame"]),
                         "shot": frame_list[-1][4] if frame_list else None})
    elif run["last_frame"] + args.every < frames:
        findings.append({"kind": "early-exit", "severity": "error",
                         "detail": "stopped at frame %d of %d" % (run["last_frame"], frames)})

    analyse_frames(frame_list, args.every, findings)
    if name == "boot":
        analyse_title(frame_list, findings)
    analyse_audio(os.path.join(out, "audio.wav"), run["start_time"], frame_list, findings, stats)

    # Speed: the game runs on the host clock and the mixer renders audio in
    # real time, skipping time it fell more than 100 ms behind. So audio
    # produced vs. wall time shows stalls. (Shown frames are no measure:
    # the game often presents a frame every 2nd or 3rd vblank.)
    if args.realtime and run["wall_seconds"] > 30 \
            and stats.get("audio_seconds", 0) / run["wall_seconds"] < SLOW_RATIO:
        findings.append({"kind": "slow", "severity": "warning",
                         "detail": "only %.0f s of audio in %.0f s: the game stalled or ran slow" % (
                             stats.get("audio_seconds", 0), run["wall_seconds"])})
    save_shots(findings, out)
    write_report(out, name, run, stats, findings, backtrace)
    if not args.keep_frames:
        shutil.rmtree(os.path.join(out, "frames"), ignore_errors=True)

    bad = [f for f in findings if f["severity"] in ("error", "warning")]
    print("[qa] %s: %d errors, %d warnings -> %s" % (
        name, sum(f["severity"] == "error" for f in findings),
        sum(f["severity"] == "warning" for f in findings),
        os.path.join(out, "report.md")), flush=True)
    return any(f["severity"] == "error" for f in bad)


def main():
    p = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    p.add_argument("--scenario", default="opening", choices=list(SCENARIOS) + ["all"])
    p.add_argument("--frames", type=int, default=0, help="frames to run (default per scenario)")
    p.add_argument("--seed", type=int, default=1, help="random seed for the monkey scenario")
    p.add_argument("--every", type=int, default=30, help="dump every N-th frame")
    p.add_argument("--hang-seconds", type=int, default=60, help="no new frame for this long = hang")
    p.add_argument("--exe", default=os.path.join(ROOT, "build-pc", "vagrantstory"))
    p.add_argument("--out", default=os.path.join(ROOT, "build-pc", "qa"))
    p.add_argument("--keep-frames", action="store_true", help="keep all dumped frames")
    p.add_argument("--realtime", action="store_true",
                   help="run on the host clock (not reproducible; needed for speed checks)")
    p.add_argument("game_args", nargs="*", help="extra arguments for the game (after --)")
    args = p.parse_args()
    if not os.access(args.exe, os.X_OK):
        sys.exit("game executable not found: %s (build it first)" % args.exe)
    names = list(SCENARIOS) if args.scenario == "all" else [args.scenario]
    failed = [n for n in names if run_scenario(n, args)]
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
