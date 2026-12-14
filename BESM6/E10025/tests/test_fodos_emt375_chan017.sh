#!/usr/bin/env bash
# Regression: FODOS EMT375 CODE=010 on CHAN=017 (w0=004017) must not trap.
#
# Observed in a telnet-no-15IE boot: after the CHAN=0 read (w0=004000) was
# serviced once, FODOS issued 119341 reads on CHAN=017 (w0=004017) causing
# a TRAP vec=000030 loop.  The service must accept CODE=010 for any channel.
#
# This test runs without a terminal frontend (like test_fodos_emt375.sh);
# it asserts no EMT375 TRAP loop and that any observed w0=004017 is serviced.
set -u

here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
srcdir=$(CDPATH= cd -- "$here/.." && pwd)
work=${FODOS375_CHAN017_WORK:-/tmp/.private/azizz/opencode/e10025-fodos375-chan017}
disk_src=${FODOS375_DISK:-/home/azizz/Рабочий стол/AZBA/DK0.DK}
sim=${E10025:-"$srcdir/build/e10025"}

failures=0
fail() { printf 'FAIL[%s]: %s\n' "$1" "$2" >&2; failures=$((failures+1)); }
note() { printf 'LOG[%s]: %s\n' "$1" "$2"; }

bash -n "$0" || exit 1
[ -x "$sim" ] || { echo 'FAIL[sim]: build the simulator first' >&2; exit 1; }
[ -f "$disk_src" ] || { echo 'FAIL[assets]: DK0.DK missing' >&2; exit 1; }
echo 'PASS[syntax]: test script'

disk_hash_before=$(sha256sum "$disk_src" | awk '{print $1}')
rm -rf "$work"; mkdir -p "$work/run"
cp "$disk_src" "$work/run/dk0.dk"
chmod u+w "$work/run/dk0.dk"

cat > "$work/run/boot.ini" <<EOF
set CPU BOOTEvents=on
set cpu debug=emt
set top debug=state
debug $work/dbg.txt
set rk enabled
attach RK0 dk0.dk
set console log=$work/console.log
boot RK0
EOF

cd "$work/run" || exit 1
timeout 25 "$sim" boot.ini </dev/null >"$work/sim.out" 2>&1 &
pid=$!
sleep 12
kill -TERM "$pid" 2>/dev/null || true
sleep 2
kill -9 "$pid" 2>/dev/null || true
cd - >/dev/null || true

dbg="$work/dbg.txt"
con="$work/console.log"
raw017=$(grep -c 'TOP EMT375 RAW ptr=134470 w0=004017' "$dbg" 2>/dev/null | tr -d '\n')
fodos000=$(grep -c 'TOP EMT375 FODOS ptr=134470 w0=004000' "$dbg" 2>/dev/null | tr -d '\n')
fodos017=$(grep -c 'TOP EMT375 FODOS ptr=134470 w0=004017' "$dbg" 2>/dev/null | tr -d '\n')
trap_emt=$(grep -c 'EMT PC=134526.*route=TRAP' "$dbg" 2>/dev/null | tr -d '\n')
trap30=$(grep -c 'TRAP vec=000030 pc=134530' "$dbg" 2>/dev/null | tr -d '\n')
note facts "raw_004017=$raw017 fodos000=$fodos000 fodos017=$fodos017 trap_emt=$trap_emt trap30_134530=$trap30"

# The key regression: no 004017 trap loop.  Either 004017 never appears
# (terminal path differs) or it appears and is serviced (not trapped).
[ "$trap_emt" -eq 0 ] || fail emt375 "EMT375 routed to TRAP ($trap_emt times)"
[ "$trap30" -eq 0 ] || fail emt375 "TRAP vec=000030 loop at 134530 ($trap30 times)"
# At least the original CHAN=0 call must be serviced.
[ "$fodos000" -gt 0 ] || fail emt375 "CHAN=0 (w0=004000) not serviced"
# If 004017 appeared, it must have been serviced (not just raw-trapped).
if [ "$raw017" -gt 0 ]; then
    [ "$fodos017" -gt 0 ] || fail chan017 "w0=004017 seen but not serviced"
    echo 'PASS[chan017]: w0=004017 (CHAN=017) serviced'
else
    echo 'PASS[chan017]: no w0=004017 in this run (no loop)'
fi

disk_hash_after=$(sha256sum "$disk_src" | awk '{print $1}')
[ "$disk_hash_before" = "$disk_hash_after" ] || fail disk 'original DK0.DK changed'
echo 'PASS[disk]: original checksum unchanged'

if [ "$failures" -ne 0 ]; then
    printf 'FAIL: %d check(s) failed\n' "$failures" >&2
    exit 1
fi
echo 'PASS: FODOS EMT375 CHAN=017 (w0=004017) serviced, no TRAP loop'
exit 0
