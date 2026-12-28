#!/usr/bin/env python3
"""The parts of the first start (castaway/first_start.sh) that read the player's disc image. It is only read, never changed.

  first_start.py check <image>              is it the right disc, and is nothing cut off? Prints one sentence if not
  first_start.py copy <image> <new image>   a copy that holds the game's files (about 1.1 GB; the rest of the disc is filler and stays
                                            empty), checked against a known good disc. Prints ::progress lines
  first_start.py vu <program> <folder>      the graphics programs the game puts together while it runs, from vu1.txt
  first_start.py vu-list <program> <folder> makes vu1.txt from recorded ones (for developers)
"""
import glob
import hashlib
import os
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "scripts"))
import disc

PROGRAM = "SLUS_216.64"
PROGRAM_SHA256 = "2a1f087de9ee3a086bc141a19323441c49a94f4fc493d3729abff6f0715084c0"
FILES_SHA256 = "7be5d041e15dd84ab9bfbe4ae1bb8a06516d84471e0b7ef784be32b988609829"
CHUNK = 1 << 22


def stop(sentence):
    print(sentence)
    sys.exit(1)


def files(image):
    return sorted(image.files(), key=lambda entry: entry[2])


def pieces(image, sector, size):
    image.file.seek(sector * disc.SECTOR)
    while size > 0:
        data = image.file.read(min(size, CHUNK))
        if not data:
            stop("This file is damaged or incomplete.")
        yield data
        size -= len(data)


def check(path):
    wrong = "This is not The Sims 2: Castaway for PlayStation 2 (USA)."
    try:
        with open(path, "rb") as f:
            f.read(1)
            f.seek(16 * disc.SECTOR)
            if f.read(6) != b"\x01CD001":
                stop(wrong)
    except OSError:
        stop("This file can't be read.")
    try:
        image = disc.Image(path)
        program = image.find(PROGRAM)
        if not program:
            stop(wrong)
        for name, _, sector, size in image.files():
            if sector * disc.SECTOR + size > image.size:
                stop("This file is damaged or incomplete.")
        digest = hashlib.sha256()
        for data in pieces(image, program[2], program[3]):
            digest.update(data)
    except (SystemExit, OSError, struct.error, IndexError) as error:
        if isinstance(error, SystemExit) and error.code == 1:
            raise
        stop("This file is damaged or incomplete.")
    if digest.hexdigest() != PROGRAM_SHA256:
        stop("This is another version of the game, or the file is damaged. It has to be version 1.00 for the USA (SLUS-21664).")


def copy(path, target):
    image = disc.Image(path)
    todo = files(image)
    total, done, shown = sum(entry[3] for entry in todo), 0, -1
    digest = hashlib.sha256()
    with open(target, "r+b" if os.path.isfile(target) else "wb") as out:
        out.truncate(image.size)
        ends = max([layer.base + layer.root[0] + layer.root[1] // disc.SECTOR for layer in image.layers] + [1024])
        for start, size in [(0, min(ends + 64, todo[0][2]) * disc.SECTOR)] + [(entry[2], entry[3]) for entry in todo]:
            out.seek(start * disc.SECTOR)
            for data in pieces(image, start, size):
                if start:
                    digest.update(data)
                    done += len(data)
                out.write(data)
                if done * 100 // total != shown:
                    shown = done * 100 // total
                    print("::progress %d" % shown, flush=True)
        out.flush()
        os.fsync(out.fileno())
    if digest.hexdigest() != FILES_SHA256:
        stop("damaged")


def vu(program, folder):
    data = open(program, "rb").read()
    memory = {}
    for line in open(os.path.join(HERE, "vu1.txt")):
        if line.startswith("#") or not line.strip():
            continue
        name, at, source, size = line.split()
        at, source, size = int(at), int(source), int(size)
        memory.setdefault(name, bytearray(16384))[at:at + size] = data[source:source + size]
    os.makedirs(folder, exist_ok=True)
    for name, content in memory.items():
        with open(os.path.join(folder, name), "wb") as out:
            out.write(content)


def vu_list(program, folder):
    data = open(program, "rb").read()
    print("# The game's graphics programs as they are in the PS2's vector unit while it runs, each put together from pieces of the")
    print("# program on the disc: name, place in the unit's memory, place in SLUS_216.64, size. Positions only, nothing of the game.")
    print("# Made by: castaway/first_start.py vu-list games/castaway/disc/SLUS_216.64 games/castaway/vu1")
    for path in sorted(glob.glob(os.path.join(folder, "*.bin"))):
        content, i = open(path, "rb").read(), 0
        while i < len(content):
            word = content[i:i + 8]
            if word == bytes(8):
                i += 8
                continue
            best, at = (0, 0), data.find(word)
            while at >= 0:
                n = 8
                while i + n < len(content) and content[i + n:i + n + 8] == data[at + n:at + n + 8]:
                    n += 8
                best = max(best, (n, at))
                at = data.find(word, at + 1)
            if not best[0]:
                sys.exit("%s: what is at %d is not in the program" % (path, i))
            print(os.path.basename(path), i, best[1], best[0])
            i += best[0]


if __name__ == "__main__":
    commands = {"check": check, "copy": copy, "vu": vu, "vu-list": vu_list}
    if len(sys.argv) < 3 or sys.argv[1] not in commands:
        sys.exit(__doc__)
    try:
        commands[sys.argv[1]](*sys.argv[2:])
    except OSError as error:
        stop("%s" % error)
