"""first_start_windows.py [disc image]: castaway/first_start.sh for Windows, started by "The Sims 2 Castaway.exe" (host/first_start.cpp) with
the small Python in tools/castaway. Checks the image, copies the game's files, translates the game's program into C++ and builds the game,
with the tools in tools/castaway only. The same steps, checks and messages as the .sh file: change both.
  --is-copied: exit code 0 when the disc image is not needed anymore
"""
import concurrent.futures
import ctypes
import hashlib
import os
import shutil
import subprocess
import sys
import threading
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path[:0] = [os.path.join(ROOT, "castaway"), os.path.join(ROOT, "scripts")]


def at(*parts):
    return os.path.join(ROOT, *parts)


DATA = os.environ.get("CASTAWAY_DATA") or ROOT
GAME, WORK, TOOLS = os.path.join(DATA, "games", "castaway"), os.path.join(DATA, "build", "first-start"), at("tools", "castaway")
RUN = os.path.join(DATA, "build", "native-castaway", "ps2run.exe")
CXX = os.path.join(TOOLS, "compiler", "bin", "clang++.exe")
EERECOMP, VURECOMP = os.path.join(TOOLS, "bin", "eerecomp.exe"), os.path.join(TOOLS, "bin", "vurecomp.exe")
PROGRAM = "SLUS_216.64"
DISC = os.path.join(GAME, "disc.iso")
HIDDEN, BELOW_NORMAL = 0x08000000, 0x00004000


def from_objects(*parts):
    """A part of this program as seen from the objects folder, where the compiler runs."""
    try:
        return os.path.relpath(at(*parts), os.path.join(WORK, "objects")).replace("\\", "/")
    except ValueError:
        return at(*parts).replace("\\", "/")


FLAGS = ["-DPS2_GPU", "-I../code", "-isystem", from_objects("runtime", "include"),
         *"-mavx2 -ffp-contract=off -O3 -DNDEBUG -std=gnu++20 -Wno-unused-label -Wno-unused-variable".split()]


def say(line):
    print(line, flush=True)


def step(number):
    say("::step %d" % number)
    say("::progress 0")


def fail(sentence):
    say("::error " + sentence)
    os._exit(1)


def run(command, **more):
    return subprocess.run(command, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                          creationflags=HIDDEN | BELOW_NORMAL, **more)


def python(*arguments):
    return [sys.executable, "-X", "utf8", "-B", *arguments]


def remove(*paths):
    for path in paths:
        if os.path.isdir(path):
            shutil.rmtree(path)
        elif os.path.lexists(path):
            os.remove(path)


def free_memory():
    """Free memory in GB."""
    class Status(ctypes.Structure):
        _fields_ = [("length", ctypes.c_ulong), ("load", ctypes.c_ulong)] + [(name, ctypes.c_ulonglong) for name in (
            "total", "free", "total_page", "free_page", "total_virtual", "free_virtual", "free_extended")]
    status = Status()
    status.length = ctypes.sizeof(status)
    ctypes.windll.kernel32.GlobalMemoryStatusEx(ctypes.byref(status))
    return status.free / 1e9


def make_sparse(path):
    """The empty parts of the copied image then take no space (NTFS; elsewhere this does nothing)."""
    kernel = ctypes.WinDLL("kernel32")
    kernel.CreateFileW.restype = ctypes.c_void_p
    handle = kernel.CreateFileW(ctypes.c_wchar_p(path), 0x40000000, 7, None, 2, 0x80, None)
    if handle in (None, ctypes.c_void_p(-1).value):
        return
    done = ctypes.c_ulong()
    kernel.DeviceIoControl(ctypes.c_void_p(handle), 0x000900C4, None, 0, None, 0, ctypes.byref(done), None)
    kernel.CloseHandle(ctypes.c_void_p(handle))


def lock():
    """One build at a time. The lock ends with this program."""
    import msvcrt
    file = open(os.path.join(WORK, "lock"), "wb")
    for _ in range(12):
        try:
            msvcrt.locking(file.fileno(), msvcrt.LK_NBLCK, 1)
            return file
        except OSError:
            time.sleep(0.5)
    fail("The game is already being built in another window.")


