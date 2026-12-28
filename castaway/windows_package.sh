#!/bin/bash
set -eu
ROOT=$(cd "$(dirname "$(readlink -f "$0")")/.." && pwd)
TOOLS=$(readlink -f "$1") OUT=$2
[ ! -e "$OUT" ] || { echo "already there: $OUT" >&2; exit 1; }
mkdir -p "$OUT"; OUT=$(cd "$OUT" && pwd)
P=$OUT/program
mkdir -p "$P"/{castaway/buttons,scripts,runtime,tools}
cd "$ROOT/castaway"
cp first_start_windows.py first_start.py buttons.py castaway.pnach entries.txt vu1.txt first_keys.ini "$P/castaway/"
cp buttons/{LB,RB,LT,RT}.png "$P/castaway/buttons/"
cp "$ROOT"/scripts/{disc.py,pnach.py,mcformat.py} "$P/scripts/"
cp -r "$ROOT/runtime/include" "$P/runtime/"
cp -r "$TOOLS" "$P/tools/castaway"
mv "$P/tools/castaway/The Sims 2 Castaway.exe" "$OUT/"
cat "$P"/tools/castaway/bin/*.exe "$P"/tools/castaway/lib/*.a "$P"/tools/castaway/lib/host/* "$P/tools/castaway/lib/link.txt" \
  "$P"/castaway/{castaway.pnach,entries.txt,vu1.txt,first_start_windows.py} "$P/scripts/pnach.py" | sha256sum | cut -d' ' -f1 > "$P/castaway/version"
"$ROOT/castaway/licenses.sh" windows "$P/tools/castaway" "$OUT/licenses"
"$ROOT/castaway/check_package.sh" "$OUT"
