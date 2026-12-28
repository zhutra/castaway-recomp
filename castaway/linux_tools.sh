#!/bin/bash
set -eu
ROOT=$(cd "$(dirname "$(readlink -f "$0")")/.." && pwd)
OUT=$1; [ ! -e "$OUT" ] || { echo "already there: $OUT" >&2; exit 1; }
mkdir -p "$OUT"; OUT=$(cd "$OUT" && pwd)
S=$ROOT/third_party/linux-sysroot A=x86_64-linux-gnu V=21 L=/usr/lib/llvm-21 JOBS=${JOBS:-$(nproc)} P=$ROOT/build/release-parts
old=(--sysroot="$S" --gcc-install-dir="$S/usr/lib/gcc/$A/13" -ffile-prefix-map="$ROOT=.")
export PKG_CONFIG_LIBDIR=$S/usr/lib/$A/pkgconfig:$S/usr/share/pkgconfig PKG_CONFIG_SYSROOT_DIR=$S
common=(-G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER=clang-$V -DCMAKE_CXX_COMPILER=clang++-$V
  -DCMAKE_AR=$L/bin/llvm-ar -DCMAKE_RANLIB=$L/bin/llvm-ranlib)
link="-fuse-ld=lld -static-libstdc++ -static-libgcc"

if [ ! -f "$P/sdl2/lib/libSDL2.a" ]; then
  cmake -S "$ROOT/third_party/sdl2-src" -B "$P/sdl2-build" "${common[@]}" "-DCMAKE_C_FLAGS=${old[*]}" "-DCMAKE_EXE_LINKER_FLAGS=-fuse-ld=lld" \
    "-DCMAKE_SHARED_LINKER_FLAGS=-fuse-ld=lld" -DCMAKE_FIND_ROOT_PATH="$S" -DCMAKE_FIND_ROOT_PATH_MODE_LIBRARY=ONLY -DCMAKE_FIND_ROOT_PATH_MODE_INCLUDE=ONLY \
    -DCMAKE_LIBRARY_ARCHITECTURE=$A -DSDL_SHARED=OFF -DSDL_STATIC=ON -DSDL_TEST=OFF -DSDL2_DISABLE_SDL2MAIN=ON -DCMAKE_INSTALL_PREFIX="$P/sdl2" -DCMAKE_INSTALL_LIBDIR=lib
  ninja -C "$P/sdl2-build" -j "$JOBS" install
fi
for need in X11 WAYLAND PULSEAUDIO ALSA; do
  grep -rqE "define SDL_(VIDEO|AUDIO)_DRIVER_$need 1" "$P/sdl2-build/include-config-release" "$P/sdl2-build/include" 2> /dev/null || { echo "SDL2 was built without $need" >&2; exit 1; }
done

if [ ! -f "$P/shaderc/libshaderc_shared.so.1" ]; then
  cmake -S "$ROOT/third_party/shaderc" -B "$P/shaderc-build" "${common[@]}" "-DCMAKE_C_FLAGS=${old[*]}" "-DCMAKE_CXX_FLAGS=${old[*]}" \
    "-DCMAKE_EXE_LINKER_FLAGS=$link" "-DCMAKE_SHARED_LINKER_FLAGS=$link -Wl,--exclude-libs,ALL" -DSHADERC_SKIP_TESTS=ON -DSHADERC_SKIP_EXAMPLES=ON -DSPIRV_SKIP_TESTS=ON -DSPIRV_WERROR=OFF
  ninja -C "$P/shaderc-build" -j "$JOBS" shaderc_shared
  mkdir -p "$P/shaderc"; cp -L "$P/shaderc-build/libshaderc/libshaderc_shared.so.1" "$P/shaderc/"; llvm-strip-$V "$P/shaderc/libshaderc_shared.so.1"
fi

