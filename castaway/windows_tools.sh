#!/bin/bash
set -eu
ROOT=$(cd "$(dirname "$(readlink -f "$0")")/.." && pwd)
OUT=$1; [ ! -e "$OUT" ] || { echo "already there: $OUT" >&2; exit 1; }
mkdir -p "$OUT"; OUT=$(cd "$OUT" && pwd)
M=$ROOT/third_party/llvm-mingw W=$ROOT/third_party/llvm-mingw-windows B=$ROOT/build/release-windows X=x86_64-w64-mingw32 JOBS=${JOBS:-$(nproc)}
mkdir -p "$ROOT/build/stub"
echo '// stands for a game when only the parts around it are built (castaway/linux_tools.sh): nothing of a game' > "$ROOT/build/stub/stub.cpp"
N=$ROOT/build/windows-names; mkdir -p "$N"
for h in Windows.h ShlObj.h Psapi.h KnownFolders.h VersionHelpers.h WeakReference.h; do echo "#include <${h,,}>" > "$N/$h"; done
[ -f "$B/build.ninja" ] || cmake -S "$ROOT" -B "$B" -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_TOOLCHAIN_FILE="$ROOT/cmake/win-x86_64-mingw.cmake" \
  "-DCMAKE_CXX_FLAGS=-mavx2 -ffp-contract=off -ffile-prefix-map=$ROOT=. -idirafter $N" -DPS2_GENERATED="$ROOT/build/stub" -DPS2_GS_PCSX2=ON -DPS2_REQUIRE_SDL2=ON -DPS2_LIVE_DEFAULT_CXX=clang++
ninja -C "$B" build.ninja
command=$(ninja -C "$B" -t commands ps2run.exe | grep -E -- '-o ps2run\.exe' | tail -1)
objects=$(tr ' ' '\n' <<< "$command" | grep -E '^CMakeFiles/ps2run.dir/.*\.(o|obj|res)$')
ninja -C "$B" -j "$JOBS" eerecomp vurecomp ps2runtime ps2pcsx2gs ps2firststart $objects

S=$ROOT/build/shaderc-windows
if [ ! -f "$S/shaderc_shared.dll" ]; then
  cmake -S "$ROOT/third_party/shaderc" -B "$S/build" -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_TOOLCHAIN_FILE="$ROOT/cmake/win-x86_64-mingw.cmake" \
    "-DCMAKE_C_FLAGS=-ffile-prefix-map=$ROOT=." "-DCMAKE_CXX_FLAGS=-ffile-prefix-map=$ROOT=." -DCMAKE_SHARED_LINKER_FLAGS=-static \
    -DSHADERC_SKIP_TESTS=ON -DSHADERC_SKIP_EXAMPLES=ON -DSPIRV_SKIP_TESTS=ON -DSPIRV_WERROR=OFF
  ninja -C "$S/build" -j "$JOBS" shaderc_shared
  cp "$(find "$S/build/libshaderc" -name '*shaderc_shared.dll')" "$S/shaderc_shared.dll"; "$M/bin/llvm-strip" "$S/shaderc_shared.dll"
fi

mkdir -p "$OUT/bin" "$OUT/lib/host"
cp "$S/shaderc_shared.dll" "$OUT/lib/"
cp "$B/eerecomp.exe" "$B/vurecomp.exe" "$OUT/bin/"
cp "$B/ps2firststart.exe" "$OUT/The Sims 2 Castaway.exe"
"$M/bin/llvm-strip" "$OUT/bin/"*.exe "$OUT/The Sims 2 Castaway.exe"
python3 -I - "$B" "$OUT/lib" "$command" <<'P'
import os, shlex, shutil, sys
build, lib, command = sys.argv[1:]
words, out, i = shlex.split(command.split("&&")[1] if command.startswith(":") else command)[1:], [], 0
while i < len(words):
    word = words[i]
    i += 1
    if word == "-Xlinker" and i < len(words) and words[i].startswith("--dependency-file"):
        i += 1
        continue
    if word == "-idirafter":
        i += 1
        continue
    if word.startswith(("-ffile-prefix-map", "-L", "-Wl,--out-implib", "-Wl,--major-image", "-Wl,--minor-image", "-Wl,--dependency-file")):
        continue
    if word == "-o":
        out += ["-o", "ps2run.exe"]
        i += 1
        continue
    if word.endswith("libps2game.a"):
        out.append("@objects")
        continue
    path = os.path.join(build, word)
    if not word.startswith("-") and os.path.isfile(path):
        host = word.startswith("CMakeFiles/ps2run.dir")
        name = os.path.basename(word)
        target = os.path.join(lib, "host", name) if host else os.path.join(lib, name)
        if not os.path.exists(target):
            shutil.copyfile(path, target)
        out.append("../../../tools/castaway/lib/" + ("host/" if host else "") + name)
        continue
    out.append(word)
assert out.count("@objects") == 1, out
assert not any(os.path.dirname(build) in word for word in out), out
open(os.path.join(lib, "link.txt"), "w", newline="\n").write("\n".join(out) + "\n")
print("\n".join(out))
P
"$M/bin/llvm-strip" --strip-debug "$OUT"/lib/*.a

C=$OUT/compiler
mkdir -p "$C/bin" "$C/$X/lib"
for f in "$W"/bin/{clang++.exe,ld.lld.exe,libclang-cpp.dll,libLLVM-*.dll,libc++.dll,libunwind.dll,libwinpthread-1.dll} "$W"/bin/clang-[0-9]*.exe "$W"/bin/{libffi-*.dll,x86_64-pc-windows-gnu.cfg,x86_64-w64-windows-gnu.cfg,mingw32-common.cfg}; do
  [ ! -f "$f" ] || cp "$f" "$C/bin/"
done
cp -r "$W/include" "$C/"
clang=$(basename "$(ls -d "$W"/lib/clang/*)")
mkdir -p "$C/lib/clang/$clang/lib/windows"
cp -r "$W/lib/clang/$clang/include" "$C/lib/clang/$clang/"
cp "$W/lib/clang/$clang/lib/windows/libclang_rt.builtins-x86_64.a" "$C/lib/clang/$clang/lib/windows/"
[ ! -d "$W/$X/include" ] || cp -rL "$W/$X/include" "$C/$X/"
cp "$W/$X"/lib/*.o "$C/$X/lib/"
libraries=$(grep '^-l' "$OUT/lib/link.txt" | sort -u | sed 's/^-l//')
for l in mingw32 mingwex moldname ucrt msvcrt kernel32 user32 advapi32 shell32 ntdll gdi32 ws2_32 crypt32 bcrypt c++ c++abi c++experimental unwind winpthread pthread m $libraries; do
  for f in "$W/$X/lib/lib$l.a" "$W/$X/lib/lib$l.dll.a"; do [ ! -f "$f" ] || cp "$f" "$C/$X/lib/"; done
done
mkdir -p "$OUT/python"; cp "$ROOT"/third_party/python-windows/* "$OUT/python/"
du -sh "$OUT"
