#!/usr/bin/env python3
"""castaway/wgpu_licenses.py: fills third_party/wgpu-licenses with the license texts of wgpu-native 29.0.1.1 and of every Rust library that
its Cargo.lock names, for castaway/licenses.sh. For developers; downloads wgpu-native's source and each library's source from their own
pages, checked against the checksums in Cargo.lock, and keeps only the license files."""
import concurrent.futures
import hashlib
import io
import os
import re
import sys
import tarfile
import tomllib
import urllib.request

OUT = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "third_party", "wgpu-licenses")
SOURCE = "https://github.com/gfx-rs/wgpu-native/archive/refs/tags/v29.0.1.1.tar.gz"
NAMES = re.compile(r"(licen[cs]e|copying|copyright|notice|unlicense)", re.I)


def fetch(url):
    with urllib.request.urlopen(urllib.request.Request(url, headers={"User-Agent": "license-collector"}), timeout=60) as answer:
        return answer.read()


def texts(archive):
    """name -> text of the license files at the top of the archive, and its Cargo.toml/.lock"""
    found = {}
    with tarfile.open(fileobj=io.BytesIO(archive), mode="r:gz") as tar:
        for member in tar:
            parts = member.name.split("/")
            if member.isfile() and len(parts) == 2 and (NAMES.search(parts[1]) or parts[1] in ("Cargo.toml", "Cargo.lock")):
                found[parts[1]] = tar.extractfile(member).read()
    return found


def crate(package):
    name, version = package["name"], package["version"]
    data = fetch("https://static.crates.io/crates/%s/%s-%s.crate" % (name, name, version))
    if hashlib.sha256(data).hexdigest() != package["checksum"]:
        sys.exit("%s %s: wrong checksum" % (name, version))
    return package, texts(data)


def main():
    if os.path.exists(OUT):
        sys.exit("already there: " + OUT)
    own = texts(fetch(SOURCE))
    packages = [p for p in tomllib.loads(own["Cargo.lock"].decode())["package"]]
    others = [p for p in packages if not p.get("source", "").startswith("registry+")]
    os.makedirs(OUT)
    index, same = [], {}

    def write(title, files):
        license = tomllib.loads(files["Cargo.toml"].decode()).get("package", {}).get("license", "see its files") if "Cargo.toml" in files else "see its files"
        kept = []
        for name, text in sorted(files.items()):
            if name in ("Cargo.toml", "Cargo.lock"):
                continue
            key = hashlib.sha256(text).hexdigest()
            if key not in same:
                same[key] = re.sub(r"[^A-Za-z0-9._-]", "_", "%s-%s" % (title.split()[0], name))
                with open(os.path.join(OUT, same[key]), "wb") as out:
                    out.write(text)
            kept.append(same[key])
        index.append("%s: %s%s" % (title, license, " (%s)" % ", ".join(kept) if kept else ""))

    write("wgpu-native 29.0.1.1", own)
    with concurrent.futures.ThreadPoolExecutor(4) as pool:
        for package, files in pool.map(crate, [p for p in packages if p not in others]):
            write("%s %s" % (package["name"], package["version"]), files)
    for package in others:
        if package["name"] != "wgpu-native":
            index.append("%s %s: part of wgpu, %s" % (package["name"], package["version"], package.get("source", "in wgpu-native's own source")))
    with open(os.path.join(OUT, "LIST.txt"), "w") as out:
        out.write("wgpu-native and the Rust libraries its Cargo.lock names, with their licenses. Not all of them are in every build.\n\n" + "\n".join(index) + "\n")
    print("%d libraries, %d texts" % (len(index), len(same)))


if __name__ == "__main__":
    main()
