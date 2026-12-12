#!/usr/bin/env bash
# Integration tests for the FIFO client-server project.
# Starts a real server on a private FIFO path and drives it with real clients.
# Usage: make test   (or: bash tests/run_tests.sh after `make`)

set -u
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BIN="$ROOT/build"
FIFO="/tmp/os_test_$$_srv"
WORK="$(mktemp -d /tmp/os_test_work.XXXXXX)"
LOG="$WORK/server.log"
SERVER_PID=""
PASS=0
FAIL=0

cleanup() {
    exec 9>&- 2>/dev/null
    if [ -n "$SERVER_PID" ] && kill -0 "$SERVER_PID" 2>/dev/null; then
        kill -TERM "$SERVER_PID" 2>/dev/null
        wait "$SERVER_PID" 2>/dev/null
    fi
    rm -rf "$WORK" "$FIFO" "$FIFO.lock" /tmp/os_evil$$_*_fifo /tmp/os_link$$_*_fifo
}
trap cleanup EXIT

for tool in server client; do
    [ -x "$BIN/$tool" ] || { echo "build/$tool is missing - run 'make' first." >&2; exit 2; }
done
if [ ! -x "$BIN/send_raw" ]; then      # test helper; build it on demand
    ${CC:-cc} -std=c11 -I"$ROOT/include" -o "$BIN/send_raw" "$ROOT/tests/send_raw.c" || exit 2
fi

pass() { PASS=$((PASS + 1)); printf '  PASS  %s\n' "$1"; }
fail() { FAIL=$((FAIL + 1)); printf '  FAIL  %s\n        %s\n' "$1" "${2:-}"; }

expect_eq() {        # description expected actual
    if [ "$2" = "$3" ]; then pass "$1"; else fail "$1" "expected '$2' got '$3'"; fi
}
expect_match() {     # description regex actual
    if [[ "$3" =~ $2 ]]; then pass "$1"; else fail "$1" "'$3' !~ /$2/"; fi
}
expect_true() {      # description command...
    local desc="$1"; shift
    if "$@" >/dev/null 2>&1; then pass "$desc"; else fail "$desc" "command failed: $*"; fi
}

client() { timeout 15 "$BIN/client" -f "$FIFO" -t 5 -c "$1" "${2:-T}"; }

start_server() {
    "$BIN/server" -f "$FIFO" -l "$WORK/activity.log" >"$LOG" 2>&1 &
    SERVER_PID=$!
    for _ in $(seq 1 50); do [ -p "$FIFO" ] && return 0; sleep 0.1; done
    return 1
}

echo "== Server lifecycle =="
start_server
expect_true "server starts and creates the well-known FIFO" test -p "$FIFO"
expect_true "server is running" kill -0 "$SERVER_PID"

second_out="$("$BIN/server" -f "$FIFO" 2>&1)"; second_rc=$?
expect_true "second server on the same FIFO is refused" test "$second_rc" -ne 0
expect_match "refusal message explains why" "Another server" "$second_out"
expect_true "first server survives the second start attempt" kill -0 "$SERVER_PID"

echo "== Basic commands =="
expect_eq   "ADD 10 20 returns 30"               "30"    "$(client 'ADD 10 20')"
expect_eq   "ADD handles negatives"              "-5"    "$(client 'ADD 10 -15')"
expect_eq   "ECHO Hello returns Hello"           "Hello" "$(client 'ECHO Hello')"
expect_eq   "ECHO keeps inner spaces"            "a  b c" "$(client 'ECHO a  b c')"
expect_match "TIME returns a timestamp"          '^Server time: [0-9]{4}-[0-9]{2}-[0-9]{2} [0-9:]{8}$' "$(client 'TIME')"
expect_match "HELP lists the commands"           'TIME.*ECHO.*ADD.*CALC.*HELP' "$(client 'HELP')"
expect_eq   "commands are case-insensitive"      "5"     "$(client 'add 2 3')"

echo "== CALC =="
expect_eq "precedence: 2+3*4"          "14"   "$(client 'CALC 2+3*4')"
expect_eq "parentheses and power"      "27"   "$(client 'CALC (1+2)^3')"
expect_eq "unary minus vs power"       "-4"   "$(client 'CALC -2^2')"
expect_eq "division"                   "2.5"  "$(client 'CALC 10/4')"
expect_eq "modulo"                     "3"    "$(client 'CALC 7 % 4')"
expect_match "division by zero rejected" 'division by zero'   "$(client 'CALC 1/0')"
expect_match "dangling operator rejected" 'Error'             "$(client 'CALC 2 +')"
expect_match "deep nesting rejected"      'nested too deeply' "$(client "CALC $(printf '(%.0s' $(seq 1 200))1")"
expect_match "garbage rejected"           'Error'             "$(client 'CALC 2 $ 3')"

echo "== Error handling =="
out="$(client 'FOOBAR')"; rc=$?
expect_match "invalid command gives an error message" 'unknown command' "$out"
expect_eq    "invalid command exits with status 1"    "1" "$rc"
expect_match "ADD with one argument is rejected"      'usage is ADD' "$(client 'ADD 1')"
expect_match "ADD with text is rejected"              'usage is ADD' "$(client 'ADD one two')"
expect_match "ADD overflow is detected"               'outside the supported' "$(client 'ADD 9223372036854775807 1')"
expect_match "ECHO without message is rejected"       'ECHO needs a message' "$(client 'ECHO')"
expect_match "STATS reports counters"                 'processed [0-9]+' "$(client 'STATS')"

