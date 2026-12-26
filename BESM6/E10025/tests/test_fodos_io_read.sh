#!/usr/bin/env bash
# Causal unmapped-IO model: guest reads in 16-bit IO page (0160000-0177777)
# with no registered device must raise TRAP_NXM (bus error, vector 000004).
# This replaces the old FODOS STARTF RAM-fallback compatibility hack.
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
if ! grep -q 'TRAP vec=000004' "$tmp/fodos.dbg"; then
  echo 'FAIL[F2]: 0170310 unmapped IO read did not raise TRAP_NXM' >&2
  exit 1
  fi

out=$(run_read 0160000 bootprobe)
if ! grep -q 'TRAP vec=000004' "$tmp/bootprobe.dbg"; then
  echo 'FAIL[F3]: boot probe 0160000 lost its TRAP_NXM' >&2
  exit 1
  fi

echo 'PASS: unmapped IO reads (0170310,0160000) raise TRAP_NXM'
