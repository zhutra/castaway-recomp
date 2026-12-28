#!/bin/bash
set -eu
cd "$1"
bad=0
found=$(find . \( -name '*.iso' -o -name '*.ps2' -o -name 'SLUS*' -o -name 'keys.ini' -o -name '*.log' -o -name '*.desktop' -o -name '__pycache__' -o -name '*.ppm' -o -name '*.wav' \
  -o -name play -o -name games -o -name generated -o -name build -o -name 'libps2game*' -o -name 'ps2run' -o -name 'ps2run.exe' -o -name '.git*' \) -print)
[ -z "$found" ] || { echo "must not be in a release:"; echo "$found"; bad=1; }
for word in "${HOME:-/home/none}" /home/ /var/home "$(id -un)" ${CHECK_WORDS:-}; do
  case $word in root|/root|ubuntu) continue ;; esac
  files=$(LC_ALL=C grep -rlaP -- "\\Q$word\\E(?!runner/work/llvm-mingw)" . | grep -vE '^\./licenses/|/python/|/compiler/|/ps2/hide_home\.hpp$' || true)
  [ -z "$files" ] || { echo "names of the computer it was made on (${#word} letters) in:"; echo "$files"; bad=1; }
done
[ $bad = 0 ] || exit 1
echo "$(find . -type f | wc -l) files, $(du -sh . | cut -f1)"
