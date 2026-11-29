#!/usr/bin/env bash
# Makes the validation sets listed in sets.txt and checks each against
# sets.sha256 (one hash per set: sha256 of the sorted per-file sha256 list).
#
# Usage: tools/validation/make_sets.sh <build dir> <output dir> [set ...]
#   Build the generators first:
#     cmake --build <build dir> --target js8core-real-gen js8core-synth-gen
#   JOBS=<n> makes n sets at a time (default 1). Without set names, all sets.
# Prints one line per set: <set> <hash> same|DIFFERENT|no reference.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
[ $# -ge 2 ] || { echo "usage: $0 <build dir> <output dir> [set ...]" >&2; exit 2; }
build=$(cd "$1" && pwd)
mkdir -p "$2"
out=$(cd "$2" && pwd)
shift 2
wanted=" $* "

one() {
  local name=$1 gen=$2 seed=$3; shift 3
  mkdir -p "$out/$name"
  "$build/js8core-$gen-gen" "$out/$name" "$seed" "$@" >/dev/null
  local sum expected result
  sum=$(cd "$out/$name" && LC_ALL=C ls | LC_ALL=C sort | xargs sha256sum | sha256sum | cut -d' ' -f1)
  expected=$(awk -v n="$name" '$2 == n { print $1 }' "$here/sets.sha256" 2>/dev/null || true)
  if [ -z "$expected" ]; then result="no reference"
  elif [ "$sum" = "$expected" ]; then result=same
  else result=DIFFERENT; fi
  echo "$name $sum $result"
}
export -f one
export build out here

sed 's/\r$//' "$here/sets.txt" | grep -v '^#' | grep -v '^$' |
  while read -r name gen seed args; do
    if [ "$wanted" != "  " ] && [[ "$wanted" != *" $name "* ]]; then continue; fi
    echo "$name $gen $seed $args"
  done | xargs -P "${JOBS:-1}" -L 1 bash -c 'one "$@"' _
