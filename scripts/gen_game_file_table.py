#!/usr/bin/env python3
"""Prints src/rl_game_file_table.inc from a folder the game was unpacked to: gen_game_file_table.py <folder>

The game's own data files under Resources (not the dummy.txt ones): name, size, checksum of the first 64 bytes, checksum
of all. 1.3 GB in plain Python: about a minute.
"""
import multiprocessing
import os
import sys


def checksum(data):
    h = len(data)
    whole = len(data) // 8 * 8
    words = memoryview(data)[:whole].cast("Q")   # (little-endian, as every PC)
    for word in words:
        h = ((h ^ word) * 0x9E3779B97F4A7C15) & 0xFFFFFFFFFFFFFFFF
        h ^= h >> 32
    if whole < len(data):
        h = ((h ^ int.from_bytes(data[whole:], "little")) * 0x9E3779B97F4A7C15) & 0xFFFFFFFFFFFFFFFF
        h ^= h >> 32
    return h


def line(job):
    top, path = job
    with open(path, "rb") as f:
        data = f.read()
    rel = os.path.relpath(path, top).replace(os.sep, "/")
    return '{"%s", %d, 0x%016Xull, 0x%016Xull},' % (rel, len(data), checksum(data[:64]), checksum(data))


def main():
    top = sys.argv[1]
    jobs = []
    for folder, _, names in sorted(os.walk(os.path.join(top, "Resources"))):
        jobs += [(top, os.path.join(folder, name)) for name in sorted(names) if name != "dummy.txt"]
    sys.stdout.reconfigure(newline="\n")
    print("// Made by scripts/gen_game_file_table.py: name, size, checksum of the first 64 bytes, checksum of all.")
    with multiprocessing.Pool() as pool:
        for text in pool.imap(line, jobs):
            print(text)


if __name__ == "__main__":
    main()