def replace(new, target):
    for attempt in range(20):
        try:
            return os.replace(new, target)
        except OSError:
            if attempt == 19:
                raise
            time.sleep(0.5)


def check(image):
    for path in (CXX, EERECOMP, VURECOMP, os.path.join(TOOLS, "lib", "libps2runtime.a"), at("castaway", "vu1.txt")):
        if not os.path.isfile(path):
            fail("A part of this program is missing: " + path)
    if not ctypes.windll.kernel32.IsProcessorFeaturePresent(40):
        fail("This computer's processor is too old for the game: it has no AVX2.")
    if image:
        result = run(python(at("castaway", "first_start.py"), "check", image))
        if result.returncode:
            lines = result.stdout.decode("utf-8", "replace").split("\n")
            fail("%s: %s" % (os.path.basename(image), next((l.strip() for l in reversed(lines) if l.strip()), "This file can't be read.")))


def copy(image):
    free = shutil.disk_usage(GAME).free / (1 << 30)
    if free < 2:
        fail("Not enough free disk space: 2 GB are needed, %d GB are free." % free)
    part = DISC + ".part"
    remove(part)
    make_sparse(part)
    with subprocess.Popen(python(at("castaway", "first_start.py"), "copy", image, part), stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                          stderr=subprocess.STDOUT, creationflags=HIDDEN | BELOW_NORMAL) as process:
        for line in process.stdout:
            say(line.decode("utf-8", "replace").rstrip())
    if process.returncode:
        remove(part)
        fail("%s: This file is damaged or could not be read to the end. Copy it from your disc again." % os.path.basename(image))
    replace(part, DISC)


def made_by():
    digest = hashlib.sha256()
    libraries = sorted(name for name in os.listdir(os.path.join(TOOLS, "lib")) if name.endswith(".a"))
    for path in [EERECOMP, VURECOMP] + [os.path.join(TOOLS, "lib", name) for name in libraries] + [
            at("castaway", name) for name in ("castaway.pnach", "entries.txt", "vu1.txt", "first_start_windows.py")] + [at("scripts", "pnach.py")]:
        with open(path, "rb") as file:
            digest.update(file.read())
    return digest.hexdigest()


def translate():
    finished, by = os.path.join(WORK, "code", "finished"), made_by()
    if os.path.isfile(finished) and open(finished).read() == by:
        return
    code, objects = os.path.join(WORK, "code"), os.path.join(WORK, "objects")
    remove(code, objects, *[os.path.join(GAME, name) for name in ("patched", "patches.txt", "toggles.txt", "wide.txt")])
    for folder in (code, os.path.join(WORK, "vu0"), os.path.join(GAME, "disc"), os.path.join(GAME, "patched")):
        os.makedirs(folder, exist_ok=True)
    log = open(os.path.join(WORK, "translate.log"), "wb")

    def do(command):
        result = run(command)
        log.write(result.stdout)
        log.flush()
        if result.returncode:
            say("\n".join(result.stdout.decode("utf-8", "replace").splitlines()[-5:]))
            fail("Translating the game failed.")
        return result.stdout.decode("utf-8", "replace")

    program, patched, pnach = os.path.join(GAME, "disc", PROGRAM), os.path.join(GAME, "patched", PROGRAM), at("scripts", "pnach.py")
    do(python(at("scripts", "disc.py"), "extract", DISC, os.path.join(GAME, "disc"), "SYSTEM.CNF", PROGRAM))
    crc = do(python(pnach, "crc", program)).strip()
    do(python(pnach, "apply", program, patched, os.path.join(GAME, "patches.txt"), "--crc", crc, "--section", "Widescreen 16:9",
              "--section", "60 FPS", at("castaway", "castaway.pnach")))
    toggles = os.path.join(GAME, "toggles.txt")
    entries = os.path.join(GAME, "entries.txt")
    shutil.copyfile(at("castaway", "entries.txt"), entries)
    do([EERECOMP, patched, "--entries", entries, *(["--toggles", toggles] if os.path.isfile(toggles) else []), "--out", code])
    do(python(at("castaway", "first_start.py"), "vu", program, os.path.join(WORK, "vu1")))
    do([VURECOMP, os.path.join(WORK, "vu1"), code, "--vu0-dir", os.path.join(WORK, "vu0"), "--elf", patched])
    do(python(at("castaway", "buttons.py"), DISC, os.path.join(GAME, "buttons")))
    if not os.path.isfile(os.path.join(code, "table.cpp")):
        fail("Translating the game failed.")
    log.close()
    with open(finished, "w") as file:
        file.write(by)


