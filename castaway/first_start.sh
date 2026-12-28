#!/bin/bash
set -u
unset LD_PRELOAD LD_LIBRARY_PATH
ROOT=$(cd "$(dirname "$(readlink -f "$0")")/.." && pwd)
DATA=${CASTAWAY_DATA:-$ROOT}
GAME=$DATA/games/castaway
RUN=$DATA/build/native-castaway/ps2run
WORK=$DATA/build/first-start
TOOLS=$ROOT/tools/castaway
CXX=$TOOLS/compiler/bin/clang++
PROGRAM=SLUS_216.64
PYTHON=$TOOLS/bin/python
[ -n "$ROOT" ] || exit 1

step() { echo "::step $1"; echo "::progress 0"; }
fail() { [ -z "${watch:-}" ] || kill "$watch" 2> /dev/null; [ -z "${meter:-}" ] || kill "$meter" 2> /dev/null; echo "::error $*"; exit 1; }

[ "${1:-}" != --is-copied ] || { [ -r "$GAME/disc.iso" ]; exit; }

if [ "${1:-}" = --compile ]; then
  name=$(basename "$2" .cpp)
  if [ ! -f "$name.o" ]; then
    "$CXX" $CFLAGS -c "code/$name.cpp" -o "$name.o.part" && mv -- "$name.o.part" "$name.o" || exit 255
  fi
  exit 0