B=$ROOT/build/release-linux
mkdir -p "$ROOT/build/stub"
echo '// stands for a game when only the parts around it are built (castaway/linux_tools.sh): nothing of a game' > "$ROOT/build/stub/stub.cpp"
[ -f "$B/build.ninja" ] || cmake -S "$ROOT" -B "$B" "${common[@]}" "-DCMAKE_CXX_FLAGS=-mavx2 -ffp-contract=off ${old[*]}" "-DCMAKE_EXE_LINKER_FLAGS=$link" \
  -DPS2_GENERATED="$ROOT/build/stub" -DPS2_GS_PCSX2=ON -DPS2_REQUIRE_SDL2=ON -DPS2_LIVE_DEFAULT_CXX=clang++ -DSDL2_DIR="$P/sdl2/lib/cmake/SDL2" -DPS2_X11_HEADERS="$S/usr/include" -DPS2_WAYLAND_HEADERS="$S/usr/include"
objects=$(ninja -C "$B" -t commands ps2run | tail -1 | tr ' ' '\n' | grep '^CMakeFiles/ps2run.dir/host/.*\.o$')
ninja -C "$B" -j "$JOBS" eerecomp vurecomp ps2runtime ps2pcsx2gs ps2firststart $objects

mkdir -p "$OUT/bin" "$OUT/lib/host"
cp "$B/eerecomp" "$B/vurecomp" "$B/ps2firststart" "$OUT/bin/"; llvm-strip-$V "$OUT/bin/"*
for o in $objects; do cp "$B/$o" "$OUT/lib/host/"; done
cp "$B/libps2runtime.a" "$B/libps2pcsx2gs.a" "$P/sdl2/lib/libSDL2.a" "$P/shaderc/libshaderc_shared.so.1" "$ROOT/third_party/wgpu-native/lib/libwgpu_native.a" "$OUT/lib/"
llvm-strip-$V --strip-debug "$OUT"/lib/*.a

C=$OUT/compiler
mkdir -p "$C"/{bin,lib/clang,libexec,sysroot/usr/lib,sysroot/usr/include}
cp -L $L/bin/clang "$C/libexec/clang"; cp -L $L/bin/lld "$C/libexec/ld.lld"
cp -rL $L/lib/clang/$V "$C/lib/clang/$V"; rm -rf "$C/lib/clang/$V/lib"
{ ldd $L/bin/clang $L/bin/lld | awk '$2=="=>"{print $3}'; echo /lib64/ld-linux-x86-64.so.2; } | sort -u | while read -r f; do cp -L "$f" "$C/lib/"; done
T=$C/sysroot/usr
mkdir -p "$T/include/$A" "$T/lib/gcc/$A/13" "$T/lib/$A" "$T/lib64"
cp -rL "$S/usr/include/c++" "$S/usr/include/linux" "$S/usr/include/asm-generic" "$T/include/"
rm -rf "$T/include/c++/11"
for d in asm bits gnu sys c++; do cp -rL "$S/usr/include/$A/$d" "$T/include/$A/"; done
for f in fpu_control.h ieee754.h a.out.h; do [ ! -f "$S/usr/include/$A/$f" ] || cp "$S/usr/include/$A/$f" "$T/include/$A/"; done
rm -rf "$T/include/$A/c++/11"
sed 's/^\/\.$//' "$S/var/lib/dpkg/info/libc6-dev:amd64.list" 2> /dev/null | grep '^/usr/include/.*\.h$' | while read -r h; do mkdir -p "$C/sysroot$(dirname "$h")"; cp -L "$S$h" "$C/sysroot$h"; done
for f in crtbegin.o crtbeginS.o crtbeginT.o crtend.o crtendS.o libgcc.a libgcc_eh.a libstdc++.a; do cp -L "$S/usr/lib/gcc/$A/13/$f" "$T/lib/gcc/$A/13/"; done
for f in crt1.o Scrt1.o crti.o crtn.o libc.so libc_nonshared.a libm.so libmvec.so.1 libc.so.6 libm.so.6 libdl.a libpthread.a librt.a ld-linux-x86-64.so.2; do cp -L "$S/usr/lib/$A/$f" "$T/lib/$A/"; done
cp -L "$S/usr/lib/$A/ld-linux-x86-64.so.2" "$T/lib64/"; ln -s usr/lib "$C/sysroot/lib"; ln -s usr/lib64 "$C/sysroot/lib64"
for program in clang ld.lld; do
  cat > "$C/bin/$program" <<'W'
#!/bin/bash
unset LD_PRELOAD LD_LIBRARY_PATH
D=$(cd "$(dirname "$(readlink -f "$0")")/.." && pwd) N=${0##*/}
exec "$D/lib/ld-linux-x86-64.so.2" --library-path "$D/lib" --argv0 "$D/bin/$N" "$D/libexec/$N" "$@"
W
done
cat > "$C/bin/clang++" <<'W'
#!/bin/bash
unset LD_PRELOAD LD_LIBRARY_PATH
D=$(cd "$(dirname "$(readlink -f "$0")")/.." && pwd)
exec "$D/bin/clang" --driver-mode=g++ -no-canonical-prefixes --sysroot="$D/sysroot" --gcc-install-dir="$D/sysroot/usr/lib/gcc/x86_64-linux-gnu/13" \
  -resource-dir "$D/lib/clang/21" --ld-path="$D/bin/ld.lld" -static-libgcc -static-libstdc++ -Wno-unused-command-line-argument "$@"
