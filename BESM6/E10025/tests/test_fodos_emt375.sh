#!/usr/bin/env bash
# Regression test for the FODOS EMT375 w0=004000 directory-I/O error.
#
# Drives FODOS boot from an original scratch copy of DK0.DK with the
# permanent EMT375 FODOS service enabled (FODOS375=off is the baseline).
#
# Expected (measured) facts:
#   off    EMT375 at 134526 routes to TRAP; 134250 scan loop repeats;
#          ?MON-F-Dir io err is printed.
#   bpodr  EMT375 is serviced once; no 134250 scan loop; no Dir io err.
#   full   same as bpodr plus direct buffer answer.
#
# The test asserts the causal removal of the error, not full FODOS startup.
set -u

here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
srcdir=$(CDPATH= cd -- "$here/.." && pwd)
simrepo=$(CDPATH= cd -- "$srcdir/../.." && pwd)
root=$simrepo

work=${FODOS375_TEST_WORK:-/tmp/.private/azizz/opencode/e10025-fodos375-test}
disk_src=${FODOS375_DISK:-/home/azizz/Рабочий стол/AZBA/DK0.DK}
disk4_src=${FODOS375_DISK4:-/home/azizz/Рабочий стол/AZBA/exe/disks/DK4.DK}

failures=0
fail() { printf 'FAIL[%s]: %s\n' "$1" "$2" >&2; failures=$((failures + 1)); }
note() { printf 'LOG[%s]: %s\n' "$1" "$2"; }

bash -n "$0" || exit 1
echo 'PASS[syntax]: test script'

[ -f "$disk_src" ] || { echo 'FAIL[assets]: DK0.DK missing' >&2; exit 1; }

# Original disk must remain read-only.  Verify checksum before/after.
disk_hash_before=$(sha256sum "$disk_src" | awk '{print $1}')

mkdir -p "$work"
sim=${E10025:-"$srcdir/build/e10025"}
[ -x "$sim" ] || { echo 'FAIL[sim]: build the simulator first' >&2; exit 1; }
echo 'PASS[sim]: simulator ready'

mkdir -p "$work/run"
cp "$disk_src" "$work/run/dk0.dk"
[ -f "$disk4_src" ] && cp "$disk4_src" "$work/run/dk4.dk"
chmod u+w "$work/run/dk0.dk" "$work/run/dk4.dk" 2>/dev/null || true

run_mode() {
    mode=$1
    cd "$work/run" || exit 1
    cat > "t_${mode}.ini" <<EOF
set CPU BOOTEvents=on
set cpu debug=emt
set top debug=state
set sri debug=journal
debug $work/dbg_${mode}.txt
set rk enabled
attach RK0 dk0.dk
attach RK4 dk4.dk
set console log=$work/con_${mode}.log
boot RK0
EOF
    timeout -s KILL 25 env FODOS375="$mode" "$sim" "t_${mode}.ini" \
        </dev/null >"$work/t_${mode}.log" 2>&1 &
    pid=$!
    sleep 12
    kill -TERM "$pid" 2>/dev/null || true
    sleep 2
    kill -TERM "$pid" 2>/dev/null || true
    sleep 1
    kill -9 "$pid" 2>/dev/null || true
    cd - >/dev/null || true
    }

for mode in off bpodr full; do
    run_mode "$mode"
    dbg="$work/dbg_${mode}.txt"
    con="$work/con_${mode}.log"
    trap_n=$(grep -c 'EMT PC=134526.*route=TRAP' "$dbg" 2>/dev/null | tr -d '\n')
    scan_n=$(grep -c 'NXM R pa=171070 pc=134252' "$dbg" 2>/dev/null | tr -d '\n')
    err_n=$(grep -c 'Dir io err' "$con" 2>/dev/null | tr -d '\n')
    svc_n=$(grep -c 'TOP EMT375 FODOS' "$dbg" 2>/dev/null | tr -d '\n')
    note "$mode" "trap=$trap_n scan134250=$scan_n direrr=$err_n serviced=$svc_n"
    done

