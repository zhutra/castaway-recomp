#!/bin/bash
set -eu
ROOT=$(cd "$(dirname "$(readlink -f "$0")")/.." && pwd)
[ $# = 2 ] || { echo "usage: linux_appimage.sh <folder made by linux_package.sh> <new .AppImage>" >&2; exit 1; }
FROM=$(readlink -f "$1") OUT=$(readlink -m "$2") RUNTIME=$ROOT/third_party/appimage
[ ! -e "$OUT" ] || { echo "already there: $OUT" >&2; exit 1; }
. "$ROOT/scripts/fetch_lib.sh"
github=https://github.com/AppImage/type2-runtime/releases/download/20251108
raw=https://raw.githubusercontent.com/AppImage/type2-runtime/20251108
mkdir -p "$RUNTIME"
[ -f "$RUNTIME/runtime-x86_64" ] || fetch_download runtime-x86_64 "$RUNTIME" runtime-x86_64 "$github/runtime-x86_64" 2fca8b443c92510f1483a883f60061ad09b46b978b2631c807cd873a47ec260d
[ -f "$RUNTIME/LICENSE" ] || curl -sSfL "$raw/LICENSE" -o "$RUNTIME/LICENSE"
echo "2fca8b443c92510f1483a883f60061ad09b46b978b2631c807cd873a47ec260d  $RUNTIME/runtime-x86_64" | sha256sum -c --quiet
WORK=$(mktemp -d); trap 'rm -rf -- "$WORK"' EXIT
APP=$WORK/app NAME=ts2-castaway-recompiled
cp -r -- "$FROM" "$APP"
P=$APP/program
cat "$P"/tools/castaway/bin/{eerecomp,vurecomp} "$P"/tools/castaway/lib/*.a "$P"/tools/castaway/lib/host/* \
  "$P"/castaway/{castaway.pnach,entries.txt,vu1.txt,first_start.sh} "$P/scripts/pnach.py" | sha256sum | cut -d' ' -f1 > "$P/castaway/version"
cat > "$APP/AppRun" <<'START'
#!/bin/bash
HERE=$(dirname "$(readlink -f "$0")")
export CASTAWAY_DATA=${RECOMPLAUNCHER_DATA:-${XDG_DATA_HOME:-$HOME/.local/share}/ts2-castaway-recompiled}
export CASTAWAY_PLAY_DIR=$CASTAWAY_DATA/play CASTAWAY_HERE=1 \
  PS2_GS_CACHE=$CASTAWAY_DATA/cache/gs-cache PS2_VU_LIVE=$CASTAWAY_DATA/cache/vu1-live PS2_IOP_LIVE=$CASTAWAY_DATA/cache/iop-live
exec "$HERE/The Sims 2 Castaway.sh" "$@"
START
chmod +x "$APP/AppRun"
cat > "$APP/$NAME.desktop" <<'ENTRY'
[Desktop Entry]
Type=Application
Name=The Sims 2 Castaway
Exec=AppRun
Icon=ts2-castaway-recompiled
Categories=Game;
ENTRY
cp -- "$ROOT/castaway/icon.png" "$APP/$NAME.png"
cp -- "$ROOT/castaway/icon.png" "$APP/.DirIcon"
cp -- "$RUNTIME/LICENSE" "$APP/licenses/AppImage-runtime.txt"
cat >> "$APP/licenses/SOURCE-CODE.txt" <<'TEXT'

The start of the .AppImage file is the official AppImage runtime 20251108, unchanged. Its license is in
AppImage-runtime.txt. Its source code, with the scripts that fetch and build its libraries:
  https://github.com/AppImage/type2-runtime/tree/20251108
TEXT
mksquashfs "$APP" "$WORK/files" -root-owned -noappend -no-xattrs -all-time 1767225600 -mkfs-time 1767225600 \
  -processors "${JOBS:-$(nproc)}" -comp zstd -Xcompression-level 22 -b 1M -quiet -no-progress
cat "$RUNTIME/runtime-x86_64" "$WORK/files" > "$OUT.part"
chmod +x "$OUT.part"; mv -- "$OUT.part" "$OUT"
ls -l "$OUT"