fi
if [ "${1:-}" = --build ]; then
  threads=$(nproc) jobs=$(($(nproc) * 3 / 4)); [ "$jobs" -ge 1 ] || jobs=1
  memory=$(($(awk '/MemAvailable/{print int($2/1024)}' /proc/meminfo) / 1000)); [ "$memory" -ge 1 ] || memory=1
  [ "$jobs" -le "$memory" ] || jobs=$memory
  [ -z "${CASTAWAY_JOBS:-}" ] || jobs=$CASTAWAY_JOBS
  echo "$jobs jobs at a time, $threads threads, $memory GB of free memory"
  cd "$WORK/objects" || exit 1
  ln -sfn "$WORK/code" code; ln -sfn "$ROOT/runtime/include" include; ln -sfn "$TOOLS/lib" lib
  export CFLAGS="-DPS2_GPU -Icode -isystem include -mavx2 -ffp-contract=off -O3 -DNDEBUG -std=gnu++20 -Wno-unused-label -Wno-unused-variable"
  (cd code && ls -S -- *.cpp) | nice -n 10 xargs -P "$jobs" -I{} bash "$ROOT/castaway/first_start.sh" --compile {} || exit 1
  objects=(); for f in code/*.cpp; do objects+=("$(basename "$f" .cpp).o"); done
  nice -n 10 "$CXX" -O3 lib/host/*.o "${objects[@]}" -o ps2run lib/libps2runtime.a -Wl,--whole-archive lib/libps2pcsx2gs.a \
    -Wl,--no-whole-archive lib/libSDL2.a lib/libwgpu_native.a -static-libstdc++ -static-libgcc -Wl,--exclude-libs,ALL -ldl -lpthread -lrt -lm
  exit
fi

DISC=${1:-}
[ -n "$DISC" ] || [ -r "$GAME/disc.iso" ] || { echo "usage: first_start.sh <disc image>" >&2; exit 1; }

step 1
for f in "$CXX" "$PYTHON" "$TOOLS/bin/eerecomp" "$TOOLS/bin/vurecomp"; do [ -x "$f" ] || fail "A part of this program is missing: $f"; done
for f in "$TOOLS/lib/libps2runtime.a" "$ROOT/castaway/vu1.txt"; do [ -f "$f" ] || fail "A part of this program is missing: $f"; done
grep -qw avx2 /proc/cpuinfo || fail "This computer's processor is too old for the game: it has no AVX2."
if [ -n "$DISC" ]; then
  wrong=$("$PYTHON" "$ROOT/castaway/first_start.py" check "$DISC" 2>&1) || fail "$(basename "$DISC"): ${wrong##*$'\n'}"
fi
TOOL_PID=$WORK/tool.pid
tool() {
  setsid bash -c 'echo $$ > "$0"; exec "$@"' "$TOOL_PID" "$@" < /dev/null 9>&- &
  wait $!
}
stopped() {
  trap - TERM INT HUP
  [ -z "${watch:-}" ] || kill "$watch" 2> /dev/null
  [ -z "${meter:-}" ] || kill "$meter" 2> /dev/null
  if [ -s "$TOOL_PID" ]; then kill -- "-$(cat "$TOOL_PID")" 2> /dev/null; fi
  rm -f -- "${WORK:?}/tool.pid" "${GAME:?}/disc.iso.part"
  exit 130
}
trap stopped TERM INT HUP
mkdir -p "$WORK" "$GAME" "$(dirname "$RUN")" || fail "Can't write to this folder: $DATA"
exec 9> "$WORK/lock"
flock -w 6 9 || fail "The game is already being built in another window."
if [ -s "$TOOL_PID" ]; then
  old=$(cat "$TOOL_PID")
  if tr '\0' ' ' 2> /dev/null < "/proc/$old/cmdline" | grep -qF -e "$ROOT" -e "$DATA"; then
    kill -- "-$old"; for _ in $(seq 50); do kill -0 -- "-$old" 2> /dev/null || break; sleep .1; done
  fi
  rm -f -- "${WORK:?}/tool.pid"
fi
( while kill -0 $PPID 2> /dev/null; do sleep 2; done; kill -TERM $$ ) 9>&- > /dev/null 2>&1 & watch=$!

step 2
if [ ! -r "$GAME/disc.iso" ]; then
  free=$(df -Pk "$GAME" | awk 'NR==2{print int($4/1048576)}')
  [ "$free" -ge 2 ] || fail "Not enough free disk space: 2 GB are needed, $free GB are free."
  rm -f -- "${GAME:?}/disc.iso.part"
  tool "$PYTHON" "$ROOT/castaway/first_start.py" copy "$DISC" "$GAME/disc.iso.part"; rc=$?
  if [ $rc != 0 ]; then
    rm -f -- "${GAME:?}/disc.iso.part"
    fail "$(basename "$DISC"): This file is damaged or could not be read to the end. Copy it from your disc again."
  fi
  [ ! -L "$GAME/disc.iso" ] || rm -- "${GAME:?}/disc.iso"
  mv -- "$GAME/disc.iso.part" "$GAME/disc.iso" || fail "Can't write to $GAME"
fi

VERSION=
[ -z "${CASTAWAY_DATA:-}" ] || VERSION=$(cat "$ROOT/castaway/version" 2> /dev/null)
if [ ! -x "$RUN" ] || { [ -n "$VERSION" ] && [ "$(cat "$RUN.version" 2> /dev/null)" != "$VERSION" ]; }; then
  step 3
  made_by=$(cat "$TOOLS"/bin/{eerecomp,vurecomp} "$TOOLS"/lib/*.a "$ROOT"/castaway/{castaway.pnach,entries.txt,vu1.txt,first_start.sh} "$ROOT/scripts/pnach.py" | sha256sum | cut -d' ' -f1)
  if [ "$(cat "$WORK/code/finished" 2> /dev/null)" != "$made_by" ]; then
    rm -rf -- "${WORK:?}/code" "${WORK:?}/objects" "${GAME:?}/patched"
    rm -f -- "${GAME:?}/patches.txt" "${GAME:?}/toggles.txt" "${GAME:?}/wide.txt"
    mkdir -p "$WORK/code" "$WORK/vu0" "$GAME/disc" "$GAME/patched"
    log=$WORK/translate.log; : > "$log"
    run() { tool "$@" >> "$log" 2>&1 || { tail -5 "$log"; fail "Translating the game failed."; }; }
    run "$PYTHON" "$ROOT/scripts/disc.py" extract "$GAME/disc.iso" "$GAME/disc" SYSTEM.CNF $PROGRAM
    run "$PYTHON" "$ROOT/scripts/pnach.py" apply "$GAME/disc/$PROGRAM" "$GAME/patched/$PROGRAM" "$GAME/patches.txt" \
      --crc "$("$PYTHON" "$ROOT/scripts/pnach.py" crc "$GAME/disc/$PROGRAM")" --section 'Widescreen 16:9' --section '60 FPS' "$ROOT/castaway/castaway.pnach"
    toggles=(); [ ! -f "$GAME/toggles.txt" ] || toggles=(--toggles "$GAME/toggles.txt")
    cp -- "$ROOT/castaway/entries.txt" "$GAME/entries.txt" || fail "Can't write to $GAME"
    run "$TOOLS/bin/eerecomp" "$GAME/patched/$PROGRAM" --entries "$GAME/entries.txt" "${toggles[@]}" --out "$WORK/code"
    run "$PYTHON" "$ROOT/castaway/first_start.py" vu "$GAME/disc/$PROGRAM" "$WORK/vu1"
    run "$TOOLS/bin/vurecomp" "$WORK/vu1" "$WORK/code" --vu0-dir "$WORK/vu0" --elf "$GAME/patched/$PROGRAM"
    ls "$GAME"/buttons-ps-xbox-layout/*.png > /dev/null 2>&1 || run "$PYTHON" "$ROOT/castaway/buttons.py" "$GAME/disc.iso" "$GAME/buttons"
    [ -f "$WORK/code/table.cpp" ] || fail "Translating the game failed."
    echo "$made_by" > "$WORK/code/finished"
  fi

  step 4
  mkdir -p "$WORK/objects"
  while sleep 2; do
    all=0 done=0
    for f in "$WORK"/code/*.cpp; do
      n=$(stat -c %s "$f"); all=$((all + n)); [ ! -f "$WORK/objects/$(basename "$f" .cpp).o" ] || done=$((done + n))
    done
    echo "::progress $((done * 99 / all))"
  done 9>&- 2> /dev/null & meter=$!
  tool bash "$ROOT/castaway/first_start.sh" --build 2>&1; rc=$?
  kill "$meter" 2> /dev/null; meter=
  [ $rc = 0 ] && [ -x "$WORK/objects/ps2run" ] || fail "Building the game failed."
  [ -n "${CASTAWAY_DATA:-}" ] || [ -e "$(dirname "$RUN")/compiler" ] || ln -sfnr "$TOOLS/compiler" "$(dirname "$RUN")/compiler"
  cp -- "$WORK/objects/ps2run" "$RUN.part" && sync "$RUN.part" "$GAME/patched/$PROGRAM" && mv -- "$RUN.part" "$RUN" || fail "Can't write to $RUN"
  [ -z "$VERSION" ] || echo "$VERSION" > "$RUN.version"
  rm -rf -- "${WORK:?}/code" "${WORK:?}/objects" "${WORK:?}/vu1" "${WORK:?}/vu0"
fi
rm -f -- "${WORK:?}/tool.pid"
kill "$watch" 2> /dev/null
echo "::progress 100"
echo "::done"