W
chmod +x "$C/bin/"*

Y=$OUT/python
mkdir -p "$Y/bin" "$Y/lib"
cp -L "$S/usr/bin/python3.10" "$Y/bin/python3"; cp -r "$S/usr/lib/python3.10" "$Y/lib/"
(cd "$Y/lib/python3.10" && rm -rf -- test idlelib tkinter turtledemo ensurepip pydoc_data lib2to3 unittest asyncio distutils dist-packages sitecustomize.py config-* \
  lib-dynload/_{ssl,hashlib,sqlite3,curses,curses_panel,dbm,gdbm,tkinter,crypt,uuid,ctypes,bz2,lzma,testbuffer,decimal,test*,xx*,codecs_*,posixshmem,lsprof}*.so lib-dynload/{readline,nis,ossaudiodev,audioop,xxlimited}*.so)
find "$Y/lib" -name __pycache__ -prune -exec rm -rf -- {} +
for f in libz.so.1 libexpat.so.1; do cp -L "$S/usr/lib/$A/$f" "$Y/lib/"; done
cat > "$OUT/bin/python" <<'W'
#!/bin/bash
unset LD_PRELOAD LD_LIBRARY_PATH
P=$(cd "$(dirname "$(readlink -f "$0")")/../python" && pwd)
LD_LIBRARY_PATH=$P/lib PYTHONHOME=$P exec "$P/bin/python3" -B -s "$@"
W
chmod +x "$OUT/bin/python"
"$OUT/bin/python" -c 'import argparse, hashlib, importlib.util, json, struct, zipfile, zlib, http.client, urllib.request; hashlib.sha256()'

for f in "$OUT"/bin/{eerecomp,vurecomp,ps2firststart} "$OUT/lib/libshaderc_shared.so.1" "$Y/bin/python3" "$Y"/lib/python3.10/lib-dynload/*.so; do
  newest=$(llvm-readelf-$V -V "$f" | grep -o 'GLIBC_[0-9.]*' | sort -uV | tail -1)
  [ "$(printf '%s\n' "$newest" GLIBC_2.35 | sort -V | tail -1)" = GLIBC_2.35 ] || { echo "$f needs $newest" >&2; exit 1; }
  others=$(llvm-readelf-$V -d "$f" | grep NEEDED | grep -vE 'lib(c|m|dl|rt|pthread|util|z|expat)\.so|ld-linux' || true)
  [ -z "$others" ] || { echo "$f needs: $others" >&2; exit 1; }
done
du -sh "$OUT"
