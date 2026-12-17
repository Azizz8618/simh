#!/usr/bin/env bash
# FODOS EMT375 regression with the documented 15IE-00-013 terminal frontend,
# driven through tmux (two panes: simulator and ie15emu).
#
# The tmux session keeps the simulator's stdin open and lets the terminal
# attach to the SIMH CON-TELNET line without FIFO deadlocks.
set -u

here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
srcdir=$(CDPATH= cd -- "$here/.." && pwd)
simrepo=$(CDPATH= cd -- "$srcdir/../.." && pwd)
work=${FODOS375_IE15_WORK:-/tmp/.private/azizz/opencode/e10025-fodos375-ie15}
ie15_dir=${IE15_DIR:-/home/azizz/Yandex.Disk/ie15}
disk_src=${FODOS375_DISK:-/home/azizz/Рабочий стол/AZBA/DK0.DK}
session="fodos375_$$"

failures=0
fail() { printf 'FAIL[%s]: %s\n' "$1" "$2" >&2; failures=$((failures + 1)); }
note() { printf 'LOG[%s]: %s\n' "$1" "$2"; }

cleanup() {
    tmux kill-session -t "$session" 2>/dev/null || true
    pkill -x e10025 2>/dev/null || true
    pkill -f 'python3 -m ie15emu' 2>/dev/null || true
    }
trap cleanup EXIT

bash -n "$0" || exit 1
command -v tmux >/dev/null || { echo 'FAIL[tmux]: tmux unavailable' >&2; exit 1; }
[ -d "$ie15_dir" ] || { echo 'FAIL[assets]: ie15 dir missing' >&2; exit 1; }
[ -f "$disk_src" ] || { echo 'FAIL[assets]: DK0.DK missing' >&2; exit 1; }
python3 -c "import sys; sys.path.insert(0,'$ie15_dir'); from ie15emu.agent import Terminal" \
    || { echo 'FAIL[ie15]: ie15emu.agent.Terminal unavailable' >&2; exit 1; }
echo 'PASS[syntax]: test, tmux and ie15emu import'

disk_hash_before=$(sha256sum "$disk_src" | awk '{print $1}')

rm -rf "$work"; mkdir -p "$work/run"
cp "$disk_src" "$work/run/dk0.dk"
chmod u+w "$work/run/dk0.dk"

port=$(python3 - <<'PY'
import socket
for p in range(43100, 43400):
    s = socket.socket()
    try:
        s.bind(("127.0.0.1", p))
    except OSError:
        continue
    finally:
        s.close()
    print(p)
    break
else:
    raise SystemExit(1)
PY
) || { echo 'FAIL[port]: no free port' >&2; exit 1; }
echo "PASS[port]: $port"

cat > "$work/run/boot.ini" <<EOF
set CPU BOOTEvents=on
set cpu debug=emt
set top debug=state
set sri debug=journal
debug $work/dbg.txt
set rk enabled
attach RK0 dk0.dk
set console telnet=$port
set console log=$work/console.log
boot RK0
EOF

sim=${E10025:-"$srcdir/build/e10025"}
[ -x "$sim" ] || { echo 'FAIL[sim]: build the simulator first (make -C BESM6/E10025)' >&2; exit 1; }
echo 'PASS[sim]: simulator ready'

# Pane 0: simulator.  tmux keeps stdin open so the guest can run.
tmux new-session -d -s "$session" -x 200 -y 50 \
    "cd $work/run && exec $sim boot.ini"
sleep 1

# Wait for the CON-TELNET listener.
for _ in $(seq 1 60); do
    pane=$(tmux capture-pane -p -t "$session":0.0 2>/dev/null || true)
    printf '%s\n' "$pane" | grep -Fq "Listening on port $port" && break
    sleep 0.25
done
printf '%s\n' "$pane" | grep -Fq "Listening on port $port" || \
    fail telnet "SIMH did not listen on port $port"

# Pane 1: 15IE-00-013 terminal frontend on the same telnet line.
tmux new-window -t "$session" -n ie15 \
    "cd $ie15_dir && exec python3 -m ie15emu --line tcp://127.0.0.1:$port --dump -"
sleep 2

# Let FODOS boot and the terminal frontend interact.  Press CR periodically
# so the monitor prompt does not wait forever on type-ahead.
for _ in $(seq 1 20); do
    tmux send-keys -t "$session":0.0 Enter 2>/dev/null || true
    sleep 2
    done

# Capture both panes.
tmux capture-pane -p -S -200 -t "$session":0.0 > "$work/sim.pane" 2>/dev/null || true
tmux capture-pane -p -S -200 -t "$session":ie15 > "$work/ie15.pane" 2>/dev/null || true

echo '=== console.log markers ==='
grep -v 'Logging to' "$work/console.log" 2>/dev/null | grep -iE 'FSU|MON-F|Dir io err|^\.' | head -15 || true
echo '=== ie15 pane (tail) ==='
tail -20 "$work/ie15.pane" 2>/dev/null || true

con="$work/console.log"; dbg="$work/dbg.txt"
err_n=$(grep -c 'Dir io err' "$con" 2>/dev/null | tr -d '\n')
trap_n=$(grep -c 'EMT PC=134526.*route=TRAP' "$dbg" 2>/dev/null | tr -d '\n')
scan_n=$(grep -c 'NXM R pa=171070 pc=134252' "$dbg" 2>/dev/null | tr -d '\n')
svc_n=$(grep -c 'TOP EMT375 FODOS' "$dbg" 2>/dev/null | tr -d '\n')
prompt_n=$(python3 - "$con" <<'PY2'
import sys
lines=open(sys.argv[1], encoding='utf-8', errors='replace').read().splitlines()
print(sum(1 for l in lines if l.strip().strip('\r')=='.'))
PY2
)
note facts "trap=$trap_n scan=$scan_n direrr=$err_n serviced=$svc_n prompt=$prompt_n"

[ "$trap_n" -eq 0 ] || fail emt375 "EMT375 still routes to TRAP"
[ "$scan_n" -eq 0 ] || fail emt375 "134250 scan loop still present"
[ "$err_n" -eq 0 ] || fail emt375 "?MON-F-Dir io err still printed"
[ "$svc_n" -gt 0 ] || fail emt375 "EMT375 service not invoked"
echo 'PASS[emt375]: error removed with 15IE terminal attached'

[ "$prompt_n" -gt 0 ] || fail prompt "FODOS monitor prompt '.' not reached"
echo 'PASS[prompt]: FODOS reached monitor prompt with 15IE terminal'

# P2 regression guard: emulator/overlay crash must not appear during boot.
halt_n=$(grep -c 'Simulation stopped' "$con" 2>/dev/null | tr -d '\n')
pc44132_n=$(grep -c 'PC: 44132' "$con" 2>/dev/null | tr -d '\n')
[ "$halt_n" -eq 0 ] || fail halt "unexpected Simulation stopped in console ($halt_n)"
[ "$pc44132_n" -eq 0 ] || fail halt "overlay/0126144 crash signature PC 44132 present ($pc44132_n)"
echo 'PASS[nohalt]: no Simulation stopped / PC 44132 crash signature'

disk_hash_after=$(sha256sum "$disk_src" | awk '{print $1}')
[ "$disk_hash_before" = "$disk_hash_after" ] || fail disk 'original DK0.DK changed'
echo 'PASS[disk]: original checksum unchanged'

if [ "$failures" -ne 0 ]; then
    printf 'FAIL: %d check(s) failed\n' "$failures" >&2
    exit 1
fi
echo 'PASS: FODOS EMT375 regression with 15IE tmux terminal frontend'
exit 0
