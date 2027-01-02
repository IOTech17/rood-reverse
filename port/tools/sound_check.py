#!/usr/bin/env python3
"""Is the sound on time? At the real pace, unheard, off screen.

sound_check.py EXE OUT

Plays the first minute of a new game (title, movie, credits, first scene)
and looks at what --times writes: the sound never runs dry, little of it
waits to be played (that is its delay behind the picture), and the ticks of
the game's sound driver are placed at their own time. Meanwhile the disc image
is kept out of memory and its disk busy: a game that waits for it falls silent.
VS_AUDIO_MUTE=1 with SDL_AUDIO_DRIVER=pulseaudio measures the real output.
"""
import mmap
import os
import random
import re
import sys
import subprocess
import threading
import time

HERE = os.path.dirname(os.path.abspath(__file__))
PRESS = "1760:start/4,2360:circle/4,2450:circle/4,2540:circle/4"
START_S = 12      # the queue settles in the first seconds
MOST_MS = 70      # waiting to be played, on average over any second
LATE_NS = 100000


def busy_disk(log, process):
    """Other programs' reads, of 2 MB, past the system's memory; the image itself forgotten by it."""
    found = None
    while found is None and process.poll() is None:
        time.sleep(0.2)
        found = re.search(r"cd: using '(.*)' \(\d+ sectors\)", open(log).read())
    image = os.open(found.group(1), os.O_RDONLY | os.O_DIRECT)
    part = mmap.mmap(-1, 2 << 20)
    while process.poll() is None:
        os.posix_fadvise(image, 0, 0, os.POSIX_FADV_DONTNEED)
        for _ in range(10):
            os.preadv(image, [part], random.randrange(os.fstat(image).st_size // len(part)) * len(part))


def main():
    exe, out = os.path.abspath(sys.argv[1]), os.path.abspath(sys.argv[2])
    os.makedirs(out, exist_ok=True)
    times = os.path.join(out, "times")
    env = dict(os.environ, XDG_CONFIG_HOME=out, XDG_DATA_HOME=out, VS_AUDIO_MUTE="1", SDL_VIDEO_DRIVER="offscreen")
    env.setdefault("SDL_AUDIO_DRIVER", "dummy")
    env.setdefault("SDL_AUDIO_DEVICE_SAMPLE_FRAMES", "882")  # 20 ms exactly: it waits whole ms, or runs fast
    with open(os.path.join(out, "log"), "w") as log:
        game = subprocess.Popen([exe, "--memcard1", "none", "--press", PRESS, "--times", times, "--max-frames", "2600"],
                                env=env, stdout=log, stderr=log, cwd=os.path.join(HERE, "..", ".."))
        for _ in range(4):
            threading.Thread(target=busy_disk, args=(log.name, game), daemon=True).start()
        if game.wait(timeout=150) != 0:
            sys.exit("the game failed: " + log.name)
    lines = [line.split() for line in open(times)]
    pushes = [(int(a[1]) / 1e9, int(a[2])) for a in lines if a[0] == "A"]
    late = [int(a[1]) for a in lines if a[0] == "T"]
    start = pushes[0][0] + START_S
    seconds = {}
    for at, queued in pushes:
        if at >= start:
            seconds.setdefault(int(at - start), []).append(queued)
    dry = sum(queued == 0 for at, queued in pushes if at >= start)
    most = max(sum(s) / len(s) for s in seconds.values())
    wrong = sum(n > LATE_NS for n in late[500:])
    checks = [(dry == 0, f"ran dry {dry} times in {len(seconds)} s"),
              (most <= MOST_MS, f"waiting to be played: at most {most:.0f} ms over a second"),
              (wrong == 0, f"{wrong} of {len(late)} ticks late")]
    for good, text in checks:
        print("ok  " if good else "BAD ", text)
    return not all(good for good, _ in checks)


if __name__ == "__main__":
    sys.exit(main())
