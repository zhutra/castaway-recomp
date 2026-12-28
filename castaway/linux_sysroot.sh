#!/bin/bash
set -eu
S=$1/third_party/linux-sysroot A=x86_64-linux-gnu
[ ! -e "$S" ] || { echo "already there: $S" >&2; exit 1; }
mkdir -p "$S"
tar -C / -cf - --exclude='libLLVM*' --exclude='libclang*' usr/include usr/lib/gcc/$A/13 usr/lib/$A lib lib64 usr/share/doc usr/share/common-licenses usr/share/pkgconfig \
  usr/lib/python3.10 usr/bin/python3.10 var/lib/dpkg/status var/lib/dpkg/info/libc6-dev:amd64.list | tar -C "$S" -xf -
mkdir -p "$S/usr/lib64"; ln -sf ../lib/$A/ld-linux-x86-64.so.2 "$S/usr/lib64/"