# Assertions
dbg_off="$work/dbg_off.txt"; dbg_bpodr="$work/dbg_bpodr.txt"
dbg_full="$work/dbg_full.txt"; con_bpodr="$work/con_bpodr.log"
con_full="$work/con_full.log"

off_trap=$(grep -c 'EMT PC=134526.*route=TRAP' "$dbg_off" 2>/dev/null | tr -d '\n')
off_scan=$(grep -c 'NXM R pa=171070 pc=134252' "$dbg_off" 2>/dev/null | tr -d '\n')
[ "$off_trap" -gt 0 ] || fail baseline "off mode should show EMT375 TRAP"
[ "$off_scan" -gt 0 ] || fail baseline "off mode should show 134250 NXM scan loop"
echo 'PASS[baseline]: off mode reproduces EMT375 TRAP and scan loop'

bp_trap=$(grep -c 'EMT PC=134526.*route=TRAP' "$dbg_bpodr" 2>/dev/null | tr -d '\n')
bp_scan=$(grep -c 'NXM R pa=171070 pc=134252' "$dbg_bpodr" 2>/dev/null | tr -d '\n')
bp_err=$(grep -c 'Dir io err' "$con_bpodr" 2>/dev/null | tr -d '\n')
bp_svc=$(grep -c 'TOP EMT375 FODOS' "$dbg_bpodr" 2>/dev/null | tr -d '\n')
[ "$bp_trap" -eq 0 ] || fail bpodr "EMT375 still routes to TRAP ($bp_trap)"
[ "$bp_scan" -eq 0 ] || fail bpodr "134250 scan loop still present ($bp_scan)"
[ "$bp_err" -eq 0 ] || fail bpodr "?MON-F-Dir io err still printed ($bp_err)"
[ "$bp_svc" -gt 0 ] || fail bpodr "EMT375 service was not invoked"
echo 'PASS[bpodr]: EMT375 serviced, no TRAP, no scan loop, no Dir io err'

fu_trap=$(grep -c 'EMT PC=134526.*route=TRAP' "$dbg_full" 2>/dev/null | tr -d '\n')
fu_scan=$(grep -c 'NXM R pa=171070 pc=134252' "$dbg_full" 2>/dev/null | tr -d '\n')
fu_err=$(grep -c 'Dir io err' "$con_full" 2>/dev/null | tr -d '\n')
[ "$fu_trap" -eq 0 ] || fail full "EMT375 still routes to TRAP"
[ "$fu_scan" -eq 0 ] || fail full "134250 scan loop still present"
[ "$fu_err" -eq 0 ] || fail full "?MON-F-Dir io err still printed"
echo 'PASS[full]: full path removes the error'

# P2 regression guard: no simulator halt/crash during boot modes.
for mode in bpodr full; do
    con="$work/con_${mode}.log"
    halt_n=$(grep -c 'Simulation stopped' "$con" 2>/dev/null | tr -d '\n')
    pc44132_n=$(grep -c 'PC: 44132' "$con" 2>/dev/null | tr -d '\n')
    [ "$halt_n" -eq 0 ] || fail nohalt "$mode: unexpected Simulation stopped ($halt_n)"
    [ "$pc44132_n" -eq 0 ] || fail nohalt "$mode: overlay/0126144 crash signature PC 44132 ($pc44132_n)"
done
echo 'PASS[nohalt]: no Simulation stopped / PC 44132 crash signature'

disk_hash_after=$(sha256sum "$disk_src" | awk '{print $1}')
[ "$disk_hash_before" = "$disk_hash_after" ] || fail disk 'original DK0.DK changed'
echo 'PASS[disk]: original DK0.DK checksum unchanged'

if [ "$failures" -ne 0 ]; then
    printf 'FAIL: %d check(s) failed\n' "$failures" >&2
    exit 1
fi
echo 'PASS: FODOS EMT375 directory-I/O error removed by permanent service'
exit 0
