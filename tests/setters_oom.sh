#!/bin/sh
# Allocation fault-injection sweep for the public core string APIs (#81):
# fail exactly ONE allocation per process round (tests/alloc_fail.c) and
# prove that constructor, string setters, diagnostics and provider copies
# keep their transactional contract at every allocation point: no crash,
# previous configuration retained, no double free at Agent free time.
#
# Runs the full-assertion pass first, then one round per allocation index.
set -e

DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
cd "$DIR/.."
unset MOTIRIS_MODEL MOTIRIS_BASE_URL MOTIRIS_API_KEY

UNIT=./build/core-api-unit
SHIM=$PWD/build/alloc_fail.so
LOG=$PWD/build/oom-sweep.log

if [ ! -x "$UNIT" ] || [ ! -e "$SHIM" ]; then
  echo "setters_oom: missing $UNIT or $SHIM" >&2
  exit 127
fi

"$UNIT"

fail=0
round=0
while [ "$round" -lt 400 ]; do
  round=$((round + 1))
  if ! MOTIRIS_OOM_SWEEP="$round" LD_PRELOAD="$SHIM" "$UNIT" >"$LOG" 2>&1; then
    echo "setters_oom: allocation failure #$round broke the contract" >&2
    sed -n '1,10p' "$LOG" >&2
    fail=1
    break
  fi
done
rm -f "$LOG"
if [ "$fail" -eq 0 ]; then
  echo "oom sweep: $round/400 allocation failure rounds held the contract"
fi
exit "$fail"
