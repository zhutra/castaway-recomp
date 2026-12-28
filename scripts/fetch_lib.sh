
fetch_sha256() {
  fs_dir=$(dirname "$1"); fs_name=$(basename "$1")
  if command -v sha256sum > /dev/null; then (cd "$fs_dir" && sha256sum "$fs_name") | cut -d' ' -f1
  elif command -v shasum > /dev/null; then (cd "$fs_dir" && shasum -a 256 "$fs_name") | cut -d' ' -f1
  else (cd "$fs_dir" && python -I -c "import hashlib,sys;print(hashlib.sha256(open(sys.argv[1],'rb').read()).hexdigest())" "$fs_name"); fi
}

fetch_download() {
  fd_label=$1; fd_dir=$2; fd_out=$3; fd_url=$4; fd_sha=$5
  fd_name=${fd_url##*/}
  fd_hand="$here/downloads/$fd_name"
  if [ -f "$fd_hand" ]; then
    if [ "$(fetch_sha256 "$fd_hand")" = "$fd_sha" ] && cp "$fd_hand" "$fd_dir/$fd_out"; then
      echo "$fd_label: using the file you saved by hand: $fd_hand"
      return 0
    fi
    echo "$fd_label: ignoring $fd_hand (it is not the expected file); downloading instead" >&2
  fi
  fd_flags="--retry 5 --retry-delay 5 --connect-timeout 30 --speed-limit 1000 --speed-time 60"
  if { curl --help all 2> /dev/null || curl --help 2> /dev/null; } | grep -q -e '--retry-all-errors'; then
    fd_flags="$fd_flags --retry-all-errors"
  fi
  if (cd "$fd_dir" && curl -fL $fd_flags -o "$fd_out" "$fd_url"); then return 0; fi
  rm -f "$fd_dir/$fd_out"
  fd_show="$here/downloads"
  if command -v cygpath > /dev/null; then fd_show=$(cygpath -w "$fd_show"); fi
  echo "$fd_label: download failed: $fd_url" >&2
  echo "  To get it by hand: open that link in a browser, save the file as $fd_name, put it into $fd_show, then run this again (in the app: press Try again)." >&2
  return 1
}
