#!/bin/bash
set -eu
here=$(cd "$(dirname "$(readlink -f "$0")")/.." && pwd)
. "$here/scripts/fetch_lib.sh"
T=$here/third_party D=$T/downloads
mkdir -p "$D"
get() {
  local name=${1##*/} to=$T/$3
  [ ! -e "$to" ] || return 0
  [ -f "$D/$name" ] || fetch_download "$name" "$D" "$name" "$1" "$2"
  [ "$(fetch_sha256 "$D/$name")" = "$2" ] || { echo "$name: wrong SHA-256" >&2; exit 1; }
  rm -rf -- "${to:?}.part"; mkdir -p "$to.part"
  case $name in *.zip) python3 -I -m zipfile -e "$D/$name" "$to.part" ;; *) tar -C "$to.part" -xf "$D/$name" ;; esac
  if [ -n "$4" ]; then mv "$to.part/$4" "$to"; rm -rf -- "${to:?}.part"; else mv "$to.part" "$to"; fi
  echo "$name in third_party/$3"
}
github=https://github.com
get $github/libsdl-org/SDL/releases/download/release-2.32.10/SDL2-2.32.10.tar.gz 5f5993c530f084535c65a6879e9b26ad441169b3e25d789d83287040a9ca5165 sdl2-src SDL2-2.32.10
get $github/libsdl-org/SDL/releases/download/release-2.32.10/SDL2-devel-2.32.10-mingw.zip f15cff5fca62ec9381a016ef1d42a95c638cd72d2f226ba5781c76fe43dbd1ac sdl2 SDL2-2.32.10/x86_64-w64-mingw32
get $github/gfx-rs/wgpu-native/releases/download/v29.0.1.1/wgpu-linux-x86_64-release.zip 95a4d90c071005a98d03eab348beaa6b07e16eb00d1dcdb9f8348f75eb97ec5a wgpu-native ""
get $github/gfx-rs/wgpu-native/releases/download/v29.0.1.1/wgpu-windows-x86_64-gnu-release.zip d471e3614733c1d4ddd61bfd19868356477d0d37bf531bf8c6cb64a7f579bd2a wgpu-native-win ""
get $github/mstorsjo/llvm-mingw/releases/download/20260908/llvm-mingw-20260908-ucrt-ubuntu-22.04-x86_64.tar.xz 2258c745e3155870c80793f3e8c80b28fbde11b9ff73c4c78783635b3440b092 llvm-mingw llvm-mingw-20260908-ucrt-ubuntu-22.04-x86_64
get $github/mstorsjo/llvm-mingw/releases/download/20260908/llvm-mingw-20260908-ucrt-x86_64.zip 1bcf74d06b724aeecaa6412ca85f5b26fb1da770e7cdcefa9263c9c5c3ad34b6 llvm-mingw-windows llvm-mingw-20260908-ucrt-x86_64
get https://www.python.org/ftp/python/3.13.16/python-3.13.16-embed-amd64.zip 97dae5274cc54867065e8d5a3226e48c35017ed332a0fdb0e27d5b5821961297 python-windows ""
ubuntu=https://archive.ubuntu.com/ubuntu/pool/universe/s
get $ubuntu/shaderc/shaderc_2026.1.orig.tar.gz bfa5551225f91e0f737011c9d03f1843a473a03d4b824263346b0c9faa76ec84 shaderc google-shaderc-75f8c09
[ -d "$T/shaderc/third_party/glslang" ] || {
  get https://archive.ubuntu.com/ubuntu/pool/universe/g/glslang/glslang_16.2.0.orig.tar.gz 01985335785c97906a91afe3cb5ee015997696181ec6c125bab5555602ba08e2 shaderc/third_party/glslang glslang-16.2.0
  get $ubuntu/spirv-tools/spirv-tools_2026.1.orig.tar.gz d40b13797f9a489377f7bf92c501509a5a92fd278c5d9e6505328a3b2daae998 shaderc/third_party/spirv-tools KhronosGroup-SPIRV-Tools-fbe4f3a
  get $ubuntu/spirv-headers/spirv-headers_1.6.1+1.4.341.0.orig.tar.gz a1dcbe4af25a33454cbee28448953fd961e2283e81d1e1cf752b1a22593599cd shaderc/third_party/spirv-headers spirv-headers-1.6.1+1.4.341.0
}
