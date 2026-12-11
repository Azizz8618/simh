#!/usr/bin/env bash
# FODOS STARTF compatibility: an unanswered guest read at 0170310 must return
# the RAM word instead of raising TRAP_NXM, while the boot memory-size probe at
# 0160000 must still raise TRAP_NXM through vector 000004.
set -u
here=$(cd "$(dirname "$0")/.." && pwd)
sim=${E10025:-"$here/build/e10025"}
if [ ! -x "$sim" ]; then
  echo "simulator not built: $sim" >&2
  exit 1
  fi
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

# MOV #addr,R0; MOV (R0),R1; HALT
run_read () {
  local addr=$1 tag=$2
  (cd "$tmp" && printf '%s\n' \
    'set cpu debug=emt' \
    "debug $tag.dbg" \
    'deposit 0 012700' "deposit 2 $addr" \
    'deposit 4 011001' 'deposit 6 000000' \
    'go' 'examine R1' 'exit' | "$sim" 2>&1)
  }

out=$(run_read 0170310 fodos)
printf '%s\n' "$out" | grep -E 'R1:|Simulation stopped'
if ! printf '%s\n' "$out" | grep -Eq 'R1:.*0+$'; then
  echo 'FAIL[F1]: 0170310 read did not return the RAM word' >&2
  exit 1
  fi
if grep -q 'TRAP vec=000004' "$tmp/fodos.dbg"; then
  echo 'FAIL[F2]: 0170310 read raised TRAP_NXM' >&2
  exit 1
  fi

out=$(run_read 0160000 bootprobe)
if ! grep -q 'TRAP vec=000004' "$tmp/bootprobe.dbg"; then
  echo 'FAIL[F3]: boot probe 0160000 lost its TRAP_NXM' >&2
  exit 1
  fi

echo 'PASS: FODOS 0170310 RAM read, boot 0160000 NXM preserved'
