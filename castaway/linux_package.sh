#!/bin/bash
set -eu
ROOT=$(cd "$(dirname "$(readlink -f "$0")")/.." && pwd)
TOOLS=$(readlink -f "$1") OUT=$2
[ ! -e "$OUT" ] || { echo "already there: $OUT" >&2; exit 1; }
mkdir -p "$OUT"; OUT=$(cd "$OUT" && pwd)
P=$OUT/program
mkdir -p "$P"/{castaway/buttons,scripts,runtime,tools}
cat > "$OUT/The Sims 2 Castaway.sh" <<'START'
#!/bin/bash
set -u
TOP=$(cd "$(dirname "$(readlink -f "$0")")" && pwd)
ROOT=$TOP; [ ! -d "$TOP/program/castaway" ] || ROOT=$TOP/program
NAME=castaway
if [ -n "${RECOMPLAUNCHER_DATA:-}" ]; then CASTAWAY_DATA=$RECOMPLAUNCHER_DATA
elif [ "${RECOMPLAUNCHER:-}" = 1 ]; then CASTAWAY_DATA=$TOP/recompdata
fi
if [ -n "${CASTAWAY_DATA:-}" ]; then
  mkdir -p "$CASTAWAY_DATA" && CASTAWAY_DATA=$(cd "$CASTAWAY_DATA" && pwd) || exit 1
  export CASTAWAY_DATA PS2_GS_CACHE=$CASTAWAY_DATA/cache/gs-cache PS2_VU_LIVE=$CASTAWAY_DATA/cache/vu1-live PS2_IOP_LIVE=$CASTAWAY_DATA/cache/iop-live
  CASTAWAY_PLAY_DIR=$CASTAWAY_DATA/play
fi
DATA=${CASTAWAY_DATA:-$ROOT}
GAME=$DATA/games/$NAME
RUN=$DATA/build/native-$NAME/ps2run
PLAY=${CASTAWAY_PLAY_DIR:-$TOP/play}
TITLE="The Sims 2: Castaway"

if [ -e /run/.containerenv ] && [ -z "${CASTAWAY_HERE:-}" ] && command -v distrobox-host-exec > /dev/null; then
  exec distrobox-host-exec "$TOP/The Sims 2 Castaway.sh" "$@"
fi
cd "$ROOT" || exit 1

say() {
  echo "$1"
  if command -v zenity > /dev/null; then zenity --info --title="$TITLE" --width=420 --text="$1" 2> /dev/null
  elif command -v kdialog > /dev/null; then kdialog --title "$TITLE" --msgbox "$1" 2> /dev/null; fi
}

VERSION=
[ -z "${CASTAWAY_DATA:-}" ] || VERSION=$(cat castaway/version 2> /dev/null)
if [ ! -x "$RUN" ] || [ ! -r "$GAME/disc.iso" ] || { [ -n "$VERSION" ] && [ "$(cat "$RUN.version" 2> /dev/null)" != "$VERSION" ]; }; then
  mkdir -p "$PLAY"
  setup=$ROOT/tools/castaway/bin/ps2firststart
  [ -x "$setup" ] || { say "A part of this program is missing: $setup"; exit 1; }
  "$setup" "$ROOT/castaway/first_start.sh" "$PLAY/setup.log"
  case $? in 0) ;; 2) exit 0 ;; *) say "The window for the first start could not be opened."; exit 1 ;; esac
fi

PYTHON=$ROOT/tools/castaway/bin/python
[ -x "$PYTHON" ] || PYTHON=python3
[ -e "$PLAY/input-trace" ] && export PS2_INPUT_TRACE=1
mkdir -p "$PLAY"
[ -e "$PLAY/castaway.ps2" ] || "$PYTHON" scripts/mcformat.py "$PLAY/castaway.ps2" || exit 1
ls "$GAME"/buttons-ps-xbox-layout/*.png > /dev/null 2>&1 || "$PYTHON" castaway/buttons.py "$GAME/disc.iso" "$GAME/buttons"

shaderc=$ROOT/tools/castaway/lib/libshaderc_shared.so.1
[ ! -e "$shaderc" ] || export PS2_SHADERC=$shaderc
export PS2_WINDOW_TITLE=$TITLE PS2_KEYS=$PLAY/keys.ini PS2_FIRST_KEYS=$ROOT/castaway/first_keys.ini PS2_TEX_PACK=$GAME/buttons
[ -z "${CASTAWAY_DATA:-}" ] || export PS2_VU_CXX=$ROOT/tools/castaway/compiler/bin/clang++
screen=(--window --fullscreen)
for option in "$@"; do [ "$option" != --window ] || screen=(); done
exec "$RUN" "$GAME/patched/SLUS_216.64" --disc "$GAME/disc.iso" "${screen[@]}" --game-dir "$GAME" --memcard "$PLAY/castaway.ps2" \
  --widescreen --patches "$GAME/patches.txt" --widescreen-patches "$GAME/wide.txt" "$@"
START
chmod +x "$OUT/The Sims 2 Castaway.sh"
cd "$ROOT/castaway"
cp first_start.sh first_start.py buttons.py castaway.pnach entries.txt vu1.txt first_keys.ini "$P/castaway/"
cp buttons/{LB,RB,LT,RT}.png "$P/castaway/buttons/"
cp "$ROOT"/scripts/{disc.py,pnach.py,mcformat.py} "$P/scripts/"
cp -r "$ROOT/runtime/include" "$P/runtime/"
cp -r "$TOOLS" "$P/tools/castaway"
cat "$P"/tools/castaway/bin/{eerecomp,vurecomp} "$P"/tools/castaway/lib/*.a "$P"/tools/castaway/lib/host/* \
  "$P"/castaway/{castaway.pnach,entries.txt,vu1.txt,first_start.sh} "$P/scripts/pnach.py" | sha256sum | cut -d' ' -f1 > "$P/castaway/version"
"$ROOT/castaway/licenses.sh" linux "$P/tools/castaway" "$OUT/licenses"
"$ROOT/castaway/check_package.sh" "$OUT"
