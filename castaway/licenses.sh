#!/bin/bash
set -eu
ROOT=$(cd "$(dirname "$(readlink -f "$0")")/.." && pwd)
SYSTEM=$1 TOOLS=$2 OUT=$3
SOURCE=https://github.com/zhutra/castaway-recomp
G=$ROOT/pcsx2-gs
mkdir -p "$OUT/libraries"
cp "$ROOT/LICENSE" "$OUT/GPL-3.0.txt"
cp "$ROOT/NOTICE.txt" "$OUT/NOTICE.txt"
cp "$ROOT/LICENSE-MIT.txt" "$OUT/ps2-native-recomp-MIT.txt"
cp "$G/COPYING.GPLv3" "$OUT/PCSX2.txt"
cp "$ROOT/third_party/karla/Karla.txt" "$OUT/font-Karla.txt"
L=$OUT/libraries
cp "$G/3rdparty/fmt/LICENSE" "$L/fmt.txt"
cp "$G/3rdparty/fast_float/LICENSE-MIT" "$L/fast_float.txt"
cp "$G/3rdparty/vulkan/LICENSE.txt" "$L/Vulkan-Headers.txt"
cp "$G/shaderc/LICENSE" "$L/shaderc.txt"
cp "$ROOT/runtime/src/ipu/NOTICE" "$L/Play-MPEG-tables.txt"
top() { awk '/\*\//{print; exit} /^#(pragma|include|ifndef|define)/{exit} {print}' "$1"; }
tail -n 45 "$ROOT/third_party/stb/stb_truetype.h" > "$L/stb_truetype.txt"
top "$G/3rdparty/include/xxhash.h" > "$L/xxHash.txt"
head -n 40 "$ROOT/runtime/src/gs/gpu/xxh3.hpp" | grep '^//' > "$L/xxHash-xxh3.txt"
cp "$ROOT/third_party/sdl2-src/LICENSE.txt" "$L/SDL2.txt"
cp -r "$ROOT/third_party/wgpu-licenses" "$L/wgpu-native"

{
  echo "Source code"
  echo "==========="
  echo
  echo "The programs in this download are free software under the GNU General Public License, version 3."
  echo "Their complete source code, with the scripts that build them, is free to download:"
  echo "  $SOURCE"
  echo "Take the source of the same release as this download."
  echo
  echo "Libraries that are used unchanged:"
  echo "  SDL2 2.32.10: https://github.com/libsdl-org/SDL/releases/tag/release-2.32.10"
  echo "  wgpu-native 29.0.1.1: https://github.com/gfx-rs/wgpu-native/tree/v29.0.1.1"
  echo
} > "$OUT/SOURCE-CODE.txt"

D=$ROOT/third_party/shaderc
cp "$D/LICENSE" "$L/shaderc.txt"
cp "$D/third_party/glslang/LICENSE.txt" "$L/glslang.txt"
cp "$D/third_party/spirv-tools/LICENSE" "$L/SPIRV-Tools.txt"
cp "$D/third_party/spirv-headers/LICENSE" "$L/SPIRV-Headers.txt"

if [ "$SYSTEM" = windows ]; then
  cp "$G/3rdparty/winwil/LICENSE" "$L/wil.txt"
  cat "$G"/3rdparty/d3d12memalloc/{LICENSE,NOTICES}.txt > "$L/D3D12MemoryAllocator.txt"
  cp "$ROOT/third_party/python-windows/LICENSE.txt" "$OUT/Python.txt"
  W=$ROOT/third_party/llvm-mingw-windows
  cp "$W/LICENSE.TXT" "$OUT/llvm-mingw.txt"
  for f in "$W"/x86_64-w64-mingw32/share/mingw32/COPYING*.txt; do cp "$f" "$OUT/mingw-$(basename "$f" | sed 's/^COPYING\.//')"; done
  {
    echo "The compiler in program/tools is llvm-mingw 20260908, unchanged (LLVM and MinGW-w64). It also built the programs:"
    echo "  https://github.com/mstorsjo/llvm-mingw/tree/20260908"
    echo "shaderc 2026.1 with glslang 16.2.0, SPIRV-Tools 2026.1 and SPIRV-Headers 1.4.341.0, from Ubuntu's source packages:"
    echo "  https://launchpad.net/ubuntu/+source/shaderc/2026.1-1  https://launchpad.net/ubuntu/+source/glslang/16.2.0-2"
    echo "  https://launchpad.net/ubuntu/+source/spirv-tools/2026.1-1  https://launchpad.net/ubuntu/+source/spirv-headers/1.6.1%2B1.4.341.0-1"
    echo "Python 3.13.16, unchanged: https://www.python.org/downloads/release/python-31316/"
  } >> "$OUT/SOURCE-CODE.txt"
  exit 0
fi

S=$ROOT/third_party/linux-sysroot U=$OUT/ubuntu
mkdir -p "$U"
one() {
  local version source
  read -r source version < <(awk -v p="$1" '/^Package: /{on=($2==p); v=""; s=p} on&&/^Source: /{s=$2; if($3!="")sv=substr($3,2,length($3)-2); else sv=""} on&&/^Version: /{v=$2} on&&/^$/{print s, (sv!=""?sv:v); sv=""; exit}' "$2/var/lib/dpkg/status")
  [ -n "${version:-}" ] || { echo "no package $1 in Ubuntu $3" >&2; exit 1; }
  cp -L "$2/usr/share/doc/$1/copyright" "$U/$1-$3.txt"
  case $version in
    *~ppa*) echo "$1 (for Ubuntu $3, $source $version): https://launchpad.net/~ubuntu-toolchain-r/+archive/ubuntu/test/+packages"; return ;;
  esac
  echo "$1 (Ubuntu $3): https://launchpad.net/ubuntu/+source/$source/${version//+/%2B}"
}
packages=$(for f in "$TOOLS"/compiler/lib/*.so*; do n=$(basename "$f"); f=$(readlink -f "/lib/x86_64-linux-gnu/$n" 2> /dev/null || true); [ -e "$f" ] || f=$(ldconfig -p | awk -v n="$n" '$1==n{print $NF; exit}'); f=$(readlink -f "$f")
  { dpkg -S "$f" || dpkg -S "${f#/usr}"; } 2> /dev/null | head -1 | cut -d: -f1; done | sort -u)
{
  echo "  shaderc 2026.1 with glslang 16.2.0, SPIRV-Tools 2026.1 and SPIRV-Headers 1.4.341.0, from Ubuntu's source packages:"
  echo "    https://launchpad.net/ubuntu/+source/shaderc/2026.1-1  https://launchpad.net/ubuntu/+source/glslang/16.2.0-2"
  echo "    https://launchpad.net/ubuntu/+source/spirv-tools/2026.1-1  https://launchpad.net/ubuntu/+source/spirv-headers/1.6.1%2B1.4.341.0-1"
  echo
  echo "The compiler, the C library's files and Python in program/tools come unchanged from Ubuntu. Their licenses are in ubuntu/."
  echo "The exact source code of each is free to download from Ubuntu:"
  for p in clang-21 lld-21 libclang-common-21-dev $packages; do one "$p" "" 26.04; done | sort -u
  for p in libc6 libc6-dev linux-libc-dev libgcc-13-dev libstdc++-13-dev python3.10-minimal libpython3.10-minimal libpython3.10-stdlib zlib1g libexpat1; do one "$p" "$S" 22.04; done | sort -u
} >> "$OUT/SOURCE-CODE.txt"
mkdir -p "$U/common-licenses"; for f in "$S"/usr/share/common-licenses/*; do cp -L "$f" "$U/common-licenses/"; done
