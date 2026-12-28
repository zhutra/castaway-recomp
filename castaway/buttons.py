#!/usr/bin/env python3
"""Make the Xbox button pictures for The Sims 2: Castaway (USA, SLUS-21664) from the player's own disc.

  python3 castaway/buttons.py <disc.iso> <folder>

The PS2 disc still holds the button pictures of the Xbox version, which the game never shows. This writes them as a texture pack
(PNG files under the names PCSX2 gives the PS2 pictures), so the PS2 buttons are drawn as Xbox buttons and the settings (F1) can
switch between the two while the game runs.

The settings also choose which button goes back (button_layout in keys.ini). The game's own texts always name Triangle for that and Circle
for the inventory, so with the Xbox layout (B, or Circle, goes back) their pictures change places, in two more folders:
<folder>-xbox-layout with the Xbox pictures and <folder>-ps-xbox-layout with the PlayStation ones. The disc has no LB, RB, LT and RT; those four are our own drawings (castaway/buttons,
from s2pets-recomp). The folder holds pictures of the game: it must never be published.
"""
import os
import shutil
import struct
import sys
import zlib

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "scripts"))
import disc

ARCHIVE = "DATA/TEXTURES.ARC"
SMALL, BIG = "00001553", "00001993"

PICTURES = [
    ("07c6b2acf335bc57-6004f3bbd76e9b41-" + SMALL, "button_xbx_a"),
    ("6479bf65983ea005-4832b44aa46133f3-" + SMALL, "button_xbx_b"),
    ("b1b5a88a6957b8d1-e611f2963a97a633-" + SMALL, "button_xbx_x"),
    ("13b512618b8a6b17-7b3c0e9bb0b11cea-" + SMALL, "button_xbx_y"),
    ("6be684a3d1577066-a4fd2e07cb1c9f8b-" + SMALL, "LB.png"),
    ("41397a08a62338aa-0f9056b0b5ebaa6f-" + SMALL, "RB.png"),
    ("006cb0a15affde00-4a2adae288fb0b3e-" + SMALL, "LT.png"),
    ("6eef845c7ec7e154-267e84a4bce42530-" + SMALL, "RT.png"),
    ("106d09e18e2506a8-cf23367982986357-" + SMALL, "cntr_XBX_Dpad"),
    ("60e2352e4077d7cd-3ee07a6403c0e3a3-" + SMALL, "cntr_XBX_DdwB"),
    ("d18ac9d2feeee74e-164fc219b7fd9488-" + SMALL, "cntr_XBX_DlfB"),
    ("0a459b0a6634ae0c-e6c083922723f1dd-" + SMALL, "cntr_XBX_DrtB"),
    ("cb163682feda7bec-7e72036864643beb-" + SMALL, "cntr_XBX_DupB"),
    ("37a721752bd2c22b-802c83bf15f7c348-" + SMALL, "cntr_XBX_Lanl"),
    ("db69f4060b81e0d5-e6e5cd7fe8791f25-" + SMALL, "cntr_XBX_Ranl"),
    ("3962e2f7a8e1a154-e082e2840c93348c-" + BIG, "cntr_XBX_back"),
    ("f77f46b746cd5417-9a1c3bbd47411573-" + BIG, "cntr_XBX_strt"),
]


class Archive:
    """An .ARC file on the disc. It starts with the place of its directory; an entry there is 5 numbers and a name."""

    def __init__(self, image, path):
        entry = image.find(path)
        if not entry:
            sys.exit("%s is not on this disc" % path)
        self.image, self.sector = image, entry[2]
        start = struct.unpack("<I", self.read(0, 4))[0]
        data = self.read(start, entry[3] - start)
        self.files, at = {}, 4
        for _ in range(struct.unpack_from("<I", data)[0]):
            end = data.index(b"\0", at + 20)
            self.files[data[at + 20:end].decode("latin-1")] = struct.unpack_from("<II", data, at + 12)
            at = end + 1

    def read(self, offset, size):
        return disc.read_at(self.image, self.sector, offset, size)

    def picture(self, name):
        """A picture of 256 colors as (side, RGBA bytes). Its alpha is the PS2's: 128 is opaque, as a texture pack wants it."""
        if name not in self.files:
            sys.exit("the picture %s is not on this disc" % name)
        data = self.read(*self.files[name])
        start = 16 + struct.unpack_from("<I", data, 12)[0] + 36
        side = {2048: 32, 5120: 64}.get(len(data) - start)
        if data[4:8] != b"LFXT" or not side:
            sys.exit("the picture %s is not in the expected form" % name)
        colors = data[start + side * side:]
        return side, b"".join(colors[i * 4:i * 4 + 4] for i in data[start:start + side * side])


def png(side, rgba):
    def chunk(kind, body):
        return struct.pack(">I", len(body)) + kind + body + struct.pack(">I", zlib.crc32(kind + body))
    rows = b"".join(b"\0" + rgba[y * side * 4:(y + 1) * side * 4] for y in range(side))
    return b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", side, side, 8, 6, 0, 0, 0)) + chunk(b"IDAT", zlib.compress(rows, 9)) + chunk(b"IEND", b"")


def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    archive, folder = Archive(disc.Image(sys.argv[1]), ARCHIVE), sys.argv[2]
    os.makedirs(folder, exist_ok=True)
    for name, source in PICTURES:
        target = os.path.join(folder, name + ".png")
        if source.endswith(".png"):
            shutil.copyfile(os.path.join(HERE, "buttons", source), target)
        else:
            with open(target, "wb") as out:
                out.write(png(*archive.picture(source)))
    circle, triangle = (name + ".png" for name, source in PICTURES if source in ("button_xbx_b", "button_xbx_y"))
    changed = folder.rstrip("/") + "-xbox-layout"
    os.makedirs(changed, exist_ok=True)
    for name, _ in PICTURES:
        name += ".png"
        shutil.copyfile(os.path.join(folder, name), os.path.join(changed, {circle: triangle, triangle: circle}.get(name, name)))
    changed = folder.rstrip("/") + "-ps-xbox-layout"
    os.makedirs(changed, exist_ok=True)
    for name, source in ((triangle, "os"), (circle, "triangles")):
        with open(os.path.join(changed, name), "wb") as out:
            out.write(png(*archive.picture(source)))
    print("%d Xbox button pictures written to %s" % (len(PICTURES), folder))


if __name__ == "__main__":
    main()
