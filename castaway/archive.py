"""archive.py <Linux folder> <Windows folder> <new folder>: the two downloads from the folders that linux_package.sh and windows_package.sh
made, and their checksums. Nothing of this computer goes into them, no names of its users either.
"""
import hashlib
import os
import sys
import tarfile
import zipfile

NAME = "TS2-Castaway-Recompiled"
TIME = 1767225600


def files(top):
    """Everything below a folder, folders first, in a fixed order."""
    for folder, folders, names in os.walk(top):
        folders.sort()
        yield folder
        for name in sorted(names + [f for f in folders if os.path.islink(os.path.join(folder, f))]):
            yield os.path.join(folder, name)


def linux(top, archive):
    def plain(info):
        info.uid = info.gid = 0
        info.uname = info.gname = ""
        info.mtime = TIME
        info.mode = 0o755 if info.isdir() or info.mode & 0o100 else 0o644
        return info
    with tarfile.open(archive, "x:xz", preset=9, format=tarfile.PAX_FORMAT) as out:
        for path in files(top):
            if path != top:
                out.add(path, os.path.relpath(path, top), recursive=False, filter=plain)


def windows(top, archive):
    with zipfile.ZipFile(archive, "x", zipfile.ZIP_DEFLATED, compresslevel=9) as out:
        for path in files(top):
            if os.path.isdir(path):
                continue
            info = zipfile.ZipInfo(os.path.relpath(path, top).replace(os.sep, "/"), (2026, 1, 1, 0, 0, 0))
            info.compress_type = zipfile.ZIP_DEFLATED
            info.external_attr = 0o644 << 16
            with open(path, "rb") as file:
                out.writestr(info, file.read())


def main():
    if len(sys.argv) != 4:
        sys.exit(__doc__)
    here, there, out = (os.path.abspath(a) for a in sys.argv[1:])
    os.makedirs(out)
    made = [os.path.join(out, NAME + "-Linux-x86_64.tar.xz"), os.path.join(out, NAME + "-Windows-x64.zip")]
    linux(here, made[0])
    windows(there, made[1])
    with open(os.path.join(out, "SHA256SUMS.txt"), "w", newline="\n") as sums:
        for path in made:
            with open(path, "rb") as file:
                line = "%s  %s" % (hashlib.sha256(file.read()).hexdigest(), os.path.basename(path))
            print(line, os.path.getsize(path), "bytes")
            sums.write(line + "\n")


if __name__ == "__main__":
    main()