def build():
    code, objects = os.path.join(WORK, "code"), os.path.join(WORK, "objects")
    os.makedirs(objects, exist_ok=True)
    threads = os.cpu_count() or 1
    jobs = max(1, min(threads * 3 // 4, int(free_memory())))
    jobs = int(os.environ.get("CASTAWAY_JOBS") or jobs)
    say("%d jobs at a time, %d threads, %d GB of free memory" % (jobs, threads, free_memory()))
    sizes = {name[:-4]: os.path.getsize(os.path.join(code, name)) for name in os.listdir(code) if name.endswith(".cpp")}
    names, total, guard = sorted(sizes, key=lambda name: (-sizes[name], name)), sum(sizes.values()), threading.Lock()
    done = 0

    def compile_one(name):
        nonlocal done
        if not os.path.isfile(os.path.join(objects, name + ".o")):
            result = run([CXX, *FLAGS, "-c", "../code/%s.cpp" % name, "-o", name + ".o.part"], cwd=objects)
            if result.returncode:
                say(name + ".cpp:\n" + "\n".join(result.stdout.decode("utf-8", "replace").splitlines()[:20]))
                fail("Building the game failed.")
            replace(os.path.join(objects, name + ".o.part"), os.path.join(objects, name + ".o"))
        with guard:
            done += sizes[name]
            say("::progress %d" % (done * 99 // total))

    with concurrent.futures.ThreadPoolExecutor(jobs) as pool:
        list(pool.map(compile_one, names))
    with open(os.path.join(TOOLS, "lib", "link.txt")) as file:
        link = [from_objects(*word[9:].split("/")) if word.startswith("../../../") else word for word in file.read().split()]
    with open(os.path.join(objects, "objects.txt"), "w", newline="\n") as file:
        file.write("\n".join(name + ".o" for name in sorted(names)) + "\n")
    at_objects = link.index("@objects")
    link[at_objects:at_objects + 1] = ["@objects.txt"]
    result = run([CXX, *link], cwd=objects)
    if result.returncode or not os.path.isfile(os.path.join(objects, "ps2run.exe")):
        say(result.stdout.decode("utf-8", "replace")[-3000:])
        fail("Building the game failed.")
    part = RUN + ".part"
    shutil.copyfile(os.path.join(objects, "ps2run.exe"), part)
    with open(part, "rb+") as file:
        os.fsync(file.fileno())
    replace(part, RUN)
    version = at("castaway", "version")
    if os.path.isfile(version):
        shutil.copyfile(version, RUN + ".version")
    remove(*[os.path.join(WORK, name) for name in ("code", "objects", "vu1", "vu0")])


def built():
    if not os.path.isfile(RUN):
        return False
    version = at("castaway", "version")
    if not os.path.isfile(version):
        return True
    try:
        with open(version) as new, open(RUN + ".version") as now:
            return new.read() == now.read()
    except OSError:
        return False


def main():
    image = sys.argv[1] if len(sys.argv) > 1 else ""
    copied = os.path.isfile(DISC)
    if image == "--is-copied":
        sys.exit(0 if copied else 1)
    if not image and not copied:
        sys.exit(__doc__)
    step(1)
    check(image)
    try:
        for folder in (WORK, GAME, os.path.dirname(RUN)):
            os.makedirs(folder, exist_ok=True)
        held = lock()
    except OSError:
        fail("Can't write to this folder: " + DATA)
    try:
        step(2)
        if not copied:
            copy(image)
        if not built():
            step(3)
            translate()
            step(4)
            build()
    except OSError as error:
        fail("%s" % error)
    held.close()
    say("::progress 100")
    say("::done")


if __name__ == "__main__":
    main()
