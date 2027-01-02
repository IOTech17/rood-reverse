"""Resource guardrails for test runs of the game (bot.py, qa_play.py).

A long unattended trace once filled the RAM-backed /tmp; the desktop's
screen locker then crashed on wake ("no space left on device") and left a
black screen. These checks keep a run from starving the machine:
- refuse to start when the output filesystem is low on space,
- cap the size of any single file the game writes (RLIMIT_FSIZE),
- stop the game if free space drops below the threshold during the run.
"""
import os
import resource
import shutil
import sys
import threading

MIN_FREE = 20 << 30         # bytes: always keep at least 20 GiB free...
MIN_FREE_FRACTION = 0.10    # ...and 10% of the filesystem
MAX_FILE = 4 << 30          # largest single file the game may write


def space_low(path):
    """Returns a message if the filesystem holding path is low on space."""
    usage = shutil.disk_usage(path)
    if usage.free < MIN_FREE or usage.free < usage.total * MIN_FREE_FRACTION:
        return "only %.1f GiB free of %.1f GiB on the filesystem of %s" % (
            usage.free / (1 << 30), usage.total / (1 << 30), path)
    return None


def check_space(path):
    """Exits the launcher before a run if path's filesystem is low."""
    msg = space_low(path)
    if msg:
        sys.exit("refusing to start: " + msg)


def limit_child():
    """preexec_fn for the game process: caps the size of written files."""
    resource.setrlimit(resource.RLIMIT_FSIZE, (MAX_FILE, MAX_FILE))


def watch(proc, path, interval=5.0):
    """Terminates proc if path's filesystem runs low while it runs."""
    def run():
        while proc.poll() is None:
            msg = space_low(path)
            if msg:
                print("guard: stopping the game: " + msg, file=sys.stderr)
                proc.terminate()
                return
            stop.wait(interval)
    stop = threading.Event()
    threading.Thread(target=run, daemon=True).start()
    return stop
