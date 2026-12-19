#!/usr/bin/env python3
"""Compares two save states (port/src/state.c) and names what differs.

Two states saved at the same frame of two identical deterministic runs
should be identical: a difference points at a variable that holds host data
(a heap pointer, a handle, a host time) and should be PC_HOST. Each differing
range is reported with the symbol that contains it (from `nm` on the
executable).

usage: state_diff.py A.vss B.vss [--exe build-pc/vagrantstory] [--max 40]
"""
import argparse
import bisect
import struct
import subprocess
import sys

HEADER = struct.Struct("<8sIIqqiI8I")  # magic, version, count, build, clock, frame, pad, ctx


def read_state(path):
    with open(path, "rb") as f:
        data = f.read()
    h = HEADER.unpack_from(data, 0)
    if h[0] != b"VSPCSTAT":
        sys.exit("%s: not a save state" % path)
    pos = HEADER.size
    regions = []
    for _ in range(h[2]):
        addr, size = struct.unpack_from("<II", data, pos)
        pos += 8
        regions.append((addr, data[pos:pos + size]))
        pos += size
    return {"clock": h[4], "frame": h[5], "ctx": h[7:], "regions": regions}


def symbols(exe):
    out = subprocess.run(["nm", "-S", "-n", exe], capture_output=True, text=True).stdout
    syms = []
    for line in out.splitlines():
        p = line.split()
        if len(p) == 4 and p[2] in "bBdDgGsS":
            syms.append((int(p[0], 16), int(p[1], 16), p[3]))
    syms.sort()
    return syms


def name_of(syms, starts, addr):
    i = bisect.bisect_right(starts, addr) - 1
    if i >= 0 and syms[i][0] <= addr < syms[i][0] + max(syms[i][1], 1):
        return "%s+0x%x" % (syms[i][2], addr - syms[i][0])
    return "?"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("a")
    ap.add_argument("b")
    ap.add_argument("--exe", default="build-pc/vagrantstory")
    ap.add_argument("--max", type=int, default=40, help="ranges to list")
    args = ap.parse_args()
    a, b = read_state(args.a), read_state(args.b)
    print("frames %d / %d, clock %d / %d ns" % (a["frame"], b["frame"], a["clock"], b["clock"]))
    if a["ctx"] != b["ctx"]:
        print("resume context differs:", a["ctx"], b["ctx"])
    syms = symbols(args.exe)
    starts = [s[0] for s in syms]
    ra = {addr: d for addr, d in a["regions"]}
    shown = 0
    for addr, db in b["regions"]:
        da = ra.get(addr)
        if da is None or len(da) != len(db):
            print("region 0x%08x: only in one state or resized" % addr)
            continue
        i, n = 0, len(da)
        while i < n:
            if da[i] == db[i]:
                i += 1
                continue
            j = i
            while j < n and (da[j] != db[j] or (j + 4 < n and da[j:j + 4] != db[j:j + 4])):
                j += 1
            if shown < args.max:
                print("0x%08x +%-6d %-40s %s -> %s" % (addr + i, j - i,
                    name_of(syms, starts, addr + i), da[i:i + 8].hex(), db[i:i + 8].hex()))
            shown += 1
            i = j
    print("%d differing ranges" % shown)


if __name__ == "__main__":
    main()
