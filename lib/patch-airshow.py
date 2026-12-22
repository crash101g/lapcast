#!/usr/bin/env python3
"""Adjust an unpacked copy of AirShow 0.3.0 for lapcast. Safe to run again.

1. Offer 1920x1080 at 60 Hz: set bit 8 of the CEA mode mask, 0001FEFF -> 0001FFFF.
2. Show "LapCast" as the title on the waiting screen (same length as "AirShow").
Each text must be found exactly once, or nothing is changed.
Usage: patch-airshow.py <extracted airshow binary>
"""
import os, re, shutil, sys

def u16(s):
    return s.encode("utf-16-le")

path = sys.argv[1]
data = open(path, "rb").read()

def replace_once(what, old, new):
    global data
    if data.count(new) == 1 and data.count(old) == 0:
        return
    if len(old) != len(new) or data.count(old) != 1:
        sys.exit(f"{what}: expected once, found {data.count(old)}; nothing changed")
    data = data.replace(old, new)

replace_once("mode list", b"0001FEFF 3FFFFFFF 00000FFF", b"0001FFFF 3FFFFFFF 00000FFF")
# find the title by what surrounds it: "AirShow" directly before "white" in the string table
def pattern(name):
    return re.compile(re.escape(u16("text")) + rb"[^A-Za-z]{2,16}?" + re.escape(u16(name)) + rb"[^A-Za-z]{2,16}?" + re.escape(u16("white")), re.S)
hits = list(pattern("AirShow").finditer(data))
if len(hits) == 1:
    m = hits[0]
    data = data[:m.start()] + m[0].replace(u16("AirShow"), u16("LapCast")) + data[m.end():]
elif not (len(hits) == 0 and len(pattern("LapCast").findall(data)) == 1):
    sys.exit(f"waiting-screen title: expected once, found {len(hits)}; nothing changed")

tmp = path + ".new"  # replace the file in one step, so a running AirShow isn't disturbed
open(tmp, "wb").write(data)
shutil.copymode(path, tmp)
os.replace(tmp, path)
print("patched", path)