echo "== Multiple clients =="
client_pids=""
for id in C101 C102 C103; do
    ( for i in $(seq 1 40); do echo "ECHO $id-$i"; done | timeout 30 "$BIN/client" -f "$FIFO" -t 5 "$id" >"$WORK/out_$id" 2>&1 ) &
    client_pids="$client_pids $!"
done
for pid in $client_pids; do wait "$pid"; done   # not a bare `wait`: that would also wait for the server
for id in C101 C102 C103; do
    lines=$(wc -l <"$WORK/out_$id")
    foreign=$(grep -vc "^$id-[0-9]*$" "$WORK/out_$id")
    in_order=$(diff <(seq -f "$id-%g" 1 40) "$WORK/out_$id" >/dev/null && echo yes || echo no)
    expect_eq "$id received exactly its own 40 replies, in order" "40/0/yes" "$lines/$foreign/$in_order"
done

echo "== Client exit and cleanup =="
printf 'HELP\nEXIT\n' | timeout 10 "$BIN/client" -f "$FIFO" T9 >/dev/null 2>&1
expect_eq   "client EXIT returns status 0" "0" "$?"
expect_true "server still running after a client exits" kill -0 "$SERVER_PID"
expect_eq   "server still answers after a client exits" "7" "$(client 'ADD 3 4')"
leftovers="$(ls /tmp/os_T*_fifo /tmp/os_C10[123]_*_fifo 2>/dev/null | wc -l)"
expect_eq   "clients remove their private FIFOs" "0" "$leftovers"

echo "== Unexpected client disconnect =="
mkfifo "$WORK/hold"
exec 9<>"$WORK/hold"
"$BIN/client" -f "$FIFO" -t 5 C999 <"$WORK/hold" >/dev/null 2>&1 &
HOLD_PID=$!
sleep 0.5
expect_match "server lists the connected client" 'C999\(pid' "$(client 'WHO')"
kill -9 "$HOLD_PID" 2>/dev/null; wait "$HOLD_PID" 2>/dev/null
exec 9>&-
sleep 3
expect_true "server notices the crashed client" grep -q 'C999 .*disconnected unexpectedly' "$LOG"
if client 'WHO' | grep -q C999; then fail "crashed client removed from registry"; else pass "crashed client removed from registry"; fi
expect_eq "stale FIFO of the crashed client is removed" "0" "$(ls /tmp/os_C999_*_fifo 2>/dev/null | wc -l)"
expect_eq "server keeps working after a crash" "9" "$(client 'ADD 4 5')"

echo "== Security: hostile requests =="
echo SAFE >"$WORK/victim"
ln -s "$WORK/victim" "/tmp/os_link$$_777_fifo"
cp "$WORK/victim" "/tmp/os_evil$$_778_fifo"
"$BIN/send_raw" "$FIFO" 777 "/tmp/os_link$$_777_fifo" "ECHO PWNED"
"$BIN/send_raw" "$FIFO" 778 "/tmp/os_evil$$_778_fifo" "ECHO PWNED"
"$BIN/send_raw" "$FIFO" 779 "$WORK/victim" "ECHO PWNED"
"$BIN/send_raw" "$FIFO" 780 "/tmp/../tmp/os_x_780_fifo" "ECHO PWNED"
"$BIN/send_raw" "$FIFO" 781 "/tmp/os_x_999_fifo" "ECHO PWNED"
client 'ADD 0 0' >/dev/null   # the server is serial: once this is answered, all requests above are processed
expect_eq   "victim file was not overwritten" "SAFE" "$(cat "$WORK/victim")"
expect_eq   "regular file posing as FIFO was not overwritten" "SAFE" "$(cat "/tmp/os_evil$$_778_fifo")"
expect_true "path outside /tmp/os_* is rejected" grep -q 'outside allowed prefix' "$LOG"
expect_true "path with '..' is rejected"        grep -q "contains '..'\|sub-directory" "$LOG"
expect_true "pid/path mismatch is rejected"     grep -q 'does not match client pid' "$LOG"
expect_true "non-FIFO targets are refused"      grep -q 'reply refused' "$LOG"
out="$(client "$(printf 'ECHO hi\nFORGED line')")"
expect_match "control characters are neutralised in replies" 'hi\?FORGED' "$out"
expect_eq    "log injection is impossible" "0" "$(grep -c '^FORGED' "$LOG")"
expect_eq    "garbage bytes on the FIFO do not break the server" "11" \
    "$(printf 'junkjunkjunk' >"$FIFO"; client 'ADD 5 6')"

echo "== Shutdown =="
expect_true  "activity log file was written" grep -q 'ADD 10 20' "$WORK/activity.log"
kill -TERM "$SERVER_PID"; wait "$SERVER_PID"; rc=$?
expect_eq    "server exits cleanly on SIGTERM" "0" "$rc"
SERVER_PID=""
expect_true  "well-known FIFO removed on shutdown" test ! -e "$FIFO"
expect_true  "lock file removed on shutdown"       test ! -e "$FIFO.lock"
expect_true  "shutdown summary was logged"         grep -q 'Server stopped' "$LOG"

echo "== No server running =="
start=$(date +%s)
client 'TIME' >/dev/null 2>&1; rc=$?
elapsed=$(( $(date +%s) - start ))
expect_eq   "client reports 'unreachable' (exit 2)" "2" "$rc"
expect_true "client does not hang without a server" test "$elapsed" -lt 3

echo
echo "Result: $PASS passed, $FAIL failed"
[ "$FAIL" -eq 0 ]
